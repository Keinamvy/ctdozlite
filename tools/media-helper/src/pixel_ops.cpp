#include "pixel_ops.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

namespace czmh {
namespace {

inline constexpr int kFracBits = 10;
inline constexpr int kFracOne = 1 << kFracBits;
inline constexpr int kFracMask = kFracOne - 1;

struct SampleCoord {
    int i0;
    int i1;
    int w1;
};

inline uint8_t clamp_u8_shift8(int32_t val) noexcept {
    if (val <= 0) {
        return 0;
    }
    if (val >= 65280) {
        return 255;
    }
    return static_cast<uint8_t>(val >> 8);
}

inline void bt601_yuv_to_rgba_pixel(int32_t y_val, int32_t u_val, int32_t v_val,
                                    uint8_t* dst) noexcept {
    // Clamp luma at limited-range black floor (Y <= 16) so padded borders stay pure black.
    const int32_t luma = y_val > 16 ? (y_val - 16) : 0;
    const int32_t cu = u_val - 128;
    const int32_t cv = v_val - 128;
    const int32_t c298 = 298 * luma + 128;
    dst[0] = clamp_u8_shift8(c298 + 409 * cv);
    dst[1] = clamp_u8_shift8(c298 - 100 * cu - 208 * cv);
    dst[2] = clamp_u8_shift8(c298 + 516 * cu);
    dst[3] = 255;
}

inline uint8_t rgb_to_y_bt601(int32_t r, int32_t g, int32_t b) noexcept {
    return static_cast<uint8_t>((66 * r + 129 * g + 25 * b + 4096 + 128) >> 8);
}

inline uint8_t rgb_to_u_bt601(int32_t r, int32_t g, int32_t b) noexcept {
    return static_cast<uint8_t>((-38 * r - 74 * g + 112 * b + 32768 + 128) >> 8);
}

inline uint8_t rgb_to_v_bt601(int32_t r, int32_t g, int32_t b) noexcept {
    return static_cast<uint8_t>((112 * r - 94 * g - 18 * b + 32768 + 128) >> 8);
}

template <int BytesPerPixel, int ROff, int GOff, int BOff>
void packed_rgb_to_i420_impl(const uint8_t* src, int src_stride, int w, int h,
                             uint8_t* y_out, int y_stride,
                             uint8_t* u_out, int u_stride,
                             uint8_t* v_out, int v_stride) {
    if (src == nullptr || y_out == nullptr || u_out == nullptr || v_out == nullptr ||
        w <= 0 || h <= 0) {
        return;
    }
    const int cw = (w + 1) / 2;
    if (src_stride < w * BytesPerPixel || y_stride < w || u_stride < cw || v_stride < cw) {
        return;
    }

    for (int y = 0; y < h; y += 2) {
        const uint8_t* srow0 = src + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
        uint8_t* yrow0 = y_out + static_cast<size_t>(y) * static_cast<size_t>(y_stride);
        for (int x = 0; x < w; ++x) {
            const uint8_t* p = srow0 + static_cast<size_t>(x) * BytesPerPixel;
            yrow0[x] = rgb_to_y_bt601(p[ROff], p[GOff], p[BOff]);
        }

        const int y1 = std::min(y + 1, h - 1);
        const uint8_t* srow1 = src + static_cast<size_t>(y1) * static_cast<size_t>(src_stride);
        if (y + 1 < h) {
            uint8_t* yrow1 = y_out + static_cast<size_t>(y + 1) * static_cast<size_t>(y_stride);
            for (int x = 0; x < w; ++x) {
                const uint8_t* p = srow1 + static_cast<size_t>(x) * BytesPerPixel;
                yrow1[x] = rgb_to_y_bt601(p[ROff], p[GOff], p[BOff]);
            }
        }

        const int cy = y >> 1;
        uint8_t* urow = u_out + static_cast<size_t>(cy) * static_cast<size_t>(u_stride);
        uint8_t* vrow = v_out + static_cast<size_t>(cy) * static_cast<size_t>(v_stride);
        for (int cx = 0; cx < cw; ++cx) {
            const int x0 = cx * 2;
            const int x1 = std::min(x0 + 1, w - 1);
            const uint8_t* p00 = srow0 + static_cast<size_t>(x0) * BytesPerPixel;
            const uint8_t* p01 = srow0 + static_cast<size_t>(x1) * BytesPerPixel;
            const uint8_t* p10 = srow1 + static_cast<size_t>(x0) * BytesPerPixel;
            const uint8_t* p11 = srow1 + static_cast<size_t>(x1) * BytesPerPixel;
            const int32_t r = (static_cast<int32_t>(p00[ROff]) + p01[ROff] + p10[ROff] + p11[ROff] + 2) >> 2;
            const int32_t g = (static_cast<int32_t>(p00[GOff]) + p01[GOff] + p10[GOff] + p11[GOff] + 2) >> 2;
            const int32_t b = (static_cast<int32_t>(p00[BOff]) + p01[BOff] + p10[BOff] + p11[BOff] + 2) >> 2;
            urow[cx] = rgb_to_u_bt601(r, g, b);
            vrow[cx] = rgb_to_v_bt601(r, g, b);
        }
    }
}

std::vector<SampleCoord> build_sample_coords(int src_len, int dst_len) {
    std::vector<SampleCoord> coords(static_cast<size_t>(dst_len));
    if (src_len <= 1 || dst_len <= 1) {
        for (int i = 0; i < dst_len; ++i) {
            coords[static_cast<size_t>(i)] = {0, 0, 0};
        }
        return coords;
    }
    const int64_t max_fp = static_cast<int64_t>(src_len - 1) * kFracOne;
    for (int d = 0; d < dst_len; ++d) {
        const int64_t num = (2LL * d + 1) * src_len - dst_len;
        int64_t fp = num <= 0 ? 0 : (num * kFracOne) / (2LL * dst_len);
        if (fp > max_fp) {
            fp = max_fp;
        }
        const int i0 = static_cast<int>(fp >> kFracBits);
        const int w1 = static_cast<int>(fp & kFracMask);
        const int i1 = std::min(i0 + 1, src_len - 1);
        coords[static_cast<size_t>(d)] = {i0, i1, w1};
    }
    return coords;
}

inline int32_t bilinear_sample(const uint8_t* row0, const uint8_t* row1,
                               const SampleCoord& cx, int cy_w1) noexcept {
    const int w0x = kFracOne - cx.w1;
    const int w0y = kFracOne - cy_w1;
    const int32_t top = (w0x * row0[cx.i0] + cx.w1 * row0[cx.i1] + (kFracOne >> 1)) >> kFracBits;
    const int32_t bot = (w0x * row1[cx.i0] + cx.w1 * row1[cx.i1] + (kFracOne >> 1)) >> kFracBits;
    return (w0y * top + cy_w1 * bot + (kFracOne >> 1)) >> kFracBits;
}

void scale_plane_bilinear(const uint8_t* src, int src_stride, int src_w, int src_h,
                          uint8_t* dst, int dst_stride, int dst_w, int dst_h) {
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return;
    }
    if (src_w == dst_w && src_h == dst_h) {
        for (int y = 0; y < dst_h; ++y) {
            std::memcpy(
                dst + static_cast<size_t>(y) * static_cast<size_t>(dst_stride),
                src + static_cast<size_t>(y) * static_cast<size_t>(src_stride),
                static_cast<size_t>(dst_w));
        }
        return;
    }

