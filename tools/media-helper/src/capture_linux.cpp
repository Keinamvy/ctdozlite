#include "backend.hpp"
#include "pixel_ops.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <libv4l2.h>
#include <libv4lconvert.h>
#include <linux/videodev2.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifdef HAVE_PIPEWIRE
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#if defined(__clang__)
#pragma GCC diagnostic ignored "-Wc++20-extensions"
#elif __GNUC__ >= 12
#pragma GCC diagnostic ignored "-Wc++20-extensions"
#endif
#endif
#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/param/format-utils.h>
#include <spa/param/props.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <spa/utils/dict.h>
#include <spa/utils/hook.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

namespace czmh {
namespace {

std::string to_lower_ascii(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char ch : input) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

std::string trim_ascii(const std::string& input) {
    size_t start = 0;
    while (start < input.size() && std::isspace(static_cast<unsigned char>(input[start]))) {
        ++start;
    }
    size_t end = input.size();
    while (end > start && std::isspace(static_cast<unsigned char>(input[end - 1]))) {
        --end;
    }
    return input.substr(start, end - start);
}

bool is_ir_or_depth_camera_name(const std::string& name) {
    const std::string low = to_lower_ascii(trim_ascii(name));
    return low.find("ir camera") != std::string::npos ||
           low.find("infrared") != std::string::npos ||
           low.find("windows hello") != std::string::npos ||
           low.find("depth camera") != std::string::npos ||
           low.rfind("monitor of ", 0) == 0;
}

bool is_virtual_camera_name(const std::string& name) {
    const std::string low = to_lower_ascii(trim_ascii(name));
    return low.find("obs virtual") != std::string::npos ||
           low.find("virtual") != std::string::npos ||
           low.find("dummy") != std::string::npos ||
           low.find("v4l2loopback") != std::string::npos;
}

bool is_ignored_virtual_or_ir_camera(const std::string& name) {
    return is_ir_or_depth_camera_name(name) || is_virtual_camera_name(name);
}

std::string clean_v4l2_card_name(const char* raw_card) {
    std::string card = trim_ascii(raw_card != nullptr ? std::string(raw_card) : std::string());
    const size_t colon_pos = card.find(':');
    if (colon_pos != std::string::npos) {
        const std::string prefix = trim_ascii(card.substr(0, colon_pos));
        const std::string suffix = trim_ascii(card.substr(colon_pos + 1));
        if (!suffix.empty() &&
            to_lower_ascii(prefix).find(to_lower_ascii(suffix)) == 0) {
            card = prefix;
        }
    }
    return card;
}

uint32_t effective_v4l2_caps(const v4l2_capability& cap) noexcept {
#ifdef V4L2_CAP_DEVICE_CAPS
    if ((cap.capabilities & V4L2_CAP_DEVICE_CAPS) != 0) {
        return cap.device_caps;
    }
#endif
    return cap.capabilities;
}

int ioctl_retry_raw(int fd, unsigned long req, void* arg) noexcept {
    for (;;) {
        const int rc = ::ioctl(fd, req, arg);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        return rc;
    }
}

int ioctl_retry_v4l2(int fd, unsigned long req, void* arg) noexcept {
    for (;;) {
        const int rc = ::v4l2_ioctl(fd, req, arg);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        return rc;
    }
}

bool query_v4l2_device_info(const std::string& path, CameraInfo& out_info) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || !S_ISCHR(st.st_mode)) {
        return false;
    }

    int fd = ::v4l2_open(path.c_str(), O_RDWR | O_NONBLOCK);
    bool wrapped = (fd >= 0);
    if (fd < 0) {
        fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0 && (errno == EACCES || errno == EPERM)) {
            fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        }
        if (fd < 0) {
            return false;
        }
        const int wrapped_fd = ::v4l2_fd_open(fd, 0);
        if (wrapped_fd >= 0) {
            fd = wrapped_fd;
            wrapped = true;
        }
    }
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);

    v4l2_capability cap{};
    const int qrc = wrapped
        ? ioctl_retry_v4l2(fd, VIDIOC_QUERYCAP, &cap)
        : ioctl_retry_raw(fd, VIDIOC_QUERYCAP, &cap);

    if (wrapped) {
        ::v4l2_close(fd);
    } else {
        ::close(fd);
    }

    if (qrc != 0) {
        return false;
    }
    const uint32_t eff_caps = effective_v4l2_caps(cap);
    if ((eff_caps & V4L2_CAP_VIDEO_CAPTURE) == 0) {
        return false;
    }

    std::string card = clean_v4l2_card_name(reinterpret_cast<const char*>(cap.card));
    if (card.empty()) {
        card = path;
    }
    out_info.id = path;
    out_info.name = card + " (" + path + ")";
    out_info.backend = "v4l2";
    return true;
}

std::vector<CameraInfo> enumerate_v4l2_cameras() {
    std::vector<CameraInfo> results;
    for (int i = 0; i < 64; ++i) {
        const std::string path = "/dev/video" + std::to_string(i);
        CameraInfo info;
        if (query_v4l2_device_info(path, info)) {
            results.push_back(std::move(info));
        }
    }
    return results;
}

#ifdef HAVE_PIPEWIRE
struct PipeWireNodeRecord {
    std::string serial;
    std::string name;
    std::string description;
    std::string nick;
    std::string object_path;
};

struct PipeWireEnumState {
    pw_thread_loop* loop = nullptr;
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    spa_hook core_listener{};
    spa_hook registry_listener{};
    int sync_seq = 0;
    bool done = false;
    bool failed = false;
    std::vector<PipeWireNodeRecord> nodes;
};

void ensure_pipewire_init() {
    static std::once_flag once;
    std::call_once(once, []() {
        ::pw_init(nullptr, nullptr);
    });
}

void on_enum_core_done(void* data, uint32_t id, int seq) {
    auto* st = static_cast<PipeWireEnumState*>(data);
    if (id == PW_ID_CORE && seq == st->sync_seq) {
        st->done = true;
        ::pw_thread_loop_signal(st->loop, false);
    }
}

void on_enum_core_error(void* data, uint32_t id, int /*seq*/, int res, const char* message) {
    auto* st = static_cast<PipeWireEnumState*>(data);
    if (id == PW_ID_CORE) {
        std::fprintf(stderr, "ctdozlite-media-helper: pipewire core error (%d): %s\n",
                     res, message ? message : "unknown");
        st->failed = true;
        st->done = true;
        ::pw_thread_loop_signal(st->loop, false);
    }
}

