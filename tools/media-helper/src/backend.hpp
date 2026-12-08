#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace czmh {

struct CameraInfo {
    std::string id;
    std::string name;
    std::string backend;
};

struct CaptureConfig {
    std::string device;
    int width = 320;
    int height = 240;
    int fps = 15;
    int bitrate = 260000;
};

struct EncodedFrame {
    std::vector<uint8_t> annexb_data;
    bool is_idr = false;
};

struct DecodedFrame {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
};

struct I420Buffer {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> data;

    int y_stride() const noexcept { return width; }
    int chroma_width() const noexcept { return width > 0 ? (width + 1) / 2 : 0; }
    int chroma_height() const noexcept { return height > 0 ? (height + 1) / 2 : 0; }
    int u_stride() const noexcept { return chroma_width(); }
    int v_stride() const noexcept { return chroma_width(); }

    size_t y_size() const noexcept {
        if (width <= 0 || height <= 0) {
            return 0;
        }
        return static_cast<size_t>(y_stride()) * static_cast<size_t>(height);
    }

    size_t uv_plane_size() const noexcept {
        if (width <= 0 || height <= 0) {
            return 0;
        }
        return static_cast<size_t>(chroma_width()) * static_cast<size_t>(chroma_height());
    }

    bool valid() const noexcept {
        if (width <= 0 || height <= 0) {
            return false;
        }
        const size_t ys = y_size();
        const size_t uvs = uv_plane_size();
        return data.size() >= ys + uvs * 2u;
    }

    bool allocate(int w, int h) {
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192) {
            width = 0;
            height = 0;
            data.clear();
            return false;
        }
        width = w;
        height = h;
        const size_t ys = y_size();
        const size_t uvs = uv_plane_size();
        data.resize(ys + uvs * 2u);
        std::memset(data.data(), 16, ys);
        std::memset(data.data() + ys, 128, uvs * 2u);
        return true;
    }

    uint8_t* y() noexcept { return valid() ? data.data() : nullptr; }
    const uint8_t* y() const noexcept { return valid() ? data.data() : nullptr; }

    uint8_t* u() noexcept { return valid() ? data.data() + y_size() : nullptr; }
    const uint8_t* u() const noexcept { return valid() ? data.data() + y_size() : nullptr; }

    uint8_t* v() noexcept { return valid() ? data.data() + y_size() + uv_plane_size() : nullptr; }
    const uint8_t* v() const noexcept { return valid() ? data.data() + y_size() + uv_plane_size() : nullptr; }
};

class ICameraCapture {
public:
    virtual ~ICameraCapture() = default;

    virtual bool open(const CaptureConfig& cfg, std::string& err) = 0;

    // Reads one frame scaled into I420. On transient timeout with no error,
    // returns false and leaves `err` empty; on fatal failure, populates `err`.
    virtual bool read_frame_i420(I420Buffer& out_scaled_i420, int timeout_ms, std::string& err) = 0;

    virtual std::string backend_name() const = 0;
    virtual void close() = 0;
};

class IH264Encoder {
public:
    virtual ~IH264Encoder() = default;

    virtual bool init(int width, int height, int fps, int bitrate, std::string& err) = 0;
    virtual bool encode_i420(const I420Buffer& frame, bool force_idr, EncodedFrame& out, std::string& err) = 0;
    virtual std::string backend_name() const = 0;
    virtual bool is_hardware() const = 0;
};

class IH264Decoder {
public:
    virtual ~IH264Decoder() = default;

    virtual bool init(std::string& err) = 0;
    virtual bool decode_annexb(const uint8_t* data, size_t len,
                               int target_w, int target_h,
                               DecodedFrame& out_rgba, bool& got_frame,
                               std::string& err) = 0;
    virtual bool flush(int target_w, int target_h, DecodedFrame& out_rgba,
                       bool& got_frame, std::string& err) {
        (void)target_w;
        (void)target_h;
        (void)out_rgba;
        (void)err;
        got_frame = false;
        return true;
    }
    virtual std::string backend_name() const = 0;
    virtual bool is_hardware() const = 0;
};

struct ProbeResult {
    std::vector<std::string> capture_backends;
    std::string h264_encode;
    std::string h264_decode;
    bool encode_hw = false;
    bool decode_hw = false;
};

std::vector<CameraInfo> enumerate_cameras_platform();
ProbeResult probe_platform_capabilities();
std::unique_ptr<ICameraCapture> create_camera_capture();
std::unique_ptr<IH264Encoder> create_h264_encoder(bool prefer_hw = true);
std::unique_ptr<IH264Decoder> create_h264_decoder(bool prefer_hw = true);

}  // namespace czmh
