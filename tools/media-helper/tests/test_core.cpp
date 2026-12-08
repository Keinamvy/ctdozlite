#include "../src/backend.hpp"
#include "../src/pixel_ops.hpp"
#include "../src/protocol.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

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

bool test_frame_header_roundtrip() {
    CHECK(czmh::kFrameHeaderSize == 16);

    czmh::FrameHeader h;
    h.kind = czmh::kFrameKindH264Au;
    h.flags = czmh::kFrameFlagIdr;
    h.reserved = 0x5A3Cu;
    h.width = 320u;
    h.height = 240u;
    h.payload_len = 0x12345678u;

    const auto enc = czmh::encode_frame_header(h);
    CHECK(enc[0] == 'C' && enc[1] == 'Z' && enc[2] == 'M' && enc[3] == 'H');
    CHECK(enc[4] == 1u);
    CHECK(enc[5] == 1u);
    CHECK(enc[6] == 0x3Cu && enc[7] == 0x5Au);
    CHECK(enc[8] == 0x40u && enc[9] == 0x01u);
    CHECK(enc[10] == 0xF0u && enc[11] == 0x00u);
    CHECK(enc[12] == 0x78u && enc[13] == 0x56u && enc[14] == 0x34u && enc[15] == 0x12u);

    czmh::FrameHeader dec;
    CHECK(czmh::decode_frame_header(enc.data(), enc.size(), dec));
    CHECK(dec.kind == h.kind);
    CHECK(dec.flags == h.flags);
    CHECK(dec.reserved == h.reserved);
    CHECK(dec.width == h.width);
    CHECK(dec.height == h.height);
    CHECK(dec.payload_len == h.payload_len);

    czmh::FrameHeader preview;
    preview.kind = czmh::kFrameKindPreviewRgba;
    preview.flags = 0;
    preview.reserved = 0;
    preview.width = 160;
    preview.height = 120;
    preview.payload_len = 160u * 120u * 4u;
    const auto penc = czmh::encode_frame_header(preview);
    CHECK(czmh::decode_frame_header(penc.data(), penc.size(), dec));
    CHECK(dec.kind == czmh::kFrameKindPreviewRgba);
    CHECK(dec.flags == 0);
    CHECK(dec.width == 160);
    CHECK(dec.height == 120);
    CHECK(dec.payload_len == 76800u);

    // Bounds and invalid header checks.
    CHECK(!czmh::decode_frame_header(nullptr, 16, dec));
    CHECK(!czmh::decode_frame_header(enc.data(), 15, dec));

    auto bad_magic = enc;
    bad_magic[3] = 'X';
    CHECK(!czmh::decode_frame_header(bad_magic.data(), bad_magic.size(), dec));

    auto bad_kind = enc;
    bad_kind[4] = 99;
    CHECK(!czmh::decode_frame_header(bad_kind.data(), bad_kind.size(), dec));
    bad_kind[4] = 0;
    CHECK(!czmh::decode_frame_header(bad_kind.data(), bad_kind.size(), dec));
    return true;
}

bool test_pipe_frame_io() {
#ifndef _WIN32
    int fds[2] = {-1, -1};
    CHECK(::pipe(fds) == 0);

    const std::vector<uint8_t> payload = {10, 20, 30, 40, 50, 60, 70, 80};
    const bool wok = czmh::write_frame(
        fds[1], czmh::kFrameKindPreviewRgba, 0, 2, 1, payload.data(), payload.size());
    ::close(fds[1]);
    CHECK(wok);

    uint8_t hdr_buf[czmh::kFrameHeaderSize]{};
    bool eof = false;
    CHECK(czmh::read_exact(fds[0], hdr_buf, sizeof(hdr_buf), &eof));
    CHECK(!eof);

    czmh::FrameHeader hdr;
    CHECK(czmh::decode_frame_header(hdr_buf, sizeof(hdr_buf), hdr));
    CHECK(hdr.kind == czmh::kFrameKindPreviewRgba);
    CHECK(hdr.width == 2);
    CHECK(hdr.height == 1);
    CHECK(hdr.payload_len == payload.size());

    std::vector<uint8_t> got_payload(hdr.payload_len);
    CHECK(czmh::read_exact(fds[0], got_payload.data(), got_payload.size(), &eof));
    CHECK(got_payload == payload);

    uint8_t extra = 0;
    CHECK(!czmh::read_exact(fds[0], &extra, 1, &eof));
    CHECK(eof);
    ::close(fds[0]);
#endif
    return true;
}