void on_enum_registry_global(void* data, uint32_t /*id*/, uint32_t /*permissions*/,
                             const char* type, uint32_t /*version*/, const struct spa_dict* props) {
    auto* st = static_cast<PipeWireEnumState*>(data);
    if (type == nullptr || props == nullptr || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) {
        return;
    }
    const char* media_class = ::spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
    if (media_class == nullptr || std::strcmp(media_class, "Video/Source") != 0) {
        return;
    }

    PipeWireNodeRecord rec;
    if (const char* s = ::spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL)) {
        rec.serial = s;
    }
    if (const char* s = ::spa_dict_lookup(props, PW_KEY_NODE_NAME)) {
        rec.name = s;
    }
    if (const char* s = ::spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION)) {
        rec.description = s;
    }
    if (const char* s = ::spa_dict_lookup(props, PW_KEY_NODE_NICK)) {
        rec.nick = s;
    }
    if (const char* s = ::spa_dict_lookup(props, PW_KEY_OBJECT_PATH)) {
        rec.object_path = s;
    }
    if (!rec.serial.empty() || !rec.name.empty() || !rec.object_path.empty()) {
        st->nodes.push_back(std::move(rec));
    }
}

bool probe_pipewire_nodes(std::vector<PipeWireNodeRecord>& out_nodes, bool& daemon_available) {
    out_nodes.clear();
    daemon_available = false;
    ensure_pipewire_init();

    PipeWireEnumState st;
    st.loop = ::pw_thread_loop_new("czmh-pw-enum", nullptr);
    if (st.loop == nullptr) {
        return false;
    }

    pw_context* ctx = ::pw_context_new(::pw_thread_loop_get_loop(st.loop), nullptr, 0);
    if (ctx == nullptr) {
        ::pw_thread_loop_destroy(st.loop);
        return false;
    }

    if (::pw_thread_loop_start(st.loop) < 0) {
        ::pw_context_destroy(ctx);
        ::pw_thread_loop_destroy(st.loop);
        return false;
    }

    ::pw_thread_loop_lock(st.loop);
    st.core = ::pw_context_connect(ctx, nullptr, 0);
    if (st.core != nullptr) {
        daemon_available = true;
        pw_core_events core_events{};
        core_events.version = PW_VERSION_CORE_EVENTS;
        core_events.done = on_enum_core_done;
        core_events.error = on_enum_core_error;
        ::pw_core_add_listener(st.core, &st.core_listener, &core_events, &st);

        st.registry = ::pw_core_get_registry(st.core, PW_VERSION_REGISTRY, 0);
        if (st.registry != nullptr) {
            pw_registry_events reg_events{};
            reg_events.version = PW_VERSION_REGISTRY_EVENTS;
            reg_events.global = on_enum_registry_global;
            ::pw_registry_add_listener(st.registry, &st.registry_listener, &reg_events, &st);

            st.sync_seq = ::pw_core_sync(st.core, PW_ID_CORE, 0);
            timespec deadline{};
            ::pw_thread_loop_get_time(st.loop, &deadline, 250 * SPA_NSEC_PER_MSEC);
            while (!st.done) {
                if (::pw_thread_loop_timed_wait_full(st.loop, &deadline) == -ETIMEDOUT) {
                    break;
                }
            }
            ::spa_hook_remove(&st.registry_listener);
            ::pw_proxy_destroy(reinterpret_cast<pw_proxy*>(st.registry));
            st.registry = nullptr;
        }
        ::spa_hook_remove(&st.core_listener);
        ::pw_core_disconnect(st.core);
        st.core = nullptr;
    }
    ::pw_thread_loop_unlock(st.loop);

    ::pw_thread_loop_stop(st.loop);
    ::pw_context_destroy(ctx);
    ::pw_thread_loop_destroy(st.loop);

    if (daemon_available && !st.failed) {
        out_nodes = std::move(st.nodes);
    }
    return daemon_available;
}
#endif

std::vector<CameraInfo> enumerate_all_cameras_unfiltered() {
    std::vector<CameraInfo> cams = enumerate_v4l2_cameras();

#ifdef HAVE_PIPEWIRE
    std::vector<PipeWireNodeRecord> pw_nodes;
    bool pw_ok = false;
    if (probe_pipewire_nodes(pw_nodes, pw_ok) && pw_ok) {
        for (const auto& node : pw_nodes) {
            std::string mapped_v4l2;
            if (node.object_path.rfind("v4l2:/dev/video", 0) == 0) {
                mapped_v4l2 = node.object_path.substr(5);
            }
            if (!mapped_v4l2.empty()) {
                const bool exists_in_v4l2 = std::any_of(
                    cams.begin(), cams.end(),
                    [&](const CameraInfo& c) { return c.id == mapped_v4l2; });
                if (exists_in_v4l2) {
                    continue;
                }
                CameraInfo info;
                if (query_v4l2_device_info(mapped_v4l2, info)) {
                    cams.push_back(std::move(info));
                    continue;
                }
            }

            const std::string target = !node.serial.empty() ? node.serial : node.name;
            if (target.empty()) {
                continue;
            }
            std::string label = !node.description.empty() ? node.description
                              : (!node.nick.empty() ? node.nick : node.name);
            label = trim_ascii(label);
            if (label.empty()) {
                label = target;
            }
            CameraInfo pw_cam;
            pw_cam.id = "pw:" + target;
            pw_cam.name = label + " (PipeWire)";
            pw_cam.backend = "pipewire";
            cams.push_back(std::move(pw_cam));
        }
    }
#endif

    return cams;
}

class V4l2CameraCapture final : public ICameraCapture {
public:
    ~V4l2CameraCapture() override {
        close();
    }

