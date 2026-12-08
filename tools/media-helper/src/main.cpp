#include "backend.hpp"
#include "pixel_ops.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace {

volatile std::sig_atomic_t g_stop_requested = 0;

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_stop_requested = 1;
            return TRUE;
        default:
            return FALSE;
    }
}
#else
void handle_stop_signal(int /*sig*/) {
    g_stop_requested = 1;
}
#endif

void install_signal_handlers() {
#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#else
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa {};
    sa.sa_handler = handle_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
#endif
}

int stdin_fd() noexcept {
#ifdef _WIN32
    return ::_fileno(stdin);
#else
    return STDIN_FILENO;
#endif
}

int stdout_fd() noexcept {
#ifdef _WIN32
    return ::_fileno(stdout);
#else
    return STDOUT_FILENO;
#endif
}

std::string platform_os_name() {
#ifdef _WIN32
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

bool parse_int_in_range(const char* text, int min_val, int max_val, int& out) noexcept {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const long val = std::strtol(text, &end, 10);
    if (errno == ERANGE || end == text || *end != '\0') {
        return false;
    }
    if (val < static_cast<long>(min_val) || val > static_cast<long>(max_val)) {
        return false;
    }
    out = static_cast<int>(val);
    return true;
}

bool match_flag_value(int argc, char** argv, int& idx, const char* flag, std::string& val) {
    const std::string_view arg(argv[idx]);
    const std::string_view flag_view(flag);
    if (arg == flag_view) {
        if (idx + 1 >= argc) {
            std::fprintf(stderr, "ctdozlite-media-helper: missing value for %s\n", flag);
            return false;
        }
        val = argv[++idx];
        return true;
    }
    if (arg.size() > flag_view.size() + 1 &&
        arg.substr(0, flag_view.size()) == flag_view &&
        arg[flag_view.size()] == '=') {
        val = std::string(arg.substr(flag_view.size() + 1));
        return true;
    }
    return false;
}

bool is_flag_match(const char* raw_arg, const char* flag) noexcept {
    const std::string_view arg(raw_arg);
    const std::string_view flag_view(flag);
    if (arg == flag_view) {
        return true;
    }
    return arg.size() > flag_view.size() + 1 &&
           arg.substr(0, flag_view.size()) == flag_view &&
           arg[flag_view.size()] == '=';
}

void print_usage() {
    std::fprintf(
        stderr,
        "Usage: ctdozlite-media-helper <subcommand> [options]\n"
        "Subcommands:\n"
        "  probe\n"
        "  list-cameras\n"
        "  capture [--device <id>] [--width 320] [--height 240] [--fps 15] [--bitrate 260000]\n"
        "          [--preview-width 0] [--preview-height 0] [--mode raw-h264|framed]\n"
        "  decode  [--width 640] [--height 480]\n");
}

void poll_stdin_controls(bool& stdin_open, bool& force_idr, bool& quit) {
    if (!stdin_open) {
        return;
    }
    auto process_bytes = [&](const uint8_t* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            if (data[i] == 'K') {
                force_idr = true;
            } else if (data[i] == 'Q') {
                quit = true;
            }
        }
    };

#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE || h == nullptr) {
        stdin_open = false;
        return;
    }
    const DWORD ftype = GetFileType(h);
    if (ftype == FILE_TYPE_PIPE) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
            stdin_open = false;
            return;
        }
        if (avail > 0) {
            uint8_t buf[64];
            const unsigned int chunk = avail > sizeof(buf)
                ? static_cast<unsigned int>(sizeof(buf))
                : static_cast<unsigned int>(avail);
            const int n = ::_read(stdin_fd(), buf, chunk);
            if (n > 0) {
                process_bytes(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                stdin_open = false;
            }
        }
    } else if (ftype == FILE_TYPE_DISK) {
        uint8_t buf[64];
        const int n = ::_read(stdin_fd(), buf, sizeof(buf));
        if (n > 0) {
            process_bytes(buf, static_cast<size_t>(n));
        } else {
            stdin_open = false;
        }
    } else {
        DWORD mode = 0;
        if (GetConsoleMode(h, &mode)) {
            INPUT_RECORD rec[16];
            DWORD events = 0;
            if (PeekConsoleInputA(h, rec, 16, &events) && events > 0) {
                DWORD read_cnt = 0;
                if (ReadConsoleInputA(h, rec, 16, &read_cnt)) {
                    for (DWORD i = 0; i < read_cnt; ++i) {
                        if (rec[i].EventType == KEY_EVENT && rec[i].Event.KeyEvent.bKeyDown) {
                            const char ch = rec[i].Event.KeyEvent.uChar.AsciiChar;
                            if (ch == 'K') {
                                force_idr = true;
                            } else if (ch == 'Q') {
                                quit = true;
                            }
                        }
                    }
                }
            }
        } else {
            stdin_open = false;
        }
    }
