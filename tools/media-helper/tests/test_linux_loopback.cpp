#include "../src/backend.hpp"
#include "../src/pixel_ops.hpp"
#include "../src/protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_tests_run = 0;
int g_tests_failed = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return false;                                                                \
        }                                                                                \
    } while (false)

void run_test(const char* name, bool (*fn)()) {
    ++g_tests_run;
    if (fn()) {
        std::printf("[PASS] %s\n", name);
    } else {
        ++g_tests_failed;
        std::printf("[FAIL] %s\n", name);
    }
}

czmh::I420Buffer make_rgb_bands_letterboxed_320x240(int shift_px) {
    const int sw = 320;
    const int sh = 180;
    std::vector<uint8_t> rgba(static_cast<size_t>(sw) * sh * 4u);
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            const int sx = (x + shift_px) % sw;
            uint8_t r = 0;
            uint8_t g = 0;
            uint8_t b = 0;
            if (sx < sw / 3) {
                r = 255;
            } else if (sx < (2 * sw) / 3) {
                g = 255;
            } else {
                b = 255;
            }
            const size_t idx = (static_cast<size_t>(y) * sw + x) * 4u;
            rgba[idx + 0] = r;
            rgba[idx + 1] = g;
            rgba[idx + 2] = b;
            rgba[idx + 3] = 255;
        }
    }

    czmh::I420Buffer src;
    src.allocate(sw, sh);
    czmh::rgba_to_i420(rgba.data(), sw, sh, src.y(), src.u(), src.v());

    czmh::I420Buffer dst;
    dst.allocate(320, 240);
    czmh::scale_letterbox_i420(
        src.y(), src.y_stride(),
        src.u(), src.u_stride(),
        src.v(), src.v_stride(),
        sw, sh,
        dst.y(), dst.y_stride(),
        dst.u(), dst.u_stride(),
        dst.v(), dst.v_stride(),
        320, 240);
    return dst;
}

bool check_pixel_near_black(const czmh::DecodedFrame& frame, int x, int y, int tol) {
    const size_t idx = (static_cast<size_t>(y) * frame.width + x) * 4u;
    return frame.rgba[idx + 0] <= tol &&
           frame.rgba[idx + 1] <= tol &&
           frame.rgba[idx + 2] <= tol &&
           frame.rgba[idx + 3] == 255;
}

bool test_probe_capabilities() {
    const czmh::ProbeResult probe = czmh::probe_platform_capabilities();
    CHECK(!probe.capture_backends.empty());
    CHECK(std::find(probe.capture_backends.begin(), probe.capture_backends.end(), "v4l2") !=
          probe.capture_backends.end());
    CHECK(probe.h264_encode == "openh264");
    CHECK(probe.h264_decode == "openh264");
    CHECK(!probe.encode_hw);
    CHECK(!probe.decode_hw);

    std::printf("  probe capture_backends=%zu enc=%s dec=%s\n",
                probe.capture_backends.size(),
                probe.h264_encode.c_str(),
                probe.h264_decode.c_str());
    return true;
}