    bool open(const CaptureConfig& cfg, std::string& err) override {
        close();
        cfg_ = cfg;

        int fd = ::v4l2_open(cfg.device.c_str(), O_RDWR | O_NONBLOCK);
        bool wrapped = (fd >= 0);
        if (fd < 0) {
            const int raw_fd = ::open(cfg.device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (raw_fd < 0) {
                err = "unable to open V4L2 device '" + cfg.device + "': " + std::strerror(errno);
                return false;
            }
            const int wfd = ::v4l2_fd_open(raw_fd, 0);
            if (wfd >= 0) {
                fd = wfd;
                wrapped = true;
            } else {
                fd = raw_fd;
                wrapped = false;
            }
        }
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        fd_ = fd;
        wrapped_ = wrapped;

        v4l2_capability cap{};
        if (do_ioctl(VIDIOC_QUERYCAP, &cap) != 0) {
            err = "VIDIOC_QUERYCAP failed on '" + cfg.device + "': " + std::strerror(errno);
            close();
            return false;
        }
        const uint32_t eff_caps = effective_v4l2_caps(cap);
        if ((eff_caps & V4L2_CAP_VIDEO_CAPTURE) == 0) {
            err = "'" + cfg.device + "' is not a V4L2 video capture device";
            close();
            return false;
        }

        if (!negotiate_format(cfg, err)) {
            close();
            return false;
        }

        v4l2_streamparm parm{};
        parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        parm.parm.capture.timeperframe.numerator = 1;
        parm.parm.capture.timeperframe.denominator = static_cast<uint32_t>(std::max(1, cfg.fps));
        (void)do_ioctl(VIDIOC_S_PARM, &parm);

        if (!setup_capture_io(eff_caps, err)) {
            close();
            return false;
        }

        if (!scratch_i420_.allocate(negotiated_w_, negotiated_h_)) {
            err = "failed to allocate scratch I420 buffer for negotiated dimensions";
            close();
            return false;
        }

        std::fprintf(stderr,
                     "ctdozlite-media-helper: v4l2 opened %s %dx%d fmt=0x%08x io=%s wrapped=%s\n",
                     cfg.device.c_str(),
                     negotiated_w_,
                     negotiated_h_,
                     src_fmt_.fmt.pix.pixelformat,
                     use_read_fallback_ ? "read" : "mmap",
                     wrapped_ ? "true" : "false");
        return true;
    }

    bool read_frame_i420(I420Buffer& out_scaled_i420, int timeout_ms, std::string& err) override {
        err.clear();
        if (fd_ < 0) {
            err = "V4L2 device is not open";
            return false;
        }

        const int clamped_timeout = std::max(0, timeout_ms);
        const auto start = std::chrono::steady_clock::now();
        for (;;) {
            int remaining = clamped_timeout;
            if (clamped_timeout > 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start).count();
                if (elapsed >= clamped_timeout) {
                    return false;
                }
                remaining = static_cast<int>(clamped_timeout - elapsed);
            }

            pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, remaining);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                err = std::string("V4L2 poll failed: ") + std::strerror(errno);
                return false;
            }
            if (pr == 0) {
                return false;
            }
            if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
                err = "V4L2 device disconnected or error signalled";
                return false;
            }
            if ((pfd.revents & POLLIN) != 0) {
                break;
            }
        }

        if (use_read_fallback_) {
            const ssize_t n = wrapped_
                ? ::v4l2_read(fd_, read_buf_.data(), read_buf_.size())
                : ::read(fd_, read_buf_.data(), read_buf_.size());
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    return false;
                }
                err = std::string("V4L2 read failed: ") + std::strerror(errno);
                return false;
            }
            if (n == 0) {
                return false;
            }
            return convert_and_scale(read_buf_.data(), static_cast<size_t>(n), out_scaled_i420, err);
        }

        v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (do_ioctl(VIDIOC_DQBUF, &buf) != 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return false;
            }
            err = std::string("VIDIOC_DQBUF failed: ") + std::strerror(errno);
            return false;
        }

        struct RequeueGuard {
            V4l2CameraCapture* self;
            v4l2_buffer& buf_ref;
            bool active = true;
            ~RequeueGuard() {
                if (active && self->fd_ >= 0) {
                    (void)self->do_ioctl(VIDIOC_QBUF, &buf_ref);
                }
            }
        } requeue_guard{this, buf, true};

        if (buf.index >= buffers_.size()) {
            err = "V4L2 returned out-of-bounds buffer index";
            return false;
        }
        const auto& slot = buffers_[buf.index];
        const size_t used = buf.bytesused > 0 ? std::min<size_t>(buf.bytesused, slot.length) : slot.length;
        if ((buf.flags & V4L2_BUF_FLAG_ERROR) != 0 || used == 0) {
            return false;
        }

        const bool ok = convert_and_scale(
            static_cast<const uint8_t*>(slot.start), used, out_scaled_i420, err);

        requeue_guard.active = false;
        if (do_ioctl(VIDIOC_QBUF, &buf) != 0 && ok) {
            err = std::string("VIDIOC_QBUF failed: ") + std::strerror(errno);
            return false;
        }
        return ok;
    }

    std::string backend_name() const override {
        return "v4l2";
    }

    void close() override {
        if (streaming_ && fd_ >= 0) {
            v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            (void)do_ioctl(VIDIOC_STREAMOFF, &type);
            streaming_ = false;
        }
        for (auto& b : buffers_) {
            if (b.start != nullptr && b.start != MAP_FAILED) {
                if (wrapped_) {
                    ::v4l2_munmap(b.start, b.length);
                } else {
                    ::munmap(b.start, b.length);
                }
            }
            b.start = nullptr;
            b.length = 0;
        }
        buffers_.clear();
        read_buf_.clear();
        if (v4lconvert_ != nullptr) {
            ::v4lconvert_destroy(v4lconvert_);
            v4lconvert_ = nullptr;
        }
        if (fd_ >= 0) {
            if (wrapped_) {
                ::v4l2_close(fd_);
            } else {
                ::close(fd_);
            }
            fd_ = -1;
        }
        wrapped_ = false;
        use_read_fallback_ = false;
        negotiated_w_ = 0;
        negotiated_h_ = 0;
    }