#else
    struct pollfd pfd {};
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 0);
    if (pr < 0) {
        if (errno != EINTR) {
            stdin_open = false;
        }
        return;
    }
    if (pr == 0) {
        return;
    }
    if ((pfd.revents & POLLIN) != 0) {
        uint8_t buf[64];
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n > 0) {
            process_bytes(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            stdin_open = false;
        } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
            stdin_open = false;
        }
    } else if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
        stdin_open = false;
    }
#endif
}

int cmd_probe() {
    const czmh::ProbeResult res = czmh::probe_platform_capabilities();
    std::string json = "{\"version\":1,\"os\":\"";
    json += czmh::json_escape(platform_os_name());
    json += "\",\"capture_backends\":[";
    for (size_t i = 0; i < res.capture_backends.size(); ++i) {
        if (i > 0) {
            json.push_back(',');
        }
        json.push_back('"');
        json += czmh::json_escape(res.capture_backends[i]);
        json.push_back('"');
    }
    json += "],\"h264_encode\":\"";
    json += czmh::json_escape(res.h264_encode);
    json += "\",\"h264_decode\":\"";
    json += czmh::json_escape(res.h264_decode);
    json += "\",\"encode_hw\":";
    json += (res.encode_hw ? "true" : "false");
    json += ",\"decode_hw\":";
    json += (res.decode_hw ? "true" : "false");
    json += "}\n";

    if (!czmh::write_exact(stdout_fd(), json.data(), json.size())) {
        return 1;
    }
    return 0;
}

int cmd_list_cameras() {
    const std::vector<czmh::CameraInfo> cams = czmh::enumerate_cameras_platform();
    std::string json = "[";
    for (size_t i = 0; i < cams.size(); ++i) {
        if (i > 0) {
            json.push_back(',');
        }
        json += "{\"id\":\"";
        json += czmh::json_escape(cams[i].id);
        json += "\",\"name\":\"";
        json += czmh::json_escape(cams[i].name);
        json += "\",\"backend\":\"";
        json += czmh::json_escape(cams[i].backend);
        json += "\"}";
    }
    json += "]\n";

    if (!czmh::write_exact(stdout_fd(), json.data(), json.size())) {
        return 1;
    }
    return 0;
}