    const std::vector<SampleCoord> x_coords = build_sample_coords(src_w, dst_w);
    const std::vector<SampleCoord> y_coords = build_sample_coords(src_h, dst_h);
    for (int dy = 0; dy < dst_h; ++dy) {
        const SampleCoord& cy = y_coords[static_cast<size_t>(dy)];
        const uint8_t* row0 = src + static_cast<size_t>(cy.i0) * static_cast<size_t>(src_stride);
        const uint8_t* row1 = src + static_cast<size_t>(cy.i1) * static_cast<size_t>(src_stride);
        uint8_t* out_row = dst + static_cast<size_t>(dy) * static_cast<size_t>(dst_stride);
        for (int dx = 0; dx < dst_w; ++dx) {
            out_row[dx] = static_cast<uint8_t>(
                bilinear_sample(row0, row1, x_coords[static_cast<size_t>(dx)], cy.w1));
        }
    }
}

void compute_letterbox_fit(int src_w, int src_h, int dst_w, int dst_h,
                           bool align_even, int& fit_w, int& fit_h,
                           int& pad_x, int& pad_y) noexcept {
    if (static_cast<int64_t>(src_w) * dst_h > static_cast<int64_t>(src_h) * dst_w) {
        fit_w = dst_w;
        fit_h = static_cast<int>((static_cast<int64_t>(src_h) * dst_w + src_w / 2) / src_w);
    } else {
        fit_h = dst_h;
        fit_w = static_cast<int>((static_cast<int64_t>(src_w) * dst_h + src_h / 2) / src_h);
    }
    fit_w = std::clamp(fit_w, 1, dst_w);
    fit_h = std::clamp(fit_h, 1, dst_h);
    if (align_even) {
        if (dst_w >= 2 && fit_w >= 2) {
            fit_w &= ~1;
        }
        if (dst_h >= 2 && fit_h >= 2) {
            fit_h &= ~1;
        }
        pad_x = ((dst_w - fit_w) / 2) & ~1;
        pad_y = ((dst_h - fit_h) / 2) & ~1;
    } else {
        pad_x = (dst_w - fit_w) / 2;
        pad_y = (dst_h - fit_h) / 2;
    }
}

void fill_plane_rect(uint8_t* dst, int stride, int w, int h, uint8_t value) noexcept {
    for (int y = 0; y < h; ++y) {
        std::memset(dst + static_cast<size_t>(y) * static_cast<size_t>(stride), value,
                    static_cast<size_t>(w));
    }
}

}  // namespace