bool test_openh264_encode_decode_loopback() {
    auto enc = czmh::create_h264_encoder(true);
    CHECK(enc != nullptr);
    CHECK(enc->backend_name() == "openh264");
    CHECK(!enc->is_hardware());

    std::string err;
    CHECK(enc->init(320, 240, 15, 400000, err));

    auto dec = czmh::create_h264_decoder(true);
    CHECK(dec != nullptr);
    CHECK(dec->backend_name() == "openh264");
    CHECK(!dec->is_hardware());
    CHECK(dec->init(err));

    constexpr int kNumFrames = 6;
    std::vector<czmh::EncodedFrame> encoded_frames;
    std::vector<uint8_t> raw_stream;

    for (int i = 0; i < kNumFrames; ++i) {
        const czmh::I420Buffer src = make_rgb_bands_letterboxed_320x240(i == 0 ? 0 : 0);
        CHECK(src.valid());

        const bool force_idr = (i == 0 || i == 3);
        czmh::EncodedFrame ef;
        CHECK(enc->encode_i420(src, force_idr, ef, err));
        CHECK(!ef.annexb_data.empty());
        if (force_idr) {
            CHECK(ef.is_idr);
        }

        // Verify raw Annex-B starts cleanly and integrates with kH264Aud framing.
        if (!czmh::starts_with_h264_aud(ef.annexb_data.data(), ef.annexb_data.size())) {
            raw_stream.insert(raw_stream.end(), czmh::kH264Aud.begin(), czmh::kH264Aud.end());
        }
        raw_stream.insert(raw_stream.end(), ef.annexb_data.begin(), ef.annexb_data.end());
        encoded_frames.push_back(std::move(ef));
    }

    std::vector<czmh::DecodedFrame> decoded_frames;
    for (const auto& ef : encoded_frames) {
        czmh::DecodedFrame df;
        bool got_frame = false;
        CHECK(dec->decode_annexb(
            ef.annexb_data.data(), ef.annexb_data.size(), 640, 480, df, got_frame, err));
        if (got_frame) {
            decoded_frames.push_back(std::move(df));
        }
    }
    for (;;) {
        czmh::DecodedFrame df;
        bool got_frame = false;
        CHECK(dec->flush(640, 480, df, got_frame, err));
        if (!got_frame) {
            break;
        }
        decoded_frames.push_back(std::move(df));
    }

    CHECK(decoded_frames.size() >= 3);
    std::printf("  decoded %zu/%d frames at 640x480\n", decoded_frames.size(), kNumFrames);

    for (const auto& df : decoded_frames) {
        CHECK(df.width == 640);
        CHECK(df.height == 480);
        CHECK(df.rgba.size() == 640u * 480u * 4u);

        // Top and bottom letterbox bars (y < 60 and y >= 420; sample safely inside [0..45] and [435..479]).
        for (int x : {20, 160, 320, 480, 620}) {
            CHECK(check_pixel_near_black(df, x, 10, 12));
            CHECK(check_pixel_near_black(df, x, 45, 16));
            CHECK(check_pixel_near_black(df, x, 435, 16));
            CHECK(check_pixel_near_black(df, x, 470, 12));
        }

        // Sample interior of the R/G/B bands at vertical center y = 240.
        const size_t red_idx = (240u * 640u + 100u) * 4u;
        const size_t green_idx = (240u * 640u + 320u) * 4u;
        const size_t blue_idx = (240u * 640u + 540u) * 4u;

        CHECK(df.rgba[red_idx + 0] > 180 && df.rgba[red_idx + 1] < 60 && df.rgba[red_idx + 2] < 60);
        CHECK(df.rgba[green_idx + 1] > 180 && df.rgba[green_idx + 0] < 60 && df.rgba[green_idx + 2] < 60);
        CHECK(df.rgba[blue_idx + 2] > 180 && df.rgba[blue_idx + 0] < 60 && df.rgba[blue_idx + 1] < 60);
    }

    // Also verify AnnexBExtractor + pillarboxed 16:9 decode target (640x360 from 320x240 source -> 480x360 centered).
    auto dec_16_9 = czmh::create_h264_decoder(false);
    CHECK(dec_16_9 != nullptr);
    CHECK(dec_16_9->init(err));

    czmh::AnnexBExtractor extractor;
    std::vector<std::vector<uint8_t>> aus;
    for (size_t off = 0; off < raw_stream.size(); off += 137) {
        const size_t n = std::min<size_t>(137, raw_stream.size() - off);
        extractor.feed(raw_stream.data() + off, n, aus);
    }
    extractor.flush(aus);
    CHECK(aus.size() == kNumFrames);

    int pillar_decoded = 0;
    for (const auto& au : aus) {
        czmh::DecodedFrame df;
        bool got_frame = false;
        CHECK(dec_16_9->decode_annexb(au.data(), au.size(), 640, 360, df, got_frame, err));
        if (got_frame) {
            CHECK(df.width == 640 && df.height == 360);
            CHECK(check_pixel_near_black(df, 20, 180, 8));
            CHECK(check_pixel_near_black(df, 620, 180, 8));
            ++pillar_decoded;
        }
    }
    CHECK(pillar_decoded >= 3);
    return true;
}

bool test_camera_enumeration_and_optional_capture() {
    const std::vector<czmh::CameraInfo> cams = czmh::enumerate_cameras_platform();
    std::printf("  enumerated %zu camera(s)\n", cams.size());
    for (const auto& cam : cams) {
        std::printf("    id=%s name=%s backend=%s\n",
                    cam.id.c_str(), cam.name.c_str(), cam.backend.c_str());
        CHECK(!cam.id.empty());
        CHECK(!cam.name.empty());
        CHECK(!cam.backend.empty());
    }

    if (cams.empty()) {
        std::printf("  no hardware camera present; skipping live capture check\n");
        return true;
    }

    auto cap = czmh::create_camera_capture();
    CHECK(cap != nullptr);

    czmh::CaptureConfig cfg;
    cfg.device = cams[0].id;
    cfg.width = 320;
    cfg.height = 240;
    cfg.fps = 15;
    std::string err;
    if (!cap->open(cfg, err)) {
        std::printf("  camera open skipped (%s)\n", err.c_str());
        return true;
    }

    czmh::I420Buffer frame;
    bool got = false;
    for (int attempt = 0; attempt < 25; ++attempt) {
        err.clear();
        if (cap->read_frame_i420(frame, 150, err)) {
            got = true;
            break;
        }
        if (!err.empty()) {
            std::fprintf(stderr, "camera read error: %s\n", err.c_str());
            cap->close();
            return false;
        }
    }
    cap->close();
    CHECK(got);
    CHECK(frame.valid());
    CHECK(frame.width == 320 && frame.height == 240);
    std::printf("  captured live I420 frame %dx%d via %s\n",
                frame.width, frame.height, cap->backend_name().c_str());
    return true;
}

}  // namespace

int main() {
    run_test("probe_capabilities", test_probe_capabilities);
    run_test("openh264_encode_decode_loopback", test_openh264_encode_decode_loopback);
    run_test("camera_enumeration_and_optional_capture", test_camera_enumeration_and_optional_capture);

    std::printf("\nRan %d tests, %d failed.\n", g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