bool test_json_escape() {
    CHECK(czmh::json_escape("") == "");
    CHECK(czmh::json_escape("simple_cam-0") == "simple_cam-0");
    CHECK(czmh::json_escape("a\"b\\c") == "a\\\"b\\\\c");
    CHECK(czmh::json_escape("\b\f\n\r\t") == "\\b\\f\\n\\r\\t");

    const std::string ctrl("\x00\x01\x1f", 3);
    CHECK(czmh::json_escape(ctrl) == "\\u0000\\u0001\\u001f");

    // Preserve UTF-8 Vietnamese camera names cleanly while escaping quotes and backslashes.
    const std::string vn = "Máy ảnh tích hợp (HD) \"Pro\" C:\\cam\\0";
    const std::string expected = "Máy ảnh tích hợp (HD) \\\"Pro\\\" C:\\\\cam\\\\0";
    CHECK(czmh::json_escape(vn) == expected);
    return true;
}

bool test_annexb_aud_splitting() {
    const std::vector<uint8_t> aud4(czmh::kH264Aud.begin(), czmh::kH264Aud.end());
    const std::vector<uint8_t> aud3 = {0x00, 0x00, 0x01, 0x09, 0xF0};
    const std::vector<uint8_t> sps = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1E};
    const std::vector<uint8_t> pps = {0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80};
    const std::vector<uint8_t> idr = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21};
    const std::vector<uint8_t> p1 = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x11, 0x22};
    const std::vector<uint8_t> p2 = {0x00, 0x00, 0x01, 0x41, 0x9B, 0x33, 0x44};

    std::vector<uint8_t> au1;
    au1.insert(au1.end(), aud4.begin(), aud4.end());
    au1.insert(au1.end(), sps.begin(), sps.end());
    au1.insert(au1.end(), pps.begin(), pps.end());
    au1.insert(au1.end(), idr.begin(), idr.end());

    std::vector<uint8_t> au2;
    au2.insert(au2.end(), aud4.begin(), aud4.end());
    au2.insert(au2.end(), p1.begin(), p1.end());

    std::vector<uint8_t> au3;
    au3.insert(au3.end(), aud3.begin(), aud3.end());
    au3.insert(au3.end(), p2.begin(), p2.end());

    std::vector<uint8_t> stream = {0xFF, 0xAA, 0x00};  // Leading noise before first start code.
    stream.insert(stream.end(), au1.begin(), au1.end());
    stream.insert(stream.end(), au2.begin(), au2.end());
    stream.insert(stream.end(), au3.begin(), au3.end());

    const auto one_shot = czmh::extract_annexb_access_units(stream.data(), stream.size(), true);
    CHECK(one_shot.size() == 3);
    CHECK(one_shot[0] == au1);
    CHECK(one_shot[1] == au2);
    CHECK(one_shot[2] == au3);

    // Byte-by-byte streaming split test.
    czmh::AnnexBExtractor extractor;
    std::vector<std::vector<uint8_t>> byte_aus;
    for (size_t i = 0; i < stream.size(); ++i) {
        extractor.feed(&stream[i], 1, byte_aus);
    }
    CHECK(extractor.has_pending_vcl());
    extractor.flush(byte_aus);
    CHECK(!extractor.has_pending_vcl());
    CHECK(!extractor.has_pending_data());
    CHECK(byte_aus.size() == 3);
    CHECK(byte_aus[0] == au1);
    CHECK(byte_aus[1] == au2);
    CHECK(byte_aus[2] == au3);

    // 5-byte arbitrary chunk split test (splits inside start codes).
    extractor.reset();
    std::vector<std::vector<uint8_t>> chunk_aus;
    for (size_t off = 0; off < stream.size(); off += 5) {
        const size_t n = std::min<size_t>(5, stream.size() - off);
        extractor.feed(stream.data() + off, n, chunk_aus);
    }
    extractor.flush(chunk_aus);
    CHECK(chunk_aus == one_shot);
    return true;
}