void i420_to_rgba(const uint8_t* y, int y_stride,
                  const uint8_t* u, int u_stride,
                  const uint8_t* v, int v_stride,
                  int w, int h,
                  uint8_t* rgba_out) {
    if (y == nullptr || u == nullptr || v == nullptr || rgba_out == nullptr || w <= 0 || h <= 0) {
        return;
    }
    const int cw = (w + 1) / 2;
    if (y_stride < w || u_stride < cw || v_stride < cw) {
        return;
    }

    for (int row = 0; row < h; ++row) {
        const uint8_t* y_row = y + static_cast<size_t>(row) * static_cast<size_t>(y_stride);
        const int crow = row >> 1;
        const uint8_t* u_row = u + static_cast<size_t>(crow) * static_cast<size_t>(u_stride);
        const uint8_t* v_row = v + static_cast<size_t>(crow) * static_cast<size_t>(v_stride);
        uint8_t* dst = rgba_out + static_cast<size_t>(row) * static_cast<size_t>(w) * 4u;
        for (int col = 0; col < w; ++col) {
            const int ccol = col >> 1;
            bt601_yuv_to_rgba_pixel(y_row[col], u_row[ccol], v_row[ccol], dst + col * 4);
        }
    }
}

void rgba_to_i420(const uint8_t* rgba, int w, int h,
                  uint8_t* y_out, uint8_t* u_out, uint8_t* v_out) {
    rgba_to_i420_strided(rgba, w * 4, w, h, y_out, w, u_out, (w + 1) / 2, v_out, (w + 1) / 2);
}

void rgba_to_i420_strided(const uint8_t* rgba, int src_stride, int w, int h,
                          uint8_t* y_out, int y_stride,
                          uint8_t* u_out, int u_stride,
                          uint8_t* v_out, int v_stride) {
    packed_rgb_to_i420_impl<4, 0, 1, 2>(
        rgba, src_stride, w, h, y_out, y_stride, u_out, u_stride, v_out, v_stride);
}

void rgb24_to_i420(const uint8_t* rgb, int w, int h,
                   uint8_t* y_out, uint8_t* u_out, uint8_t* v_out) {
    rgb24_to_i420_strided(rgb, w * 3, w, h, y_out, w, u_out, (w + 1) / 2, v_out, (w + 1) / 2);
}

void rgb24_to_i420_strided(const uint8_t* rgb, int src_stride, int w, int h,
                           uint8_t* y_out, int y_stride,
                           uint8_t* u_out, int u_stride,
                           uint8_t* v_out, int v_stride) {
    packed_rgb_to_i420_impl<3, 0, 1, 2>(
        rgb, src_stride, w, h, y_out, y_stride, u_out, u_stride, v_out, v_stride);
}

void bgr24_to_i420(const uint8_t* bgr, int w, int h,
                   uint8_t* y_out, uint8_t* u_out, uint8_t* v_out) {
    bgr24_to_i420_strided(bgr, w * 3, w, h, y_out, w, u_out, (w + 1) / 2, v_out, (w + 1) / 2);
}