private:
    struct MmapBuffer {
        void* start = nullptr;
        size_t length = 0;
    };

    int do_ioctl(unsigned long req, void* arg) noexcept {
        return wrapped_ ? ioctl_retry_v4l2(fd_, req, arg) : ioctl_retry_raw(fd_, req, arg);
    }

    bool negotiate_format(const CaptureConfig& cfg, std::string& err) {
        const uint32_t candidates[] = {
            V4L2_PIX_FMT_YUV420,
            V4L2_PIX_FMT_YUYV,
            V4L2_PIX_FMT_NV12,
            V4L2_PIX_FMT_MJPEG,
            V4L2_PIX_FMT_RGB24,
            V4L2_PIX_FMT_BGR24,
            V4L2_PIX_FMT_ABGR32,
            V4L2_PIX_FMT_BGR32,
        };

        bool set_ok = false;
        for (uint32_t pixfmt : candidates) {
            v4l2_format fmt{};
            fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            fmt.fmt.pix.width = static_cast<uint32_t>(cfg.width);
            fmt.fmt.pix.height = static_cast<uint32_t>(cfg.height);
            fmt.fmt.pix.pixelformat = pixfmt;
            fmt.fmt.pix.field = V4L2_FIELD_NONE;
            if (do_ioctl(VIDIOC_S_FMT, &fmt) == 0 &&
                fmt.fmt.pix.width > 0 && fmt.fmt.pix.height > 0) {
                src_fmt_ = fmt;
                set_ok = true;
                break;
            }
        }

        if (!set_ok) {
            v4l2_format cur{};
            cur.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            if (do_ioctl(VIDIOC_G_FMT, &cur) != 0 ||
                cur.fmt.pix.width == 0 || cur.fmt.pix.height == 0) {
                err = "failed to negotiate V4L2 capture format on '" + cfg.device + "'";
                return false;
            }
            src_fmt_ = cur;
        }

        if (src_fmt_.fmt.pix.width > 8192 || src_fmt_.fmt.pix.height > 8192) {
            err = "negotiated V4L2 resolution out of bounds";
            return false;
        }
        negotiated_w_ = static_cast<int>(src_fmt_.fmt.pix.width);
        negotiated_h_ = static_cast<int>(src_fmt_.fmt.pix.height);

        const uint32_t pf = src_fmt_.fmt.pix.pixelformat;
        const bool natively_handled =
            pf == V4L2_PIX_FMT_YUV420 ||
            pf == V4L2_PIX_FMT_YUYV ||
            pf == V4L2_PIX_FMT_NV12 ||
            pf == V4L2_PIX_FMT_RGB24 ||
            pf == V4L2_PIX_FMT_BGR24 ||
            pf == V4L2_PIX_FMT_ABGR32 ||
            pf == V4L2_PIX_FMT_BGR32;

        // Only attach libv4lconvert explicitly when libv4l2 is not already converting to YUV420.
        if (!natively_handled) {
            v4lconvert_ = ::v4lconvert_create(fd_);
            if (v4lconvert_ == nullptr) {
                err = "failed to create v4lconvert converter for pixel format";
                return false;
            }
            dst_i420_fmt_ = src_fmt_;
            dst_i420_fmt_.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
            ::v4lconvert_fixup_fmt(&dst_i420_fmt_);
        }
        return true;
    }

    bool setup_capture_io(uint32_t eff_caps, std::string& err) {
        if ((eff_caps & V4L2_CAP_STREAMING) != 0) {
            v4l2_requestbuffers req{};
            req.count = 4;
            req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            req.memory = V4L2_MEMORY_MMAP;
            if (do_ioctl(VIDIOC_REQBUFS, &req) == 0 && req.count > 0) {
                buffers_.resize(req.count);
                bool mmap_ok = true;
                for (uint32_t i = 0; i < req.count; ++i) {
                    v4l2_buffer buf{};
                    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                    buf.memory = V4L2_MEMORY_MMAP;
                    buf.index = i;
                    if (do_ioctl(VIDIOC_QUERYBUF, &buf) != 0 || buf.length == 0) {
                        mmap_ok = false;
                        break;
                    }
                    void* ptr = wrapped_
                        ? ::v4l2_mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                      fd_, static_cast<int64_t>(buf.m.offset))
                        : ::mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                 fd_, static_cast<off_t>(buf.m.offset));
                    if (ptr == MAP_FAILED || ptr == nullptr) {
                        mmap_ok = false;
                        break;
                    }
                    buffers_[i].start = ptr;
                    buffers_[i].length = buf.length;
                    if (do_ioctl(VIDIOC_QBUF, &buf) != 0) {
                        mmap_ok = false;
                        break;
                    }
                }
                if (mmap_ok) {
                    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                    if (do_ioctl(VIDIOC_STREAMON, &type) == 0) {
                        streaming_ = true;
                        use_read_fallback_ = false;
                        return true;
                    }
                }
                for (auto& b : buffers_) {
                    if (b.start != nullptr && b.start != MAP_FAILED) {
                        if (wrapped_) {
                            ::v4l2_munmap(b.start, b.length);
                        } else {
                            ::munmap(b.start, b.length);
                        }
                    }
                }
                buffers_.clear();
                v4l2_requestbuffers release_req{};
                release_req.count = 0;
                release_req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                release_req.memory = V4L2_MEMORY_MMAP;
                (void)do_ioctl(VIDIOC_REQBUFS, &release_req);
            }
        }

        if (wrapped_ || (eff_caps & V4L2_CAP_READWRITE) != 0) {
            const size_t min_size = std::max<size_t>(
                src_fmt_.fmt.pix.sizeimage,
                static_cast<size_t>(negotiated_w_) * static_cast<size_t>(negotiated_h_) * 4u);
            read_buf_.resize(min_size);
            use_read_fallback_ = true;
            return true;
        }

        err = "V4L2 device supports neither mmap streaming nor read()";
        return false;
    }

    bool convert_and_scale(const uint8_t* src, size_t src_len,
                           I420Buffer& out_scaled_i420, std::string& err) {
        if (src == nullptr || src_len == 0 || !scratch_i420_.valid()) {
            err = "invalid V4L2 frame buffer";
            return false;
        }
        const int w = negotiated_w_;
        const int h = negotiated_h_;
        const uint32_t pf = src_fmt_.fmt.pix.pixelformat;
        const int bpl = static_cast<int>(src_fmt_.fmt.pix.bytesperline);

        if (pf == V4L2_PIX_FMT_YUV420) {
            const int ys = bpl >= w ? bpl : w;
            const int cw = (w + 1) / 2;
            const int ch = (h + 1) / 2;
            const int uvs = std::max(cw, ys / 2);
            const size_t y_bytes = static_cast<size_t>(ys) * static_cast<size_t>(h);
            const size_t uv_bytes = static_cast<size_t>(uvs) * static_cast<size_t>(ch);
            if (src_len < y_bytes + uv_bytes * 2u) {
                return false;
            }
            const uint8_t* sy = src;
            const uint8_t* su = sy + y_bytes;
            const uint8_t* sv = su + uv_bytes;
            if (!out_scaled_i420.allocate(cfg_.width, cfg_.height)) {
                err = "failed to allocate output I420 frame";
                return false;
            }
            scale_letterbox_i420(
                sy, ys, su, uvs, sv, uvs, w, h,
                out_scaled_i420.y(), out_scaled_i420.y_stride(),
                out_scaled_i420.u(), out_scaled_i420.u_stride(),
                out_scaled_i420.v(), out_scaled_i420.v_stride(),
                cfg_.width, cfg_.height);
            return true;
        }

        if (pf == V4L2_PIX_FMT_YUYV) {
            const int stride = bpl >= w * 2 ? bpl : w * 2;
            if (src_len < static_cast<size_t>(stride) * static_cast<size_t>(h)) {
                return false;
            }
            yuyv_to_i420_strided(
                src, stride, w, h,
                scratch_i420_.y(), scratch_i420_.y_stride(),
                scratch_i420_.u(), scratch_i420_.u_stride(),
                scratch_i420_.v(), scratch_i420_.v_stride());
        } else if (pf == V4L2_PIX_FMT_NV12) {
            const int ys = bpl >= w ? bpl : w;
            const int ch = (h + 1) / 2;
            if (src_len < static_cast<size_t>(ys) * static_cast<size_t>(h + ch)) {
                return false;
            }
            nv12_planes_to_i420(
                src, ys,
                src + static_cast<size_t>(ys) * static_cast<size_t>(h), ys,
                w, h,
                scratch_i420_.y(), scratch_i420_.y_stride(),
                scratch_i420_.u(), scratch_i420_.u_stride(),
                scratch_i420_.v(), scratch_i420_.v_stride());
        } else if (pf == V4L2_PIX_FMT_RGB24) {
            const int stride = bpl >= w * 3 ? bpl : w * 3;
            if (src_len < static_cast<size_t>(stride) * static_cast<size_t>(h)) {
                return false;
            }
            rgb24_to_i420_strided(
                src, stride, w, h,
                scratch_i420_.y(), scratch_i420_.y_stride(),
                scratch_i420_.u(), scratch_i420_.u_stride(),
                scratch_i420_.v(), scratch_i420_.v_stride());
        } else if (pf == V4L2_PIX_FMT_BGR24) {
            const int stride = bpl >= w * 3 ? bpl : w * 3;
            if (src_len < static_cast<size_t>(stride) * static_cast<size_t>(h)) {
                return false;
            }
            bgr24_to_i420_strided(
                src, stride, w, h,
                scratch_i420_.y(), scratch_i420_.y_stride(),
                scratch_i420_.u(), scratch_i420_.u_stride(),
                scratch_i420_.v(), scratch_i420_.v_stride());
        } else if (pf == V4L2_PIX_FMT_ABGR32 || pf == V4L2_PIX_FMT_BGR32) {
            const int stride = bpl >= w * 4 ? bpl : w * 4;
            if (src_len < static_cast<size_t>(stride) * static_cast<size_t>(h)) {
                return false;
            }
            bgra_to_i420_strided(
                src, stride, w, h,
                scratch_i420_.y(), scratch_i420_.y_stride(),
                scratch_i420_.u(), scratch_i420_.u_stride(),
                scratch_i420_.v(), scratch_i420_.v_stride());
        } else if (v4lconvert_ != nullptr) {
            const int conv_rc = ::v4lconvert_convert(
                v4lconvert_,
                &src_fmt_,
                &dst_i420_fmt_,
                const_cast<unsigned char*>(src),
                static_cast<int>(src_len),
                scratch_i420_.data.data(),
                static_cast<int>(scratch_i420_.data.size()));
            if (conv_rc < 0) {
                return false;
            }
        } else {
            err = "unsupported V4L2 pixel format";
            return false;
        }

        if (!out_scaled_i420.allocate(cfg_.width, cfg_.height)) {
            err = "failed to allocate output I420 frame";
            return false;
        }
        scale_letterbox_i420(
            scratch_i420_.y(), scratch_i420_.y_stride(),
            scratch_i420_.u(), scratch_i420_.u_stride(),
            scratch_i420_.v(), scratch_i420_.v_stride(),
            w, h,
            out_scaled_i420.y(), out_scaled_i420.y_stride(),
            out_scaled_i420.u(), out_scaled_i420.u_stride(),
            out_scaled_i420.v(), out_scaled_i420.v_stride(),
            cfg_.width, cfg_.height);
        return true;
    }

    CaptureConfig cfg_{};
    int fd_ = -1;
    bool wrapped_ = false;
    bool streaming_ = false;
    bool use_read_fallback_ = false;
    int negotiated_w_ = 0;
    int negotiated_h_ = 0;
    v4l2_format src_fmt_{};
    v4l2_format dst_i420_fmt_{};
    v4lconvert_data* v4lconvert_ = nullptr;
    std::vector<MmapBuffer> buffers_;
    std::vector<uint8_t> read_buf_;
    I420Buffer scratch_i420_;
};