bool test_annexb_no_aud_slice_fallback() {
    const std::vector<uint8_t> sps = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1E};
    const std::vector<uint8_t> pps = {0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80};
    // Primary slice (first_mb_in_slice == 0 -> MSB 1 in second byte: 0x88).
    const std::vector<uint8_t> idr0 = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84};
    // Continuation slice of same IDR picture (first_mb_in_slice > 0 -> MSB 0: 0x01).
    const std::vector<uint8_t> idr1 = {0x00, 0x00, 0x00, 0x01, 0x65, 0x01, 0x55};
    const std::vector<uint8_t> p1 = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22};
    const std::vector<uint8_t> p2 = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9B, 0x33};

    std::vector<uint8_t> expected_au1;
    expected_au1.insert(expected_au1.end(), sps.begin(), sps.end());
    expected_au1.insert(expected_au1.end(), pps.begin(), pps.end());
    expected_au1.insert(expected_au1.end(), idr0.begin(), idr0.end());
    expected_au1.insert(expected_au1.end(), idr1.begin(), idr1.end());

    std::vector<uint8_t> stream = expected_au1;
    stream.insert(stream.end(), p1.begin(), p1.end());
    stream.insert(stream.end(), p2.begin(), p2.end());

    czmh::AnnexBExtractor extractor;
    std::vector<std::vector<uint8_t>> aus;
    for (size_t off = 0; off < stream.size(); off += 3) {
        const size_t n = std::min<size_t>(3, stream.size() - off);
        extractor.feed(stream.data() + off, n, aus);
    }
    extractor.flush(aus);

    CHECK(aus.size() == 3);
    CHECK(aus[0] == expected_au1);
    CHECK(aus[1] == p1);
    CHECK(aus[2] == p2);
    return true;
}

bool check_solid_rgba(const std::vector<uint8_t>& rgba, int w, int h,
                      uint8_t er, uint8_t eg, uint8_t eb, int tol) {
    for (int i = 0; i < w * h; ++i) {
        const uint8_t r = rgba[static_cast<size_t>(i) * 4u + 0u];
        const uint8_t g = rgba[static_cast<size_t>(i) * 4u + 1u];
        const uint8_t b = rgba[static_cast<size_t>(i) * 4u + 2u];
        const uint8_t a = rgba[static_cast<size_t>(i) * 4u + 3u];
        if (std::abs(static_cast<int>(r) - static_cast<int>(er)) > tol ||
            std::abs(static_cast<int>(g) - static_cast<int>(eg)) > tol ||
            std::abs(static_cast<int>(b) - static_cast<int>(eb)) > tol ||
            a != 255) {
            std::fprintf(stderr, "Color mismatch at pixel %d: got (%u,%u,%u,%u) expected (%u,%u,%u,255)\n",
                         i, r, g, b, a, er, eg, eb);
            return false;
        }
    }
    return true;
}

bool test_pixel_ops_color_accuracy() {
    struct ColorCase {
        uint8_t r, g, b;
        int tol;
    };
    const ColorCase cases[] = {
        {0, 0, 0, 0},
        {255, 255, 255, 0},
        {255, 0, 0, 2},
        {0, 255, 0, 2},
        {0, 0, 255, 2},
    };
    const int dims[][2] = {{8, 8}, {7, 5}};

    for (const auto& dim : dims) {
        const int w = dim[0];
        const int h = dim[1];
        for (const auto& c : cases) {
            std::vector<uint8_t> rgba_in(static_cast<size_t>(w) * h * 4u);
            for (int i = 0; i < w * h; ++i) {
                rgba_in[static_cast<size_t>(i) * 4u + 0u] = c.r;
                rgba_in[static_cast<size_t>(i) * 4u + 1u] = c.g;
                rgba_in[static_cast<size_t>(i) * 4u + 2u] = c.b;
                rgba_in[static_cast<size_t>(i) * 4u + 3u] = 123;
            }
            czmh::I420Buffer i420;
            CHECK(i420.allocate(w, h));
            czmh::rgba_to_i420(rgba_in.data(), w, h, i420.y(), i420.u(), i420.v());

            std::vector<uint8_t> rgba_out(static_cast<size_t>(w) * h * 4u, 99);
            czmh::i420_to_rgba(
                i420.y(), i420.y_stride(),
                i420.u(), i420.u_stride(),
                i420.v(), i420.v_stride(),
                w, h, rgba_out.data());
            CHECK(check_solid_rgba(rgba_out, w, h, c.r, c.g, c.b, c.tol));
        }
    }

    // Verify both Y=0 and Y=16 (with neutral U=128, V=128) yield exact pure black (0,0,0,255).
    czmh::I420Buffer black0;
    CHECK(black0.allocate(4, 4));
    std::memset(black0.y(), 0, black0.y_size());
    std::vector<uint8_t> rgba_black0(4u * 4u * 4u, 77);
    czmh::i420_to_rgba(
        black0.y(), black0.y_stride(),
        black0.u(), black0.u_stride(),
        black0.v(), black0.v_stride(),
        4, 4, rgba_black0.data());
    CHECK(check_solid_rgba(rgba_black0, 4, 4, 0, 0, 0, 0));
    return true;
}