void bgr24_to_i420_strided(const uint8_t* bgr, int src_stride, int w, int h,
                           uint8_t* y_out, int y_stride,
                           uint8_t* u_out, int u_stride,
                           uint8_t* v_out, int v_stride) {
    packed_rgb_to_i420_impl<3, 2, 1, 0>(
        bgr, src_stride, w, h, y_out, y_stride, u_out, u_stride, v_out, v_stride);
}

void bgra_to_i420(const uint8_t* bgra, int w, int h,
                  uint8_t* y_out, uint8_t* u_out, uint8_t* v_out) {
    bgra_to_i420_strided(bgra, w * 4, w, h, y_out, w, u_out, (w + 1) / 2, v_out, (w + 1) / 2);
}

void bgra_to_i420_strided(const uint8_t* bgra, int src_stride, int w, int h,
                          uint8_t* y_out, int y_stride,
                          uint8_t* u_out, int u_stride,
                          uint8_t* v_out, int v_stride) {
    packed_rgb_to_i420_impl<4, 2, 1, 0>(
        bgra, src_stride, w, h, y_out, y_stride, u_out, u_stride, v_out, v_stride);
}

void yuyv_to_i420(const uint8_t* yuyv, int w, int h,
                  uint8_t* y_out, uint8_t* u_out, uint8_t* v_out) {
    yuyv_to_i420_strided(yuyv, w * 2, w, h, y_out, w, u_out, (w + 1) / 2, v_out, (w + 1) / 2);
}

void yuyv_to_i420_strided(const uint8_t* yuyv, int src_stride, int w, int h,
                          uint8_t* y_out, int y_stride,
                          uint8_t* u_out, int u_stride,
                          uint8_t* v_out, int v_stride) {
    if (yuyv == nullptr || y_out == nullptr || u_out == nullptr || v_out == nullptr ||
        w <= 0 || h <= 0) {
        return;
    }
    const int cw = (w + 1) / 2;
    const int min_src_stride = (w & 1) != 0 ? (cw * 4) : (w * 2);
    if (src_stride < min_src_stride || y_stride < w || u_stride < cw || v_stride < cw) {
        return;
    }

    for (int y = 0; y < h; y += 2) {
        const uint8_t* srow0 = yuyv + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
        uint8_t* yrow0 = y_out + static_cast<size_t>(y) * static_cast<size_t>(y_stride);
        for (int x = 0; x < w; ++x) {
            yrow0[x] = srow0[static_cast<size_t>(x) * 2u];
        }

        const int y1 = std::min(y + 1, h - 1);
        const uint8_t* srow1 = yuyv + static_cast<size_t>(y1) * static_cast<size_t>(src_stride);
        if (y + 1 < h) {
            uint8_t* yrow1 = y_out + static_cast<size_t>(y + 1) * static_cast<size_t>(y_stride);
            for (int x = 0; x < w; ++x) {
                yrow1[x] = srow1[static_cast<size_t>(x) * 2u];
            }
        }

        const int cy = y >> 1;
        uint8_t* urow = u_out + static_cast<size_t>(cy) * static_cast<size_t>(u_stride);
        uint8_t* vrow = v_out + static_cast<size_t>(cy) * static_cast<size_t>(v_stride);
        for (int cx = 0; cx < cw; ++cx) {
            const size_t off = static_cast<size_t>(cx) * 4u;
            urow[cx] = static_cast<uint8_t>((static_cast<int>(srow0[off + 1]) + srow1[off + 1] + 1) >> 1);
            vrow[cx] = static_cast<uint8_t>((static_cast<int>(srow0[off + 3]) + srow1[off + 3] + 1) >> 1);
        }
    }
}

void nv12_to_i420(const uint8_t* nv12, int src_y_stride, int src_uv_stride,
                  int w, int h,
                  uint8_t* y_out, uint8_t* u_out, uint8_t* v_out) {
    if (nv12 == nullptr || h <= 0 || src_y_stride <= 0) {
        return;
    }
    const uint8_t* src_uv = nv12 + static_cast<size_t>(src_y_stride) * static_cast<size_t>(h);
    nv12_planes_to_i420(
        nv12, src_y_stride, src_uv, src_uv_stride, w, h,
        y_out, w, u_out, (w + 1) / 2, v_out, (w + 1) / 2);
}