#ifdef HAVE_PIPEWIRE
class PipewireCameraCapture final : public ICameraCapture {
public:
    ~PipewireCameraCapture() override {
        close();
    }

    bool open(const CaptureConfig& cfg, std::string& err) override {
        close();
        cfg_ = cfg;
        ensure_pipewire_init();

        std::string target = cfg.device;
        if (target.rfind("pw:", 0) == 0) {
            target = target.substr(3);
        }

        loop_ = ::pw_thread_loop_new("czmh-pw-cap", nullptr);
        if (loop_ == nullptr) {
            err = "failed to create PipeWire thread loop";
            return false;
        }
        ctx_ = ::pw_context_new(::pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (ctx_ == nullptr) {
            err = "failed to create PipeWire context";
            close();
            return false;
        }
        if (::pw_thread_loop_start(loop_) < 0) {
            err = "failed to start PipeWire thread loop";
            close();
            return false;
        }

        ::pw_thread_loop_lock(loop_);
        core_ = ::pw_context_connect(ctx_, nullptr, 0);
        if (core_ == nullptr) {
            ::pw_thread_loop_unlock(loop_);
            err = "failed to connect to PipeWire daemon";
            close();
            return false;
        }

        pw_properties* props = ::pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Video",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Camera",
            nullptr);
        if (!target.empty()) {
            ::pw_properties_set(props, PW_KEY_TARGET_OBJECT, target.c_str());
        }

        stream_ = ::pw_stream_new(core_, "ctdozlite-camera", props);
        if (stream_ == nullptr) {
            ::pw_thread_loop_unlock(loop_);
            err = "failed to create PipeWire stream";
            close();
            return false;
        }

        static const pw_stream_events kStreamEvents = []() {
            pw_stream_events ev{};
            ev.version = PW_VERSION_STREAM_EVENTS;
            ev.state_changed = &PipewireCameraCapture::on_state_changed;
            ev.param_changed = &PipewireCameraCapture::on_param_changed;
            ev.process = &PipewireCameraCapture::on_process;
            return ev;
        }();
        ::pw_stream_add_listener(stream_, &stream_listener_, &kStreamEvents, this);

        uint8_t pod_buf[1024]{};
        spa_pod_builder b{};
        b.data = pod_buf;
        b.size = sizeof(pod_buf);

        spa_pod_frame obj_frame{};
        ::spa_pod_builder_push_object(&b, &obj_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
        ::spa_pod_builder_prop(&b, SPA_FORMAT_mediaType, 0);
        ::spa_pod_builder_id(&b, SPA_MEDIA_TYPE_video);
        ::spa_pod_builder_prop(&b, SPA_FORMAT_mediaSubtype, 0);
        ::spa_pod_builder_id(&b, SPA_MEDIA_SUBTYPE_raw);

        spa_pod_frame fmt_choice{};
        ::spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_format, 0);
        ::spa_pod_builder_push_choice(&b, &fmt_choice, SPA_CHOICE_Enum, 0);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_I420);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_I420);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_YUY2);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_NV12);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_RGB);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_BGR);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_RGBA);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_BGRA);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_RGBx);
        ::spa_pod_builder_id(&b, SPA_VIDEO_FORMAT_BGRx);
        ::spa_pod_builder_pop(&b, &fmt_choice);

        spa_pod_frame size_choice{};
        ::spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_size, 0);
        ::spa_pod_builder_push_choice(&b, &size_choice, SPA_CHOICE_Range, 0);
        ::spa_pod_builder_rectangle(&b, static_cast<uint32_t>(cfg.width), static_cast<uint32_t>(cfg.height));
        ::spa_pod_builder_rectangle(&b, 16u, 16u);
        ::spa_pod_builder_rectangle(&b, 1920u, 1080u);
        ::spa_pod_builder_pop(&b, &size_choice);

        spa_pod_frame fps_choice{};
        ::spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_framerate, 0);
        ::spa_pod_builder_push_choice(&b, &fps_choice, SPA_CHOICE_Range, 0);
        ::spa_pod_builder_fraction(&b, static_cast<uint32_t>(std::max(1, cfg.fps)), 1u);
        ::spa_pod_builder_fraction(&b, 1u, 1u);
        ::spa_pod_builder_fraction(&b, 60u, 1u);
        ::spa_pod_builder_pop(&b, &fps_choice);

        const spa_pod* params[1] = {
            static_cast<const spa_pod*>(::spa_pod_builder_pop(&b, &obj_frame))
        };

        const int conn_rc = ::pw_stream_connect(
            stream_,
            PW_DIRECTION_INPUT,
            PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
            params,
            1);
        if (conn_rc < 0) {
            ::pw_thread_loop_unlock(loop_);
            err = "pw_stream_connect failed";
            close();
            return false;
        }

        timespec deadline{};
        ::pw_thread_loop_get_time(loop_, &deadline, 2000 * SPA_NSEC_PER_MSEC);
        while (!stream_ready_ && !stream_failed_) {
            if (::pw_thread_loop_timed_wait_full(loop_, &deadline) == -ETIMEDOUT) {
                break;
            }
        }
        const bool ok = stream_ready_ && !stream_failed_;
        const std::string err_copy = stream_error_msg_;
        ::pw_thread_loop_unlock(loop_);

        if (!ok) {
            err = !err_copy.empty() ? err_copy : "timed out waiting for PipeWire camera stream";
            close();
            return false;
        }

        std::fprintf(stderr, "ctdozlite-media-helper: pipewire opened target=%s\n",
                     target.empty() ? "default" : target.c_str());
        return true;
    }

    bool read_frame_i420(I420Buffer& out_scaled_i420, int timeout_ms, std::string& err) override {
        err.clear();
        std::unique_lock<std::mutex> lock(frame_mu_);
        const auto pred = [&]() {
            return closed_ || stream_failed_ || frame_seq_ != last_read_seq_;
        };
        if (timeout_ms > 0) {
            frame_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), pred);
        } else {
            if (!pred()) {
                return false;
            }
        }
        if (closed_) {
            err = "PipeWire capture closed";
            return false;
        }
        if (stream_failed_) {
            err = !stream_error_msg_.empty() ? stream_error_msg_ : "PipeWire stream error";
            return false;
        }
        if (frame_seq_ == last_read_seq_ || !latest_i420_.valid()) {
            return false;
        }
        last_read_seq_ = frame_seq_;
        out_scaled_i420 = latest_i420_;
        return true;
    }

    std::string backend_name() const override {
        return "pipewire";
    }

    void close() override {
        {
            std::lock_guard<std::mutex> lock(frame_mu_);
            closed_ = true;
        }
        frame_cv_.notify_all();

        if (loop_ != nullptr) {
            ::pw_thread_loop_lock(loop_);
            if (stream_ != nullptr) {
                ::spa_hook_remove(&stream_listener_);
                ::pw_stream_disconnect(stream_);
                ::pw_stream_destroy(stream_);
                stream_ = nullptr;
            }
            if (core_ != nullptr) {
                ::pw_core_disconnect(core_);
                core_ = nullptr;
            }
            ::pw_thread_loop_unlock(loop_);
            ::pw_thread_loop_stop(loop_);
        }
        if (ctx_ != nullptr) {
            ::pw_context_destroy(ctx_);
            ctx_ = nullptr;
        }
        if (loop_ != nullptr) {
            ::pw_thread_loop_destroy(loop_);
            loop_ = nullptr;
        }
        stream_ready_ = false;
        stream_failed_ = false;
        has_format_ = false;
        stream_error_msg_.clear();
    }