bool test_pixel_ops_yuyv_nv12_rgb_bgr_bgra() {
    const int w = 8;
    const int h = 4;

    // YUYV green (BT.601 TV-range: Y=145, U=54, V=34).
    std::vector<uint8_t> yuyv(static_cast<size_t>(w) * h * 2u);
    for (int i = 0; i < (w * h) / 2; ++i) {
        yuyv[static_cast<size_t>(i) * 4u + 0u] = 145;
        yuyv[static_cast<size_t>(i) * 4u + 1u] = 54;
        yuyv[static_cast<size_t>(i) * 4u + 2u] = 145;
        yuyv[static_cast<size_t>(i) * 4u + 3u] = 34;
    }
    czmh::I420Buffer i420;
    CHECK(i420.allocate(w, h));
    czmh::yuyv_to_i420(yuyv.data(), w, h, i420.y(), i420.u(), i420.v());
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u);
    czmh::i420_to_rgba(i420.y(), i420.y_stride(), i420.u(), i420.u_stride(),
                       i420.v(), i420.v_stride(), w, h, rgba.data());
    CHECK(check_solid_rgba(rgba, w, h, 0, 255, 0, 2));

    // NV12 with padded strides (Y stride=16, UV stride=16) for red (Y=82, U=90, V=240).
    const int y_stride = 16;
    const int uv_stride = 16;
    std::vector<uint8_t> nv12(static_cast<size_t>(y_stride) * h +
                              static_cast<size_t>(uv_stride) * (h / 2), 0);
    for (int r = 0; r < h; ++r) {
        std::memset(nv12.data() + static_cast<size_t>(r) * y_stride, 82, w);
    }
    uint8_t* uv_base = nv12.data() + static_cast<size_t>(y_stride) * h;
    for (int r = 0; r < h / 2; ++r) {
        for (int c = 0; c < w / 2; ++c) {
            uv_base[static_cast<size_t>(r) * uv_stride + c * 2] = 90;
            uv_base[static_cast<size_t>(r) * uv_stride + c * 2 + 1] = 240;
        }
    }
    czmh::nv12_to_i420(nv12.data(), y_stride, uv_stride, w, h, i420.y(), i420.u(), i420.v());
    czmh::i420_to_rgba(i420.y(), i420.y_stride(), i420.u(), i420.u_stride(),
                       i420.v(), i420.v_stride(), w, h, rgba.data());
    CHECK(check_solid_rgba(rgba, w, h, 255, 0, 0, 2));

    // RGB24 pure blue (0, 0, 255).
    std::vector<uint8_t> rgb24(static_cast<size_t>(w) * h * 3u);
    for (int i = 0; i < w * h; ++i) {
        rgb24[i * 3 + 0] = 0;
        rgb24[i * 3 + 1] = 0;
        rgb24[i * 3 + 2] = 255;
    }
    czmh::rgb24_to_i420(rgb24.data(), w, h, i420.y(), i420.u(), i420.v());
    czmh::i420_to_rgba(i420.y(), i420.y_stride(), i420.u(), i420.u_stride(),
                       i420.v(), i420.v_stride(), w, h, rgba.data());
    CHECK(check_solid_rgba(rgba, w, h, 0, 0, 255, 2));

    // BGR24 red: B=0, G=0, R=255.
    std::vector<uint8_t> bgr24(static_cast<size_t>(w) * h * 3u);
    for (int i = 0; i < w * h; ++i) {
        bgr24[i * 3 + 0] = 0;
        bgr24[i * 3 + 1] = 0;
        bgr24[i * 3 + 2] = 255;
    }
    czmh::bgr24_to_i420(bgr24.data(), w, h, i420.y(), i420.u(), i420.v());
    czmh::i420_to_rgba(i420.y(), i420.y_stride(), i420.u(), i420.u_stride(),
                       i420.v(), i420.v_stride(), w, h, rgba.data());
    CHECK(check_solid_rgba(rgba, w, h, 255, 0, 0, 2));

    // BGRA green: B=0, G=255, R=0, A=255.
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u);
    for (int i = 0; i < w * h; ++i) {
        bgra[i * 4 + 0] = 0;
        bgra[i * 4 + 1] = 255;
        bgra[i * 4 + 2] = 0;
        bgra[i * 4 + 3] = 255;
    }
    czmh::bgra_to_i420(bgra.data(), w, h, i420.y(), i420.u(), i420.v());
    czmh::i420_to_rgba(i420.y(), i420.y_stride(), i420.u(), i420.u_stride(),
                       i420.v(), i420.v_stride(), w, h, rgba.data());
    CHECK(check_solid_rgba(rgba, w, h, 0, 255, 0, 2));

    return true;
}

