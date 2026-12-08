#pragma once

#include <cstdint>

namespace czmh {

void i420_to_rgba(const uint8_t* y, int y_stride,
                  const uint8_t* u, int u_stride,
                  const uint8_t* v, int v_stride,
                  int w, int h,
                  uint8_t* rgba_out);

void rgba_to_i420(const uint8_t* rgba, int w, int h,
                  uint8_t* y_out, uint8_t* u_out, uint8_t* v_out);

void rgba_to_i420_strided(const uint8_t* rgba, int src_stride, int w, int h,
                          uint8_t* y_out, int y_stride,
                          uint8_t* u_out, int u_stride,
                          uint8_t* v_out, int v_stride);

void yuyv_to_i420(const uint8_t* yuyv, int w, int h,
                  uint8_t* y_out, uint8_t* u_out, uint8_t* v_out);

void yuyv_to_i420_strided(const uint8_t* yuyv, int src_stride, int w, int h,
                          uint8_t* y_out, int y_stride,
                          uint8_t* u_out, int u_stride,
                          uint8_t* v_out, int v_stride);

void nv12_to_i420(const uint8_t* nv12, int src_y_stride, int src_uv_stride,
                  int w, int h,
                  uint8_t* y_out, uint8_t* u_out, uint8_t* v_out);

void nv12_planes_to_i420(const uint8_t* src_y, int src_y_stride,
                         const uint8_t* src_uv, int src_uv_stride,
                         int w, int h,
                         uint8_t* y_out, int dst_y_stride,
                         uint8_t* u_out, int dst_u_stride,
                         uint8_t* v_out, int dst_v_stride);

void rgb24_to_i420(const uint8_t* rgb, int w, int h,
                   uint8_t* y_out, uint8_t* u_out, uint8_t* v_out);

void rgb24_to_i420_strided(const uint8_t* rgb, int src_stride, int w, int h,
                           uint8_t* y_out, int y_stride,
                           uint8_t* u_out, int u_stride,
                           uint8_t* v_out, int v_stride);

void bgr24_to_i420(const uint8_t* bgr, int w, int h,
                   uint8_t* y_out, uint8_t* u_out, uint8_t* v_out);

void bgr24_to_i420_strided(const uint8_t* bgr, int src_stride, int w, int h,
                           uint8_t* y_out, int y_stride,
                           uint8_t* u_out, int u_stride,
                           uint8_t* v_out, int v_stride);

void bgra_to_i420(const uint8_t* bgra, int w, int h,
                  uint8_t* y_out, uint8_t* u_out, uint8_t* v_out);

void bgra_to_i420_strided(const uint8_t* bgra, int src_stride, int w, int h,
                          uint8_t* y_out, int y_stride,
                          uint8_t* u_out, int u_stride,
                          uint8_t* v_out, int v_stride);

void scale_letterbox_i420(const uint8_t* src_y, int src_ys,
                          const uint8_t* src_u, int src_us,
                          const uint8_t* src_v, int src_vs,
                          int src_w, int src_h,
                          uint8_t* dst_y, int dst_ys,
                          uint8_t* dst_u, int dst_us,
                          uint8_t* dst_v, int dst_vs,
                          int dst_w, int dst_h);

void scale_letterbox_i420_to_rgba(const uint8_t* src_y, int src_ys,
                                  const uint8_t* src_u, int src_us,
                                  const uint8_t* src_v, int src_vs,
                                  int src_w, int src_h,
                                  uint8_t* dst_rgba, int dst_w, int dst_h);

}  // namespace czmh