private:
    static void on_state_changed(void* userdata, pw_stream_state /*old*/,
                                 pw_stream_state state, const char* error) {
        auto* self = static_cast<PipewireCameraCapture*>(userdata);
        if (state == PW_STREAM_STATE_ERROR) {
            {
                std::lock_guard<std::mutex> lock(self->frame_mu_);
                self->stream_failed_ = true;
                self->stream_error_msg_ = error != nullptr ? error : "PipeWire stream error";
            }
            self->frame_cv_.notify_all();
            ::pw_thread_loop_signal(self->loop_, false);
        } else if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING) {
            self->stream_ready_ = true;
            ::pw_thread_loop_signal(self->loop_, false);
        }
    }

    static void on_param_changed(void* userdata, uint32_t id, const struct spa_pod* param) {
        auto* self = static_cast<PipewireCameraCapture*>(userdata);
        if (param == nullptr || id != SPA_PARAM_Format) {
            return;
        }
        spa_video_info_raw info{};
        if (::spa_format_video_raw_parse(param, &info) < 0) {
            return;
        }
        if (info.size.width == 0 || info.size.height == 0 ||
            info.size.width > 8192 || info.size.height > 8192) {
            return;
        }
        self->raw_info_ = info;
        self->has_format_ = true;
        self->scratch_i420_.allocate(
            static_cast<int>(info.size.width),
            static_cast<int>(info.size.height));
    }

    static void on_process(void* userdata) {
        auto* self = static_cast<PipewireCameraCapture*>(userdata);
        pw_buffer* b = ::pw_stream_dequeue_buffer(self->stream_);
        if (b == nullptr) {
            return;
        }
        struct QueueGuard {
            pw_stream* s;
            pw_buffer* buf;
            ~QueueGuard() { ::pw_stream_queue_buffer(s, buf); }
        } qguard{self->stream_, b};

        if (!self->has_format_ || b->buffer == nullptr || b->buffer->n_datas == 0) {
            return;
        }
        const spa_data& d0 = b->buffer->datas[0];
        if (d0.data == nullptr || d0.chunk == nullptr || d0.chunk->size == 0 ||
            (d0.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) != 0) {
            return;
        }
        const uint32_t off0 = d0.maxsize > 0 ? (d0.chunk->offset % d0.maxsize) : 0;
        if (off0 >= d0.maxsize && d0.maxsize > 0) {
            return;
        }
        const uint8_t* ptr0 = static_cast<const uint8_t*>(d0.data) + off0;
        const size_t avail0 = d0.maxsize > 0
            ? std::min<size_t>(d0.chunk->size, d0.maxsize - off0)
            : d0.chunk->size;

        const int w = static_cast<int>(self->raw_info_.size.width);
        const int h = static_cast<int>(self->raw_info_.size.height);
        if (w <= 0 || h <= 0 || !self->scratch_i420_.valid()) {
            return;
        }

        const int stride0 = d0.chunk->stride > 0 ? d0.chunk->stride : 0;
        bool converted = false;

        switch (self->raw_info_.format) {
            case SPA_VIDEO_FORMAT_I420: {
                if (b->buffer->n_datas >= 3) {
                    const spa_data& d1 = b->buffer->datas[1];
                    const spa_data& d2 = b->buffer->datas[2];
                    if (d1.data != nullptr && d2.data != nullptr &&
                        d1.chunk != nullptr && d2.chunk != nullptr) {
                        const int ys = stride0 >= w ? stride0 : w;
                        const int cw = (w + 1) / 2;
                        const int ch = (h + 1) / 2;
                        const int us = d1.chunk->stride >= cw ? d1.chunk->stride : cw;
                        const int vs = d2.chunk->stride >= cw ? d2.chunk->stride : cw;
                        const uint32_t off1 = d1.maxsize > 0 ? (d1.chunk->offset % d1.maxsize) : 0;
                        const uint32_t off2 = d2.maxsize > 0 ? (d2.chunk->offset % d2.maxsize) : 0;
                        const size_t avail1 = d1.maxsize > 0 ? std::min<size_t>(d1.chunk->size, d1.maxsize - off1) : d1.chunk->size;
                        const size_t avail2 = d2.maxsize > 0 ? std::min<size_t>(d2.chunk->size, d2.maxsize - off2) : d2.chunk->size;
                        if (avail0 >= static_cast<size_t>(ys) * h &&
                            avail1 >= static_cast<size_t>(us) * ch &&
                            avail2 >= static_cast<size_t>(vs) * ch) {
                            const uint8_t* p1 = static_cast<const uint8_t*>(d1.data) + off1;
                            const uint8_t* p2 = static_cast<const uint8_t*>(d2.data) + off2;
                            I420Buffer out_buf;
                            if (out_buf.allocate(self->cfg_.width, self->cfg_.height)) {
                                scale_letterbox_i420(
                                    ptr0, ys, p1, us, p2, vs, w, h,
                                    out_buf.y(), out_buf.y_stride(),
                                    out_buf.u(), out_buf.u_stride(),
                                    out_buf.v(), out_buf.v_stride(),
                                    self->cfg_.width, self->cfg_.height);
                                self->publish_frame(std::move(out_buf));
                            }
                            return;
                        }
                    }
                }
                const int ys = stride0 >= w ? stride0 : w;
                const int cw = (w + 1) / 2;
                const int ch = (h + 1) / 2;
                const int uvs = std::max(cw, ys / 2);
                const size_t y_bytes = static_cast<size_t>(ys) * h;
                const size_t uv_bytes = static_cast<size_t>(uvs) * ch;
                if (avail0 >= y_bytes + uv_bytes * 2u) {
                    I420Buffer out_buf;
                    if (out_buf.allocate(self->cfg_.width, self->cfg_.height)) {
                        scale_letterbox_i420(
                            ptr0, ys, ptr0 + y_bytes, uvs, ptr0 + y_bytes + uv_bytes, uvs, w, h,
                            out_buf.y(), out_buf.y_stride(),
                            out_buf.u(), out_buf.u_stride(),
                            out_buf.v(), out_buf.v_stride(),
                            self->cfg_.width, self->cfg_.height);
                        self->publish_frame(std::move(out_buf));
                    }
                    return;
                }
                break;
            }
            case SPA_VIDEO_FORMAT_YUY2: {
                const int ys = stride0 >= w * 2 ? stride0 : w * 2;
                if (avail0 >= static_cast<size_t>(ys) * h) {
                    yuyv_to_i420_strided(
                        ptr0, ys, w, h,
                        self->scratch_i420_.y(), self->scratch_i420_.y_stride(),
                        self->scratch_i420_.u(), self->scratch_i420_.u_stride(),
                        self->scratch_i420_.v(), self->scratch_i420_.v_stride());
                    converted = true;
                }
                break;
            }
            case SPA_VIDEO_FORMAT_NV12: {
                const int ys = stride0 >= w ? stride0 : w;
                const int ch = (h + 1) / 2;
                if (b->buffer->n_datas >= 2 && b->buffer->datas[1].data != nullptr &&
                    b->buffer->datas[1].chunk != nullptr) {
                    const spa_data& d1 = b->buffer->datas[1];
                    const int uvs = d1.chunk->stride >= ((w + 1) / 2) * 2 ? d1.chunk->stride : ys;
                    const uint32_t off1 = d1.maxsize > 0 ? (d1.chunk->offset % d1.maxsize) : 0;
                    const size_t avail1 = d1.maxsize > 0 ? std::min<size_t>(d1.chunk->size, d1.maxsize - off1) : d1.chunk->size;
                    if (avail0 >= static_cast<size_t>(ys) * h &&
                        avail1 >= static_cast<size_t>(uvs) * ch) {
                        nv12_planes_to_i420(
                            ptr0, ys, static_cast<const uint8_t*>(d1.data) + off1, uvs, w, h,
                            self->scratch_i420_.y(), self->scratch_i420_.y_stride(),
                            self->scratch_i420_.u(), self->scratch_i420_.u_stride(),
                            self->scratch_i420_.v(), self->scratch_i420_.v_stride());
                        converted = true;
                    }
                } else if (avail0 >= static_cast<size_t>(ys) * (h + ch)) {
                    nv12_planes_to_i420(
                        ptr0, ys, ptr0 + static_cast<size_t>(ys) * h, ys, w, h,
                        self->scratch_i420_.y(), self->scratch_i420_.y_stride(),
                        self->scratch_i420_.u(), self->scratch_i420_.u_stride(),
                        self->scratch_i420_.v(), self->scratch_i420_.v_stride());
                    converted = true;
                }
                break;
            }
            case SPA_VIDEO_FORMAT_RGB: {
                const int stride = stride0 >= w * 3 ? stride0 : w * 3;
                if (avail0 >= static_cast<size_t>(stride) * h) {
                    rgb24_to_i420_strided(
                        ptr0, stride, w, h,
                        self->scratch_i420_.y(), self->scratch_i420_.y_stride(),
                        self->scratch_i420_.u(), self->scratch_i420_.u_stride(),
                        self->scratch_i420_.v(), self->scratch_i420_.v_stride());
                    converted = true;
                }
                break;
            }
            case SPA_VIDEO_FORMAT_BGR: {
                const int stride = stride0 >= w * 3 ? stride0 : w * 3;
                if (avail0 >= static_cast<size_t>(stride) * h) {
                    bgr24_to_i420_strided(
                        ptr0, stride, w, h,
                        self->scratch_i420_.y(), self->scratch_i420_.y_stride(),
                        self->scratch_i420_.u(), self->scratch_i420_.u_stride(),
                        self->scratch_i420_.v(), self->scratch_i420_.v_stride());
                    converted = true;
                }
                break;
            }
            case SPA_VIDEO_FORMAT_RGBA:
            case SPA_VIDEO_FORMAT_RGBx: {
                const int stride = stride0 >= w * 4 ? stride0 : w * 4;
                if (avail0 >= static_cast<size_t>(stride) * h) {
                    rgba_to_i420_strided(
                        ptr0, stride, w, h,
                        self->scratch_i420_.y(), self->scratch_i420_.y_stride(),
                        self->scratch_i420_.u(), self->scratch_i420_.u_stride(),
                        self->scratch_i420_.v(), self->scratch_i420_.v_stride());
                    converted = true;
                }
                break;
            }
            case SPA_VIDEO_FORMAT_BGRA:
            case SPA_VIDEO_FORMAT_BGRx: {
                const int stride = stride0 >= w * 4 ? stride0 : w * 4;
                if (avail0 >= static_cast<size_t>(stride) * h) {
                    bgra_to_i420_strided(
                        ptr0, stride, w, h,
                        self->scratch_i420_.y(), self->scratch_i420_.y_stride(),
                        self->scratch_i420_.u(), self->scratch_i420_.u_stride(),
                        self->scratch_i420_.v(), self->scratch_i420_.v_stride());
                    converted = true;
                }
                break;
            }
            default:
                break;
        }

        if (converted) {
            I420Buffer out_buf;
            if (out_buf.allocate(self->cfg_.width, self->cfg_.height)) {
                scale_letterbox_i420(
                    self->scratch_i420_.y(), self->scratch_i420_.y_stride(),
                    self->scratch_i420_.u(), self->scratch_i420_.u_stride(),
                    self->scratch_i420_.v(), self->scratch_i420_.v_stride(),
                    w, h,
                    out_buf.y(), out_buf.y_stride(),
                    out_buf.u(), out_buf.u_stride(),
                    out_buf.v(), out_buf.v_stride(),
                    self->cfg_.width, self->cfg_.height);
                self->publish_frame(std::move(out_buf));
            }
        }
    }

    void publish_frame(I420Buffer&& buf) {
        {
            std::lock_guard<std::mutex> lock(frame_mu_);
            latest_i420_ = std::move(buf);
            ++frame_seq_;
        }
        frame_cv_.notify_one();
    }

    CaptureConfig cfg_{};
    pw_thread_loop* loop_ = nullptr;
    pw_context* ctx_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    spa_hook stream_listener_{};
    spa_video_info_raw raw_info_{};
    bool has_format_ = false;
    bool stream_ready_ = false;
    bool stream_failed_ = false;
    bool closed_ = false;
    std::string stream_error_msg_;
    I420Buffer scratch_i420_;
    std::mutex frame_mu_;
    std::condition_variable frame_cv_;
    I420Buffer latest_i420_;
    uint64_t frame_seq_ = 0;
    uint64_t last_read_seq_ = 0;
};
#endif