bool test_scale_letterbox() {
    // 1. Landscape 16:9 (160x90) -> 4:3 (320x240) => active 320x180, top/bottom black bars [0..30) & [210..240).
    const int sw = 160;
    const int sh = 90;
    const int dw = 320;
    const int dh = 240;

    std::vector<uint8_t> src_rgba(static_cast<size_t>(sw) * sh * 4u);
    for (int i = 0; i < sw * sh; ++i) {
        src_rgba[i * 4 + 0] = 255;
        src_rgba[i * 4 + 1] = 0;
        src_rgba[i * 4 + 2] = 0;
        src_rgba[i * 4 + 3] = 255;
    }
    czmh::I420Buffer src;
    CHECK(src.allocate(sw, sh));
    czmh::rgba_to_i420(src_rgba.data(), sw, sh, src.y(), src.u(), src.v());

    // Direct I420 -> scaled letterboxed RGBA.
    std::vector<uint8_t> dst_rgba(static_cast<size_t>(dw) * dh * 4u, 77);
    czmh::scale_letterbox_i420_to_rgba(
        src.y(), src.y_stride(),
        src.u(), src.u_stride(),
        src.v(), src.v_stride(),
        sw, sh, dst_rgba.data(), dw, dh);

    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            const size_t idx = (static_cast<size_t>(y) * dw + x) * 4u;
            const uint8_t r = dst_rgba[idx + 0];
            const uint8_t g = dst_rgba[idx + 1];
            const uint8_t b = dst_rgba[idx + 2];
            const uint8_t a = dst_rgba[idx + 3];
            CHECK(a == 255);
            if (y < 30 || y >= 210) {
                CHECK(r == 0 && g == 0 && b == 0);
            } else {
                CHECK(r >= 253 && g <= 2 && b <= 2);
            }
        }
    }

    // I420 -> scaled letterboxed I420 -> RGBA.
    czmh::I420Buffer dst_i420;
    CHECK(dst_i420.allocate(dw, dh));
    czmh::scale_letterbox_i420(
        src.y(), src.y_stride(),
        src.u(), src.u_stride(),
        src.v(), src.v_stride(),
        sw, sh,
        dst_i420.y(), dst_i420.y_stride(),
        dst_i420.u(), dst_i420.u_stride(),
        dst_i420.v(), dst_i420.v_stride(),
        dw, dh);
    std::vector<uint8_t> decoded_from_i420(static_cast<size_t>(dw) * dh * 4u, 77);
    czmh::i420_to_rgba(
        dst_i420.y(), dst_i420.y_stride(),
        dst_i420.u(), dst_i420.u_stride(),
        dst_i420.v(), dst_i420.v_stride(),
        dw, dh, decoded_from_i420.data());

    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            const size_t idx = (static_cast<size_t>(y) * dw + x) * 4u;
            const uint8_t r = decoded_from_i420[idx + 0];
            const uint8_t g = decoded_from_i420[idx + 1];
            const uint8_t b = decoded_from_i420[idx + 2];
            const uint8_t a = decoded_from_i420[idx + 3];
            CHECK(a == 255);
            if (y < 30 || y >= 210) {
                CHECK(r == 0 && g == 0 && b == 0);
            } else {
                CHECK(r >= 253 && g <= 2 && b <= 2);
            }
        }
    }

    // 2. Portrait 9:16 (90x160) -> 4:3 (320x240) => pillarboxed left/right exact pure black (0,0,0,255).
    const int pw = 90;
    const int ph = 160;
    std::vector<uint8_t> portrait_rgba(static_cast<size_t>(pw) * ph * 4u);
    for (int i = 0; i < pw * ph; ++i) {
        portrait_rgba[i * 4 + 0] = 0;
        portrait_rgba[i * 4 + 1] = 0;
        portrait_rgba[i * 4 + 2] = 255;
        portrait_rgba[i * 4 + 3] = 255;
    }
    czmh::I420Buffer portrait;
    CHECK(portrait.allocate(pw, ph));
    czmh::rgba_to_i420(portrait_rgba.data(), pw, ph, portrait.y(), portrait.u(), portrait.v());
    czmh::scale_letterbox_i420_to_rgba(
        portrait.y(), portrait.y_stride(),
        portrait.u(), portrait.u_stride(),
        portrait.v(), portrait.v_stride(),
        pw, ph, dst_rgba.data(), dw, dh);

    // fit_w = round(90 * 240 / 160) = 135, pad_x = (320 - 135) / 2 = 92 => active [92..227).
    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            const size_t idx = (static_cast<size_t>(y) * dw + x) * 4u;
            const uint8_t r = dst_rgba[idx + 0];
            const uint8_t g = dst_rgba[idx + 1];
            const uint8_t b = dst_rgba[idx + 2];
            const uint8_t a = dst_rgba[idx + 3];
            CHECK(a == 255);
            if (x < 92 || x >= 227) {
                CHECK(r == 0 && g == 0 && b == 0);
            } else {
                CHECK(b >= 253 && r <= 2 && g <= 2);
            }
        }
    }

    // 3. Identity 1:1 size fast path.
    czmh::I420Buffer id_buf;
    CHECK(id_buf.allocate(64, 64));
    std::vector<uint8_t> id_rgba(64u * 64u * 4u, 55);
    czmh::scale_letterbox_i420_to_rgba(
        id_buf.y(), id_buf.y_stride(),
        id_buf.u(), id_buf.u_stride(),
        id_buf.v(), id_buf.v_stride(),
        64, 64, id_rgba.data(), 64, 64);
    CHECK(check_solid_rgba(id_rgba, 64, 64, 0, 0, 0, 0));
    return true;
}