int cmd_capture(int argc, char** argv) {
    czmh::CaptureConfig cfg;
    int preview_w = 0;
    int preview_h = 0;
    bool framed_mode = false;

    for (int i = 2; i < argc; ++i) {
        std::string val;
        if (is_flag_match(argv[i], "--device")) {
            if (!match_flag_value(argc, argv, i, "--device", val)) {
                return 2;
            }
            cfg.device = std::move(val);
        } else if (is_flag_match(argv[i], "--width")) {
            if (!match_flag_value(argc, argv, i, "--width", val) ||
                !parse_int_in_range(val.c_str(), 16, 4096, cfg.width)) {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --width\n");
                return 2;
            }
        } else if (is_flag_match(argv[i], "--height")) {
            if (!match_flag_value(argc, argv, i, "--height", val) ||
                !parse_int_in_range(val.c_str(), 16, 4096, cfg.height)) {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --height\n");
                return 2;
            }
        } else if (is_flag_match(argv[i], "--fps")) {
            if (!match_flag_value(argc, argv, i, "--fps", val) ||
                !parse_int_in_range(val.c_str(), 1, 120, cfg.fps)) {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --fps\n");
                return 2;
            }
        } else if (is_flag_match(argv[i], "--bitrate")) {
            if (!match_flag_value(argc, argv, i, "--bitrate", val) ||
                !parse_int_in_range(val.c_str(), 1000, 100000000, cfg.bitrate)) {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --bitrate\n");
                return 2;
            }
        } else if (is_flag_match(argv[i], "--preview-width")) {
            if (!match_flag_value(argc, argv, i, "--preview-width", val) ||
                !parse_int_in_range(val.c_str(), 0, 4096, preview_w)) {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --preview-width\n");
                return 2;
            }
        } else if (is_flag_match(argv[i], "--preview-height")) {
            if (!match_flag_value(argc, argv, i, "--preview-height", val) ||
                !parse_int_in_range(val.c_str(), 0, 4096, preview_h)) {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --preview-height\n");
                return 2;
            }
        } else if (is_flag_match(argv[i], "--mode")) {
            if (!match_flag_value(argc, argv, i, "--mode", val)) {
                return 2;
            }
            if (val == "raw-h264") {
                framed_mode = false;
            } else if (val == "framed") {
                framed_mode = true;
            } else {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --mode '%s'\n", val.c_str());
                return 2;
            }
        } else {
            std::fprintf(stderr, "ctdozlite-media-helper: unknown capture option '%s'\n", argv[i]);
            return 2;
        }
    }

    if ((preview_w > 0) != (preview_h > 0) ||
        (preview_w > 0 && (preview_w < 16 || preview_h < 16))) {
        std::fprintf(stderr,
                     "ctdozlite-media-helper: --preview-width and --preview-height must both be 0 or >= 16\n");
        return 2;
    }

    if (cfg.device.empty()) {
        const auto cams = czmh::enumerate_cameras_platform();
        if (cams.empty()) {
            std::fprintf(stderr, "ctdozlite-media-helper: no camera devices available\n");
            return 1;
        }
        cfg.device = cams[0].id;
    }

    auto capture = czmh::create_camera_capture();
    if (!capture) {
        std::fprintf(stderr, "ctdozlite-media-helper: no capture backend available\n");
        return 1;
    }
    std::string err;
    if (!capture->open(cfg, err)) {
        std::fprintf(stderr, "ctdozlite-media-helper: camera open failed: %s\n", err.c_str());
        return 1;
    }

    auto encoder = czmh::create_h264_encoder(true);
    if (!encoder) {
        std::fprintf(stderr, "ctdozlite-media-helper: no H.264 encoder available\n");
        capture->close();
        return 1;
    }
    if (!encoder->init(cfg.width, cfg.height, cfg.fps, cfg.bitrate, err)) {
        std::fprintf(stderr, "ctdozlite-media-helper: encoder init failed: %s\n", err.c_str());
        capture->close();
        return 1;
    }

    std::fprintf(stderr,
                 "ctdozlite-media-helper: capture started device=%s (%s) %dx%d@%dfps encoder=%s hw=%s mode=%s\n",
                 cfg.device.c_str(),
                 capture->backend_name().c_str(),
                 cfg.width,
                 cfg.height,
                 cfg.fps,
                 encoder->backend_name().c_str(),
                 encoder->is_hardware() ? "true" : "false",
                 framed_mode ? "framed" : "raw-h264");

    const int out_fd = stdout_fd();
    const int frame_timeout_ms = std::max(50, 2000 / std::max(1, cfg.fps));
    bool stdin_open = true;
    bool force_idr = true;
    bool quit = false;
    czmh::I420Buffer i420_frame;
    czmh::EncodedFrame encoded;
    std::vector<uint8_t> preview_rgba;
    if (preview_w > 0 && preview_h > 0) {
        preview_rgba.resize(static_cast<size_t>(preview_w) * static_cast<size_t>(preview_h) * 4u);
    }

    int exit_code = 0;
    while (!g_stop_requested && !quit) {
        poll_stdin_controls(stdin_open, force_idr, quit);
        if (quit || g_stop_requested) {
            break;
        }

        err.clear();
        if (!capture->read_frame_i420(i420_frame, frame_timeout_ms, err)) {
            if (!err.empty()) {
                std::fprintf(stderr, "ctdozlite-media-helper: capture read failed: %s\n", err.c_str());
                exit_code = 1;
                break;
            }
            continue;
        }

        if (!i420_frame.valid()) {
            continue;
        }

        err.clear();
        if (!encoder->encode_i420(i420_frame, force_idr, encoded, err)) {
            std::fprintf(stderr, "ctdozlite-media-helper: encode failed: %s\n", err.c_str());
            exit_code = 1;
            break;
        }

        if (!encoded.annexb_data.empty()) {
            force_idr = false;
            if (framed_mode) {
                const uint8_t flags = encoded.is_idr ? czmh::kFrameFlagIdr : 0u;
                if (!czmh::write_frame(
                        out_fd,
                        czmh::kFrameKindH264Au,
                        flags,
                        static_cast<uint16_t>(i420_frame.width),
                        static_cast<uint16_t>(i420_frame.height),
                        encoded.annexb_data.data(),
                        encoded.annexb_data.size())) {
                    break;
                }
            } else {
                if (!czmh::starts_with_h264_aud(encoded.annexb_data.data(), encoded.annexb_data.size())) {
                    if (!czmh::write_exact(out_fd, czmh::kH264Aud.data(), czmh::kH264Aud.size())) {
                        break;
                    }
                }
                if (!czmh::write_exact(out_fd, encoded.annexb_data.data(), encoded.annexb_data.size())) {
                    break;
                }
            }
        }

        if (framed_mode && preview_w > 0 && preview_h > 0) {
            czmh::scale_letterbox_i420_to_rgba(
                i420_frame.y(), i420_frame.y_stride(),
                i420_frame.u(), i420_frame.u_stride(),
                i420_frame.v(), i420_frame.v_stride(),
                i420_frame.width, i420_frame.height,
                preview_rgba.data(), preview_w, preview_h);
            if (!czmh::write_frame(
                    out_fd,
                    czmh::kFrameKindPreviewRgba,
                    0u,
                    static_cast<uint16_t>(preview_w),
                    static_cast<uint16_t>(preview_h),
                    preview_rgba.data(),
                    preview_rgba.size())) {
                break;
            }
        }
    }

    capture->close();
    return exit_code;
}