class LinuxCameraCapture final : public ICameraCapture {
public:
    bool open(const CaptureConfig& cfg, std::string& err) override {
        close();

        CaptureConfig resolved = cfg;
        if (resolved.device.empty()) {
            const auto cams = enumerate_cameras_platform();
            if (cams.empty()) {
                err = "no Linux camera devices available";
                return false;
            }
            resolved.device = cams[0].id;
        } else if (resolved.device.rfind("pw:", 0) != 0 &&
                   resolved.device.rfind("/dev/", 0) != 0) {
            const auto cams = enumerate_all_cameras_unfiltered();
            const std::string needle = to_lower_ascii(trim_ascii(resolved.device));
            std::string matched_id;
            for (const auto& cam : cams) {
                if (cam.id == resolved.device || cam.name == resolved.device) {
                    matched_id = cam.id;
                    break;
                }
            }
            if (matched_id.empty()) {
                for (const auto& cam : cams) {
                    if (to_lower_ascii(cam.name).find(needle) != std::string::npos ||
                        to_lower_ascii(cam.id).find(needle) != std::string::npos) {
                        matched_id = cam.id;
                        break;
                    }
                }
            }
            if (!matched_id.empty()) {
                resolved.device = matched_id;
            }
        }

#ifdef HAVE_PIPEWIRE
        if (resolved.device.rfind("pw:", 0) == 0) {
            impl_ = std::make_unique<PipewireCameraCapture>();
            return impl_->open(resolved, err);
        }
#else
        if (resolved.device.rfind("pw:", 0) == 0) {
            err = "PipeWire support was not compiled into this binary";
            return false;
        }
#endif

        impl_ = std::make_unique<V4l2CameraCapture>();
        return impl_->open(resolved, err);
    }