bool test_i420_buffer_helpers() {
    czmh::I420Buffer buf;
    CHECK(!buf.valid());
    CHECK(!buf.allocate(0, 240));
    CHECK(!buf.allocate(320, -1));
    CHECK(buf.allocate(320, 240));
    CHECK(buf.valid());
    CHECK(buf.y_stride() == 320);
    CHECK(buf.u_stride() == 160);
    CHECK(buf.v_stride() == 160);
    CHECK(buf.y_size() == 320u * 240u);
    CHECK(buf.uv_plane_size() == 160u * 120u);
    CHECK(buf.y()[0] == 16);
    CHECK(buf.u()[0] == 128);
    CHECK(buf.v()[0] == 128);
    return true;
}

}  // namespace

int main() {
    run_test("frame_header_roundtrip", test_frame_header_roundtrip);
    run_test("pipe_frame_io", test_pipe_frame_io);
    run_test("json_escape", test_json_escape);
    run_test("annexb_aud_splitting", test_annexb_aud_splitting);
    run_test("annexb_no_aud_slice_fallback", test_annexb_no_aud_slice_fallback);
    run_test("pixel_ops_color_accuracy", test_pixel_ops_color_accuracy);
    run_test("pixel_ops_yuyv_nv12_rgb_bgr_bgra", test_pixel_ops_yuyv_nv12_rgb_bgr_bgra);
    run_test("scale_letterbox", test_scale_letterbox);
    run_test("i420_buffer_helpers", test_i420_buffer_helpers);

    std::printf("\nRan %d tests, %d failed.\n", g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