void nv12_planes_to_i420(const uint8_t* src_y, int src_y_stride,
                         const uint8_t* src_uv, int src_uv_stride,
                         int w, int h,
                         uint8_t* y_out, int dst_y_stride,
                         uint8_t* u_out, int dst_u_stride,
                         uint8_t* v_out, int dst_v_stride) {
    if (src_y == nullptr || src_uv == nullptr || y_out == nullptr ||
        u_out == nullptr || v_out == nullptr || w <= 0 || h <= 0) {
        return;
    }
    const int cw = (w + 1) / 2;
    const int ch = (h + 1) / 2;
    if (src_y_stride < w || src_uv_stride < cw * 2 ||
        dst_y_stride < w || dst_u_stride < cw || dst_v_stride < cw) {
        return;
    }

    for (int y = 0; y < h; ++y) {
        std::memcpy(
            y_out + static_cast<size_t>(y) * static_cast<size_t>(dst_y_stride),
            src_y + static_cast<size_t>(y) * static_cast<size_t>(src_y_stride),
            static_cast<size_t>(w));
    }

    for (int cy = 0; cy < ch; ++cy) {
        const uint8_t* uv_row = src_uv + static_cast<size_t>(cy) * static_cast<size_t>(src_uv_stride);
        uint8_t* u_row = u_out + static_cast<size_t>(cy) * static_cast<size_t>(dst_u_stride);
        uint8_t* v_row = v_out + static_cast<size_t>(cy) * static_cast<size_t>(dst_v_stride);
        for (int cx = 0; cx < cw; ++cx) {
            u_row[cx] = uv_row[static_cast<size_t>(cx) * 2u];
            v_row[cx] = uv_row[static_cast<size_t>(cx) * 2u + 1u];
        }
    }
}

void scale_letterbox_i420(const uint8_t* src_y, int src_ys,
                          const uint8_t* src_u, int src_us,
                          const uint8_t* src_v, int src_vs,
                          int src_w, int src_h,
                          uint8_t* dst_y, int dst_ys,
                          uint8_t* dst_u, int dst_us,
                          uint8_t* dst_v, int dst_vs,
                          int dst_w, int dst_h) {
    if (src_y == nullptr || src_u == nullptr || src_v == nullptr ||
        dst_y == nullptr || dst_u == nullptr || dst_v == nullptr ||
        src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return;
    }
    const int src_cw = (src_w + 1) / 2;
    const int dst_cw = (dst_w + 1) / 2;
    const int dst_ch = (dst_h + 1) / 2;
    if (src_ys < src_w || src_us < src_cw || src_vs < src_cw ||
        dst_ys < dst_w || dst_us < dst_cw || dst_vs < dst_cw) {
        return;
    }

    if (src_w == dst_w && src_h == dst_h) {
        scale_plane_bilinear(src_y, src_ys, src_w, src_h, dst_y, dst_ys, dst_w, dst_h);
        scale_plane_bilinear(src_u, src_us, src_cw, (src_h + 1) / 2, dst_u, dst_us, dst_cw, dst_ch);
        scale_plane_bilinear(src_v, src_vs, src_cw, (src_h + 1) / 2, dst_v, dst_vs, dst_cw, dst_ch);
        return;
    }

    // TV-range black (Y=16, U=128, V=128) guarantees pure RGB (0,0,0) borders after BT.601 decode.
    fill_plane_rect(dst_y, dst_ys, dst_w, dst_h, 16);
    fill_plane_rect(dst_u, dst_us, dst_cw, dst_ch, 128);
    fill_plane_rect(dst_v, dst_vs, dst_cw, dst_ch, 128);

    int fit_w = 0;
    int fit_h = 0;
    int pad_x = 0;
    int pad_y = 0;
    compute_letterbox_fit(src_w, src_h, dst_w, dst_h, true, fit_w, fit_h, pad_x, pad_y);

    uint8_t* fit_y_ptr = dst_y + static_cast<size_t>(pad_y) * static_cast<size_t>(dst_ys) + pad_x;
    scale_plane_bilinear(src_y, src_ys, src_w, src_h, fit_y_ptr, dst_ys, fit_w, fit_h);

    const int src_ch = (src_h + 1) / 2;
    const int fit_cw = (fit_w + 1) / 2;
    const int fit_ch = (fit_h + 1) / 2;
    const int c_pad_x = pad_x / 2;
    const int c_pad_y = pad_y / 2;

    uint8_t* fit_u_ptr = dst_u + static_cast<size_t>(c_pad_y) * static_cast<size_t>(dst_us) + c_pad_x;
    uint8_t* fit_v_ptr = dst_v + static_cast<size_t>(c_pad_y) * static_cast<size_t>(dst_vs) + c_pad_x;
    scale_plane_bilinear(src_u, src_us, src_cw, src_ch, fit_u_ptr, dst_us, fit_cw, fit_ch);
    scale_plane_bilinear(src_v, src_vs, src_cw, src_ch, fit_v_ptr, dst_vs, fit_cw, fit_ch);
}