bool emit_decoded_au(czmh::IH264Decoder& decoder,
                     const uint8_t* data, size_t len,
                     int target_w, int target_h,
                     czmh::DecodedFrame& out_rgba,
                     int out_fd,
                     bool& pipe_closed) {
    if (data == nullptr || len == 0 || pipe_closed) {
        return true;
    }
    bool got_frame = false;
    std::string err;
    if (!decoder.decode_annexb(data, len, target_w, target_h, out_rgba, got_frame, err)) {
        std::fprintf(stderr, "ctdozlite-media-helper: decode error: %s\n", err.c_str());
        return false;
    }
    if (got_frame && !out_rgba.rgba.empty()) {
        if (!czmh::write_exact(out_fd, out_rgba.rgba.data(), out_rgba.rgba.size())) {
            pipe_closed = true;
            return false;
        }
    }
    return true;
}

int cmd_decode(int argc, char** argv) {
    int target_w = 640;
    int target_h = 480;

    for (int i = 2; i < argc; ++i) {
        std::string val;
        if (is_flag_match(argv[i], "--width")) {
            if (!match_flag_value(argc, argv, i, "--width", val) ||
                !parse_int_in_range(val.c_str(), 16, 4096, target_w)) {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --width\n");
                return 2;
            }
        } else if (is_flag_match(argv[i], "--height")) {
            if (!match_flag_value(argc, argv, i, "--height", val) ||
                !parse_int_in_range(val.c_str(), 16, 4096, target_h)) {
                std::fprintf(stderr, "ctdozlite-media-helper: invalid --height\n");
                return 2;
            }
        } else {
            std::fprintf(stderr, "ctdozlite-media-helper: unknown decode option '%s'\n", argv[i]);
            return 2;
        }
    }

    auto decoder = czmh::create_h264_decoder(true);
    if (!decoder) {
        std::fprintf(stderr, "ctdozlite-media-helper: no H.264 decoder available\n");
        return 1;
    }
    std::string err;
    if (!decoder->init(err)) {
        std::fprintf(stderr, "ctdozlite-media-helper: decoder init failed: %s\n", err.c_str());
        return 1;
    }

    std::fprintf(stderr,
                 "ctdozlite-media-helper: decode started target=%dx%d decoder=%s hw=%s\n",
                 target_w,
                 target_h,
                 decoder->backend_name().c_str(),
                 decoder->is_hardware() ? "true" : "false");

    const int in_fd = stdin_fd();
    const int out_fd = stdout_fd();
    czmh::AnnexBExtractor extractor;
    czmh::DecodedFrame out_rgba;
    std::vector<std::vector<uint8_t>> aus;
    std::vector<uint8_t> chunk(64 * 1024);
    bool pipe_closed = false;

    auto process_aus = [&]() {
        for (const auto& au : aus) {
            emit_decoded_au(*decoder, au.data(), au.size(), target_w, target_h, out_rgba, out_fd, pipe_closed);
            if (pipe_closed) {
                break;
            }
        }
        aus.clear();
    };

#ifdef _WIN32
    HANDLE h_stdin = GetStdHandle(STD_INPUT_HANDLE);
    const bool is_pipe = (h_stdin != INVALID_HANDLE_VALUE && h_stdin != nullptr &&
                          GetFileType(h_stdin) == FILE_TYPE_PIPE);
    while (!g_stop_requested && !pipe_closed) {
        if (is_pipe && extractor.has_pending_vcl()) {
            bool got_more = false;
            for (int wait_step = 0; wait_step < 3; ++wait_step) {
                DWORD avail = 0;
                if (!PeekNamedPipe(h_stdin, nullptr, 0, nullptr, &avail, nullptr)) {
                    break;
                }
                if (avail > 0) {
                    got_more = true;
                    break;
                }
                Sleep(5);
            }
            if (!got_more) {
                extractor.flush(aus);
                process_aus();
                if (pipe_closed) {
                    break;
                }
            }
        }
        const int n = ::_read(in_fd, chunk.data(), static_cast<unsigned int>(chunk.size()));
        if (n > 0) {
            extractor.feed(chunk.data(), static_cast<size_t>(n), aus);
            process_aus();
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
#else
    while (!g_stop_requested && !pipe_closed) {
        struct pollfd pfd {};
        pfd.fd = in_fd;
        pfd.events = POLLIN;
        const int timeout_ms = extractor.has_pending_vcl() ? 15 : 100;
        const int pr = ::poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            if (extractor.has_pending_vcl()) {
                extractor.flush(aus);
                process_aus();
            }
            continue;
        }
        if ((pfd.revents & POLLIN) != 0) {
            const ssize_t n = ::read(in_fd, chunk.data(), chunk.size());
            if (n > 0) {
                extractor.feed(chunk.data(), static_cast<size_t>(n), aus);
                process_aus();
            } else if (n == 0) {
                break;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                break;
            }
        } else if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
            break;
        }
    }
#endif

    if (!g_stop_requested && !pipe_closed) {
        extractor.flush(aus);
        process_aus();
        while (!pipe_closed) {
            bool got_frame = false;
            err.clear();
            if (!decoder->flush(target_w, target_h, out_rgba, got_frame, err)) {
                std::fprintf(stderr, "ctdozlite-media-helper: decoder flush error: %s\n", err.c_str());
                break;
            }
            if (!got_frame || out_rgba.rgba.empty()) {
                break;
            }
            if (!czmh::write_exact(out_fd, out_rgba.rgba.data(), out_rgba.rgba.size())) {
                pipe_closed = true;
                break;
            }
        }
    }

    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    czmh::configure_binary_stdio();
    install_signal_handlers();

    if (argc < 2) {
        print_usage();
        return 2;
    }

    const std::string_view cmd(argv[1]);
    if (cmd == "--help" || cmd == "-h") {
        print_usage();
        return 0;
    }
    if (cmd == "probe") {
        return cmd_probe();
    }
    if (cmd == "list-cameras") {
        return cmd_list_cameras();
    }
    if (cmd == "capture") {
        return cmd_capture(argc, argv);
    }
    if (cmd == "decode") {
        return cmd_decode(argc, argv);
    }

    std::fprintf(stderr, "ctdozlite-media-helper: unknown subcommand '%s'\n", argv[1]);
    print_usage();
    return 2;
}