    bool read_frame_i420(I420Buffer& out_scaled_i420, int timeout_ms, std::string& err) override {
        if (!impl_) {
            err = "camera capture is not open";
            return false;
        }
        return impl_->read_frame_i420(out_scaled_i420, timeout_ms, err);
    }

    std::string backend_name() const override {
        return impl_ ? impl_->backend_name() : "v4l2";
    }

    void close() override {
        if (impl_) {
            impl_->close();
            impl_.reset();
        }
    }

private:
    std::unique_ptr<ICameraCapture> impl_;
};

}  // namespace

std::vector<std::string> probe_capture_backends_linux() {
    std::vector<std::string> backends;
    backends.emplace_back("v4l2");
#ifdef HAVE_PIPEWIRE
    std::vector<PipeWireNodeRecord> nodes;
    bool pw_ok = false;
    if (probe_pipewire_nodes(nodes, pw_ok) && pw_ok) {
        backends.emplace_back("pipewire");
    }
#endif
    return backends;
}

std::vector<CameraInfo> enumerate_cameras_platform() {
    const std::vector<CameraInfo> all = enumerate_all_cameras_unfiltered();
    std::vector<CameraInfo> real_cams;
    std::vector<CameraInfo> virtual_cams;

    for (const auto& cam : all) {
        if (is_ir_or_depth_camera_name(cam.name)) {
            continue;
        }
        if (is_ignored_virtual_or_ir_camera(cam.name)) {
            virtual_cams.push_back(cam);
        } else {
            real_cams.push_back(cam);
        }
    }

    if (!real_cams.empty()) {
        return real_cams;
    }
    if (!virtual_cams.empty()) {
        return virtual_cams;
    }
    return all;
}

std::unique_ptr<ICameraCapture> create_camera_capture() {
    return std::make_unique<LinuxCameraCapture>();
}

}  // namespace czmh