void scale_letterbox_i420_to_rgba(const uint8_t* src_y, int src_ys,
                                  const uint8_t* src_u, int src_us,
                                  const uint8_t* src_v, int src_vs,
                                  int src_w, int src_h,
                                  uint8_t* dst_rgba, int dst_w, int dst_h) {
    if (src_y == nullptr || src_u == nullptr || src_v == nullptr || dst_rgba == nullptr ||
        src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return;
    }
    const int src_cw = (src_w + 1) / 2;
    const int src_ch = (src_h + 1) / 2;
    if (src_ys < src_w || src_us < src_cw || src_vs < src_cw) {
        return;
    }

    if (src_w == dst_w && src_h == dst_h) {
        i420_to_rgba(src_y, src_ys, src_u, src_us, src_v, src_vs, src_w, src_h, dst_rgba);
        return;
    }

    const size_t total_pixels = static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h);
    for (size_t i = 0; i < total_pixels; ++i) {
        uint8_t* px = dst_rgba + i * 4u;
        px[0] = 0;
        px[1] = 0;
        px[2] = 0;
        px[3] = 255;
    }

    int fit_w = 0;
    int fit_h = 0;
    int pad_x = 0;
    int pad_y = 0;
    compute_letterbox_fit(src_w, src_h, dst_w, dst_h, false, fit_w, fit_h, pad_x, pad_y);

    const std::vector<SampleCoord> y_x = build_sample_coords(src_w, fit_w);
    const std::vector<SampleCoord> y_y = build_sample_coords(src_h, fit_h);
    const std::vector<SampleCoord> c_x = build_sample_coords(src_cw, fit_w);
    const std::vector<SampleCoord> c_y = build_sample_coords(src_ch, fit_h);

    for (int dy = 0; dy < fit_h; ++dy) {
        const SampleCoord& yy = y_y[static_cast<size_t>(dy)];
        const SampleCoord& cy = c_y[static_cast<size_t>(dy)];
        const uint8_t* y_row0 = src_y + static_cast<size_t>(yy.i0) * static_cast<size_t>(src_ys);
        const uint8_t* y_row1 = src_y + static_cast<size_t>(yy.i1) * static_cast<size_t>(src_ys);
        const uint8_t* u_row0 = src_u + static_cast<size_t>(cy.i0) * static_cast<size_t>(src_us);
        const uint8_t* u_row1 = src_u + static_cast<size_t>(cy.i1) * static_cast<size_t>(src_us);
        const uint8_t* v_row0 = src_v + static_cast<size_t>(cy.i0) * static_cast<size_t>(src_vs);
        const uint8_t* v_row1 = src_v + static_cast<size_t>(cy.i1) * static_cast<size_t>(src_vs);

        uint8_t* dst_row = dst_rgba +
            (static_cast<size_t>(pad_y + dy) * static_cast<size_t>(dst_w) +
             static_cast<size_t>(pad_x)) * 4u;

        for (int dx = 0; dx < fit_w; ++dx) {
            const SampleCoord& yx = y_x[static_cast<size_t>(dx)];
            const SampleCoord& cx = c_x[static_cast<size_t>(dx)];
            const int32_t y_val = bilinear_sample(y_row0, y_row1, yx, yy.w1);
            const int32_t u_val = bilinear_sample(u_row0, u_row1, cx, cy.w1);
            const int32_t v_val = bilinear_sample(v_row0, v_row1, cx, cy.w1);
            bt601_yuv_to_rgba_pixel(y_val, u_val, v_val, dst_row + static_cast<size_t>(dx) * 4u);
        }
    }
}

}  // namespace czmh
