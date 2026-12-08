#import <AVFoundation/AVFoundation.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "backend.hpp"
#include "pixel_ops.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#if __has_feature(objc_arc)
#define CZMH_ARC 1
#define CZMH_BRIDGE_CAST(type, expr) ((__bridge type)(expr))
#else
#define CZMH_ARC 0
#define CZMH_BRIDGE_CAST(type, expr) ((type)(expr))
#endif

namespace czmh {
namespace {

inline constexpr uint8_t kAnnexBStartCode[4] = {0x00, 0x00, 0x00, 0x01};

#if CZMH_ARC
template <typename T>
inline T objc_retain_compat(T obj) noexcept {
    return obj;
}
template <typename T>
inline void objc_release_compat(T& obj) noexcept {
    obj = nil;
}
#else
template <typename T>
inline T objc_retain_compat(T obj) noexcept {
    return [obj retain];
}
template <typename T>
inline void objc_release_compat(T& obj) noexcept {
    if (obj != nil) {
        [obj release];
        obj = nil;
    }
}
#endif

template <typename T>
class CFScopedRef {
public:
    CFScopedRef() noexcept = default;
    explicit CFScopedRef(T ref) noexcept : ref_(ref) {}
    CFScopedRef(const CFScopedRef& other) noexcept : ref_(other.ref_) {
        if (ref_ != nullptr) {
            CFRetain(ref_);
        }
    }
    CFScopedRef(CFScopedRef&& other) noexcept : ref_(other.ref_) { other.ref_ = nullptr; }
    ~CFScopedRef() { reset(); }

    CFScopedRef& operator=(const CFScopedRef& other) noexcept {
        if (this != &other) {
            CFScopedRef tmp(other);
            swap(tmp);
        }
        return *this;
    }

    CFScopedRef& operator=(CFScopedRef&& other) noexcept {
        if (this != &other) {
            reset();
            ref_ = other.ref_;
            other.ref_ = nullptr;
        }
        return *this;
    }

    void reset(T new_ref = nullptr) noexcept {
        if (ref_ != nullptr) {
            CFRelease(ref_);
        }
        ref_ = new_ref;
    }

    T* put() noexcept {
        reset();
        return &ref_;
    }

    T get() const noexcept { return ref_; }
    explicit operator bool() const noexcept { return ref_ != nullptr; }
    void swap(CFScopedRef& other) noexcept { std::swap(ref_, other.ref_); }

private:
    T ref_ = nullptr;
};

std::string nsstring_to_std(NSString* str) {
    if (str == nil) {
        return {};
    }
    const char* utf8 = [str UTF8String];
    return utf8 != nullptr ? std::string(utf8) : std::string();
}

std::string to_lower_ascii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::string format_osstatus(const char* prefix, OSStatus status) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s (OSStatus=%d)", prefix, static_cast<int>(status));
    return std::string(buf);
}

NSArray<AVCaptureDevice*>* discover_video_devices() {
    NSMutableArray<AVCaptureDeviceType>* deviceTypes = [NSMutableArray array];
    [deviceTypes addObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if (@available(macOS 14.0, *)) {
        [deviceTypes addObject:AVCaptureDeviceTypeExternal];
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        [deviceTypes addObject:AVCaptureDeviceTypeExternalUnknown];
#pragma clang diagnostic pop
    }
#else
    [deviceTypes addObject:AVCaptureDeviceTypeExternalUnknown];
#endif

    AVCaptureDeviceDiscoverySession* session = [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:deviceTypes
                              mediaType:AVMediaTypeVideo
                               position:AVCaptureDevicePositionUnspecified];
    return session != nil ? session.devices : @[];
}

void uyvy_to_i420_strided(const uint8_t* uyvy, int src_stride, int w, int h,
                          uint8_t* y_out, int y_stride,
                          uint8_t* u_out, int u_stride,
                          uint8_t* v_out, int v_stride) {
    if (uyvy == nullptr || y_out == nullptr || u_out == nullptr || v_out == nullptr ||
        w <= 0 || h <= 0) {
        return;
    }
    const int cw = (w + 1) / 2;
    const int min_src_stride = (w & 1) != 0 ? (cw * 4) : (w * 2);
    if (src_stride < min_src_stride || y_stride < w || u_stride < cw || v_stride < cw) {
        return;
    }

    for (int y = 0; y < h; y += 2) {
        const uint8_t* srow0 = uyvy + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
        uint8_t* yrow0 = y_out + static_cast<size_t>(y) * static_cast<size_t>(y_stride);
        for (int x = 0; x < w; ++x) {
            yrow0[x] = srow0[static_cast<size_t>(x) * 2u + 1u];
        }

        const int y1 = std::min(y + 1, h - 1);
        const uint8_t* srow1 = uyvy + static_cast<size_t>(y1) * static_cast<size_t>(src_stride);
        if (y + 1 < h) {
            uint8_t* yrow1 = y_out + static_cast<size_t>(y + 1) * static_cast<size_t>(y_stride);
            for (int x = 0; x < w; ++x) {
                yrow1[x] = srow1[static_cast<size_t>(x) * 2u + 1u];
            }
        }

        const int cy = y >> 1;
        uint8_t* urow = u_out + static_cast<size_t>(cy) * static_cast<size_t>(u_stride);
        uint8_t* vrow = v_out + static_cast<size_t>(cy) * static_cast<size_t>(v_stride);
        for (int cx = 0; cx < cw; ++cx) {
            const size_t off = static_cast<size_t>(cx) * 4u;
            urow[cx] = static_cast<uint8_t>((static_cast<int>(srow0[off + 0]) + srow1[off + 0] + 1) >> 1);
            vrow[cx] = static_cast<uint8_t>((static_cast<int>(srow0[off + 2]) + srow1[off + 2] + 1) >> 1);
        }
    }
}

bool cv_pixel_buffer_to_i420(CVPixelBufferRef pixel_buffer, I420Buffer& out_i420) {
    if (pixel_buffer == nullptr) {
        return false;
    }
    const OSType fmt = CVPixelBufferGetPixelFormatType(pixel_buffer);
    const int w = static_cast<int>(CVPixelBufferGetWidth(pixel_buffer));
    const int h = static_cast<int>(CVPixelBufferGetHeight(pixel_buffer));
    if (w <= 0 || h <= 0) {
        return false;
    }

    if (CVPixelBufferLockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return false;
    }

    struct UnlockGuard {
        CVPixelBufferRef pb;
        ~UnlockGuard() { CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly); }
    } unlock{pixel_buffer};

    if (!out_i420.allocate(w, h)) {
        return false;
    }

    if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
        if (CVPixelBufferGetPlaneCount(pixel_buffer) < 2) {
            return false;
        }
        const auto* src_y = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
        const auto* src_uv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
        const int src_ys = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0));
        const int src_uvs = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1));
        if (src_y == nullptr || src_uv == nullptr) {
            return false;
        }
        nv12_planes_to_i420(
            src_y, src_ys, src_uv, src_uvs, w, h,
            out_i420.y(), out_i420.y_stride(),
            out_i420.u(), out_i420.u_stride(),
            out_i420.v(), out_i420.v_stride());
        return true;
    }

    if (fmt == kCVPixelFormatType_420YpCbCr8Planar ||
        fmt == kCVPixelFormatType_420YpCbCr8PlanarFullRange) {
        if (CVPixelBufferGetPlaneCount(pixel_buffer) < 3) {
            return false;
        }
        const auto* sy = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 0));
        const auto* su = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 1));
        const auto* sv = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, 2));
        const int sys = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 0));
        const int sus = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 1));
        const int svs = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, 2));
        const int cw = out_i420.chroma_width();
        const int ch = out_i420.chroma_height();
        if (sy == nullptr || su == nullptr || sv == nullptr ||
            sys < w || sus < cw || svs < cw) {
            return false;
        }
        for (int r = 0; r < h; ++r) {
            std::memcpy(
                out_i420.y() + static_cast<size_t>(r) * static_cast<size_t>(out_i420.y_stride()),
                sy + static_cast<size_t>(r) * static_cast<size_t>(sys),
                static_cast<size_t>(w));
        }
        for (int r = 0; r < ch; ++r) {
            std::memcpy(
                out_i420.u() + static_cast<size_t>(r) * static_cast<size_t>(out_i420.u_stride()),
                su + static_cast<size_t>(r) * static_cast<size_t>(sus),
                static_cast<size_t>(cw));
            std::memcpy(
                out_i420.v() + static_cast<size_t>(r) * static_cast<size_t>(out_i420.v_stride()),
                sv + static_cast<size_t>(r) * static_cast<size_t>(svs),
                static_cast<size_t>(cw));
        }
        return true;
    }

    const auto* base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pixel_buffer));
    const int stride = static_cast<int>(CVPixelBufferGetBytesPerRow(pixel_buffer));
    if (base == nullptr || stride <= 0) {
        return false;
    }

    if (fmt == kCVPixelFormatType_422YpCbCr8) {
        uyvy_to_i420_strided(
            base, stride, w, h,
            out_i420.y(), out_i420.y_stride(),
            out_i420.u(), out_i420.u_stride(),
            out_i420.v(), out_i420.v_stride());
        return true;
    }

    if (fmt == kCVPixelFormatType_422YpCbCr8_yuvs) {
        yuyv_to_i420_strided(
            base, stride, w, h,
            out_i420.y(), out_i420.y_stride(),
            out_i420.u(), out_i420.u_stride(),
            out_i420.v(), out_i420.v_stride());
        return true;
    }

    if (fmt == kCVPixelFormatType_32BGRA) {
        bgra_to_i420_strided(
            base, stride, w, h,
            out_i420.y(), out_i420.y_stride(),
            out_i420.u(), out_i420.u_stride(),
            out_i420.v(), out_i420.v_stride());
        return true;
    }

    return false;
}

bool i420_to_nv12_pixel_buffer(const I420Buffer& src, CVPixelBufferRef dst) {
    if (!src.valid() || dst == nullptr) {
        return false;
    }
    const int w = src.width;
    const int h = src.height;
    if (static_cast<int>(CVPixelBufferGetWidth(dst)) != w ||
        static_cast<int>(CVPixelBufferGetHeight(dst)) != h ||
        CVPixelBufferGetPlaneCount(dst) < 2) {
        return false;
    }

    if (CVPixelBufferLockBaseAddress(dst, 0) != kCVReturnSuccess) {
        return false;
    }
    struct UnlockGuard {
        CVPixelBufferRef pb;
        ~UnlockGuard() { CVPixelBufferUnlockBaseAddress(pb, 0); }
    } unlock{dst};

    auto* dst_y = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(dst, 0));
    auto* dst_uv = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(dst, 1));
    const int dst_ys = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(dst, 0));
    const int dst_uvs = static_cast<int>(CVPixelBufferGetBytesPerRowOfPlane(dst, 1));
    const int cw = src.chroma_width();
    const int ch = src.chroma_height();
    if (dst_y == nullptr || dst_uv == nullptr || dst_ys < w || dst_uvs < cw * 2) {
        return false;
    }

    for (int r = 0; r < h; ++r) {
        std::memcpy(
            dst_y + static_cast<size_t>(r) * static_cast<size_t>(dst_ys),
            src.y() + static_cast<size_t>(r) * static_cast<size_t>(src.y_stride()),
            static_cast<size_t>(w));
    }
    for (int cy = 0; cy < ch; ++cy) {
        const uint8_t* u_row = src.u() + static_cast<size_t>(cy) * static_cast<size_t>(src.u_stride());
        const uint8_t* v_row = src.v() + static_cast<size_t>(cy) * static_cast<size_t>(src.v_stride());
        uint8_t* uv_row = dst_uv + static_cast<size_t>(cy) * static_cast<size_t>(dst_uvs);
        for (int cx = 0; cx < cw; ++cx) {
            uv_row[static_cast<size_t>(cx) * 2u] = u_row[cx];
            uv_row[static_cast<size_t>(cx) * 2u + 1u] = v_row[cx];
        }
    }
    return true;
}

struct AvfCaptureState {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<I420Buffer> queue;
    int target_w = 320;
    int target_h = 240;
    bool stopped = false;
    std::string fatal_error;
};

}  // namespace
}  // namespace czmh

@interface CzmhAvfCaptureDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
- (instancetype)initWithState:(std::shared_ptr<czmh::AvfCaptureState>)state;
- (void)invalidate;
@end

@implementation CzmhAvfCaptureDelegate {
    std::mutex _stateMutex;
    std::shared_ptr<czmh::AvfCaptureState> _state;
}

- (instancetype)initWithState:(std::shared_ptr<czmh::AvfCaptureState>)state {
    self = [super init];
    if (self != nil) {
        _state = std::move(state);
    }
    return self;
}

- (void)invalidate {
    std::lock_guard<std::mutex> lock(_stateMutex);
    _state.reset();
}

- (void)captureOutput:(AVCaptureOutput*)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection*)connection {
    (void)output;
    (void)connection;
    @autoreleasepool {
        std::shared_ptr<czmh::AvfCaptureState> state;
        {
            std::lock_guard<std::mutex> lock(_stateMutex);
            state = _state;
        }
        if (!state || sampleBuffer == nullptr) {
            return;
        }

        int target_w = 0;
        int target_h = 0;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->stopped) {
                return;
            }
            target_w = state->target_w;
            target_h = state->target_h;
        }

        CVImageBufferRef image_buf = CMSampleBufferGetImageBuffer(sampleBuffer);
        if (image_buf == nullptr) {
            return;
        }

        czmh::I420Buffer raw_i420;
        if (!czmh::cv_pixel_buffer_to_i420(image_buf, raw_i420) || !raw_i420.valid()) {
            return;
        }

        czmh::I420Buffer scaled;
        if (raw_i420.width == target_w && raw_i420.height == target_h) {
            scaled = std::move(raw_i420);
        } else if (scaled.allocate(target_w, target_h)) {
            czmh::scale_letterbox_i420(
                raw_i420.y(), raw_i420.y_stride(),
                raw_i420.u(), raw_i420.u_stride(),
                raw_i420.v(), raw_i420.v_stride(),
                raw_i420.width, raw_i420.height,
                scaled.y(), scaled.y_stride(),
                scaled.u(), scaled.u_stride(),
                scaled.v(), scaled.v_stride(),
                target_w, target_h);
        }

        if (!scaled.valid()) {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->stopped) {
                return;
            }
            while (state->queue.size() >= 2) {
                state->queue.pop_front();
            }
            state->queue.push_back(std::move(scaled));
            state->cv.notify_one();
        }
    }
}

@end

namespace czmh {
namespace {

bool ensure_macos_camera_permission(std::string& err) {
    const AVAuthorizationStatus status =
        [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    if (status == AVAuthorizationStatusAuthorized) {
        return true;
    }
    if (status == AVAuthorizationStatusDenied || status == AVAuthorizationStatusRestricted) {
        err = "macOS camera permission denied or restricted";
        return false;
    }

    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block BOOL granted = NO;
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                             completionHandler:^(BOOL allow) {
                               granted = allow;
                               dispatch_semaphore_signal(sem);
                             }];
    const dispatch_time_t timeout = dispatch_time(DISPATCH_TIME_NOW, 15LL * NSEC_PER_SEC);
    const long wait_rc = dispatch_semaphore_wait(sem, timeout);
#if !CZMH_ARC
    dispatch_release(sem);
#endif
    if (wait_rc != 0 || !granted) {
        err = "macOS camera permission request timed out or was denied";
        return false;
    }
    return true;
}

class AvfCameraCapture final : public ICameraCapture {
public:
    ~AvfCameraCapture() override { close(); }

    bool open(const CaptureConfig& cfg, std::string& err) override {
        close();
        if (cfg.width <= 0 || cfg.height <= 0) {
            err = "invalid capture dimensions";
            return false;
        }

        @autoreleasepool {
            if (!ensure_macos_camera_permission(err)) {
                return false;
            }

            NSArray<AVCaptureDevice*>* devices = discover_video_devices();
            if (devices == nil || devices.count == 0) {
                err = "no AVFoundation camera devices found";
                return false;
            }

            AVCaptureDevice* selected = nil;
            if (cfg.device.empty()) {
                selected = devices[0];
            } else {
                const std::string needle_lower = to_lower_ascii(cfg.device);
                for (AVCaptureDevice* dev in devices) {
                    const std::string uid = nsstring_to_std(dev.uniqueID);
                    const std::string name = nsstring_to_std(dev.localizedName);
                    if (uid == cfg.device || name == cfg.device) {
                        selected = dev;
                        break;
                    }
                }
                if (selected == nil) {
                    for (AVCaptureDevice* dev in devices) {
                        const std::string uid = to_lower_ascii(nsstring_to_std(dev.uniqueID));
                        const std::string name = to_lower_ascii(nsstring_to_std(dev.localizedName));
                        if (uid == needle_lower || name == needle_lower) {
                            selected = dev;
                            break;
                        }
                    }
                }
            }

            if (selected == nil) {
                err = "requested AVFoundation camera not found: " + cfg.device;
                return false;
            }

            NSError* ns_err = nil;
            AVCaptureDeviceInput* input =
                [AVCaptureDeviceInput deviceInputWithDevice:selected error:&ns_err];
            if (input == nil) {
                err = "failed to open AVFoundation camera input";
                if (ns_err != nil && ns_err.localizedDescription != nil) {
                    err += ": " + nsstring_to_std(ns_err.localizedDescription);
                }
                return false;
            }

            AVCaptureSession* session = [[AVCaptureSession alloc] init];
            [session beginConfiguration];

            if (cfg.width <= 640 && cfg.height <= 480 &&
                [session canSetSessionPreset:AVCaptureSessionPreset640x480]) {
                session.sessionPreset = AVCaptureSessionPreset640x480;
            } else if (cfg.width <= 1280 && cfg.height <= 720 &&
                       [session canSetSessionPreset:AVCaptureSessionPreset1280x720]) {
                session.sessionPreset = AVCaptureSessionPreset1280x720;
            } else if ([session canSetSessionPreset:AVCaptureSessionPresetHigh]) {
                session.sessionPreset = AVCaptureSessionPresetHigh;
            }

            if (![session canAddInput:input]) {
                [session commitConfiguration];
                objc_release_compat(session);
                err = "AVCaptureSession cannot add selected camera input";
                return false;
            }
            [session addInput:input];

            AVCaptureVideoDataOutput* output = [[AVCaptureVideoDataOutput alloc] init];
            output.alwaysDiscardsLateVideoFrames = YES;

            const OSType candidate_formats[] = {
                kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                kCVPixelFormatType_422YpCbCr8,
                kCVPixelFormatType_422YpCbCr8_yuvs,
                kCVPixelFormatType_32BGRA,
            };

            NSArray<NSNumber*>* avail_formats = output.availableVideoCVPixelFormatTypes;
            OSType chosen_format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            bool found_fmt = false;
            for (OSType cand : candidate_formats) {
                for (NSNumber* num in avail_formats) {
                    if (static_cast<OSType>([num unsignedIntValue]) == cand) {
                        chosen_format = cand;
                        found_fmt = true;
                        break;
                    }
                }
                if (found_fmt) {
                    break;
                }
            }
            if (!found_fmt && avail_formats.count > 0) {
                chosen_format = static_cast<OSType>([avail_formats[0] unsignedIntValue]);
            }

            NSString* fmt_key = CZMH_BRIDGE_CAST(NSString*, kCVPixelBufferPixelFormatTypeKey);
            output.videoSettings = @{
                fmt_key : @(static_cast<unsigned int>(chosen_format))
            };

            if (![session canAddOutput:output]) {
                [session commitConfiguration];
                objc_release_compat(output);
                objc_release_compat(session);
                err = "AVCaptureSession cannot add video data output";
                return false;
            }
            [session addOutput:output];
            [session commitConfiguration];

            if (cfg.fps > 0 && [selected lockForConfiguration:nil]) {
                AVCaptureDeviceFormat* active_fmt = selected.activeFormat;
                if (active_fmt != nil && active_fmt.videoSupportedFrameRateRanges.count > 0) {
                    double target_fps = static_cast<double>(cfg.fps);
                    double clamped_fps = target_fps;
                    bool in_range = false;
                    double best_dist = 1e9;
                    for (AVFrameRateRange* range in active_fmt.videoSupportedFrameRateRanges) {
                        if (target_fps >= range.minFrameRate && target_fps <= range.maxFrameRate) {
                            clamped_fps = target_fps;
                            in_range = true;
                            break;
                        }
                        const double cand = std::clamp(target_fps, range.minFrameRate, range.maxFrameRate);
                        const double dist = std::abs(cand - target_fps);
                        if (dist < best_dist) {
                            best_dist = dist;
                            clamped_fps = cand;
                            in_range = true;
                        }
                    }
                    if (in_range && clamped_fps > 0.0) {
                        const int32_t timescale = std::max<int32_t>(1, static_cast<int32_t>(clamped_fps + 0.5));
                        const CMTime frame_dur = CMTimeMake(1, timescale);
                        selected.activeVideoMinFrameDuration = frame_dur;
                        selected.activeVideoMaxFrameDuration = frame_dur;
                    }
                }
                [selected unlockForConfiguration];
            }

            auto state = std::make_shared<AvfCaptureState>();
            state->target_w = cfg.width;
            state->target_h = cfg.height;

            CzmhAvfCaptureDelegate* delegate =
                [[CzmhAvfCaptureDelegate alloc] initWithState:state];
            dispatch_queue_t queue = dispatch_queue_create(
                "com.ctdoteam1110.ctdozlite.avf_capture", DISPATCH_QUEUE_SERIAL);
            [output setSampleBufferDelegate:delegate queue:queue];

            state_ = std::move(state);
            session_ = session;
            output_ = output;
            delegate_ = delegate;
            queue_ = queue;

            [session_ startRunning];
            if (!session_.running) {
                close();
                err = "AVCaptureSession failed to start running";
                return false;
            }
            return true;
        }
    }

    bool read_frame_i420(I420Buffer& out_scaled_i420, int timeout_ms, std::string& err) override {
        err.clear();
        if (!state_ || session_ == nil) {
            err = "AVFoundation camera is not open";
            return false;
        }

        std::unique_lock<std::mutex> lock(state_->mutex);
        const auto wait_dur = std::chrono::milliseconds(std::max(1, timeout_ms));
        state_->cv.wait_for(lock, wait_dur, [this]() {
            return state_->stopped || !state_->fatal_error.empty() || !state_->queue.empty();
        });

        if (!state_->fatal_error.empty()) {
            err = state_->fatal_error;
            return false;
        }
        if (state_->stopped) {
            err = "AVFoundation camera stopped";
            return false;
        }
        if (state_->queue.empty()) {
            return false;
        }

        out_scaled_i420 = std::move(state_->queue.front());
        state_->queue.pop_front();
        return out_scaled_i420.valid();
    }

    std::string backend_name() const override { return "avfoundation"; }

    void close() override {
        @autoreleasepool {
            if (state_) {
                std::lock_guard<std::mutex> lock(state_->mutex);
                state_->stopped = true;
                state_->queue.clear();
                state_->cv.notify_all();
            }
            if (output_ != nil) {
                [output_ setSampleBufferDelegate:nil queue:nullptr];
            }
            if (session_ != nil) {
                if (session_.running) {
                    [session_ stopRunning];
                }
            }
            if (delegate_ != nil) {
                [delegate_ invalidate];
            }
            objc_release_compat(delegate_);
            objc_release_compat(output_);
            objc_release_compat(session_);
#if !CZMH_ARC
            if (queue_ != nullptr) {
                dispatch_release(queue_);
            }
#endif
            queue_ = nullptr;
            state_.reset();
        }
    }

private:
    std::shared_ptr<AvfCaptureState> state_;
    AVCaptureSession* session_ = nil;
    AVCaptureVideoDataOutput* output_ = nil;
    CzmhAvfCaptureDelegate* delegate_ = nil;
    dispatch_queue_t queue_ = nullptr;
};

struct VtEncodedOutput {
    uint64_t seq = 0;
    OSStatus status = noErr;
    std::vector<uint8_t> annexb_data;
    bool is_idr = false;
};

struct VtEncodeState {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<VtEncodedOutput> results;
    bool closed = false;
};

bool copy_cm_block_bytes(CMBlockBufferRef block, std::vector<uint8_t>& out_buf) {
    out_buf.clear();
    if (block == nullptr) {
        return false;
    }
    const size_t total_len = CMBlockBufferGetDataLength(block);
    if (total_len == 0) {
        return true;
    }
    out_buf.resize(total_len);
    return CMBlockBufferCopyDataBytes(block, 0, total_len, out_buf.data()) == noErr;
}

void vt_compression_output_callback(void* outputCallbackRefCon,
                                    void* sourceFrameRefCon,
                                    OSStatus status,
                                    VTEncodeInfoFlags infoFlags,
                                    CMSampleBufferRef sampleBuffer) {
    @autoreleasepool {
        if (outputCallbackRefCon == nullptr) {
            return;
        }
        auto* state = static_cast<VtEncodeState*>(outputCallbackRefCon);
        VtEncodedOutput item;
        item.seq = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sourceFrameRefCon));
        item.status = status;

        if (status == noErr && (infoFlags & kVTEncodeInfo_FrameDropped) == 0 &&
            sampleBuffer != nullptr) {
            bool is_keyframe = false;
            CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
            if (attachments != nullptr && CFArrayGetCount(attachments) > 0) {
                auto dict = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
                if (dict != nullptr) {
                    const void* not_sync_val = nullptr;
                    if (!CFDictionaryGetValueIfPresent(dict, kCMSampleAttachmentKey_NotSync,
                                                       &not_sync_val) ||
                        not_sync_val == kCFBooleanFalse) {
                        is_keyframe = true;
                    }
                }
            } else {
                is_keyframe = true;
            }

            int nal_hdr_len = 4;
            CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sampleBuffer);
            if (fmt != nullptr) {
                size_t param_count = 0;
                int tmp_hdr_len = 4;
                if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                        fmt, 0, nullptr, nullptr, &param_count, &tmp_hdr_len) == noErr) {
                    if (tmp_hdr_len == 1 || tmp_hdr_len == 2 || tmp_hdr_len == 4) {
                        nal_hdr_len = tmp_hdr_len;
                    }
                    if (is_keyframe) {
                        for (size_t i = 0; i < param_count; ++i) {
                            const uint8_t* ps_ptr = nullptr;
                            size_t ps_len = 0;
                            if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                                    fmt, i, &ps_ptr, &ps_len, nullptr, nullptr) == noErr &&
                                ps_ptr != nullptr && ps_len > 0) {
                                item.annexb_data.insert(
                                    item.annexb_data.end(), kAnnexBStartCode, kAnnexBStartCode + 4);
                                item.annexb_data.insert(
                                    item.annexb_data.end(), ps_ptr, ps_ptr + ps_len);
                            }
                        }
                    }
                }
            }

            CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sampleBuffer);
            if (block != nullptr) {
                size_t total_len = 0;
                char* raw_ptr = nullptr;
                std::vector<uint8_t> copied_block;
                const uint8_t* bytes = nullptr;

                if (CMBlockBufferGetDataPointer(block, 0, nullptr, &total_len, &raw_ptr) == noErr &&
                    raw_ptr != nullptr && total_len == CMBlockBufferGetDataLength(block)) {
                    bytes = reinterpret_cast<const uint8_t*>(raw_ptr);
                } else if (copy_cm_block_bytes(block, copied_block)) {
                    bytes = copied_block.data();
                    total_len = copied_block.size();
                }

                if (bytes != nullptr && total_len > 0) {
                    const size_t hlen = static_cast<size_t>(nal_hdr_len);
                    size_t offset = 0;
                    while (offset + hlen <= total_len) {
                        uint32_t nal_len = 0;
                        for (size_t b = 0; b < hlen; ++b) {
                            nal_len = (nal_len << 8) | bytes[offset + b];
                        }
                        offset += hlen;
                        if (nal_len == 0 || nal_len > total_len - offset) {
                            break;
                        }
                        if ((bytes[offset] & 0x1Fu) == 5u) {
                            item.is_idr = true;
                        }
                        item.annexb_data.insert(
                            item.annexb_data.end(), kAnnexBStartCode, kAnnexBStartCode + 4);
                        item.annexb_data.insert(
                            item.annexb_data.end(), bytes + offset, bytes + offset + nal_len);
                        offset += nal_len;
                    }
                }
            }
        }

        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->closed) {
            state->results.push_back(std::move(item));
            state->cv.notify_one();
        }
    }
}

class VtH264Encoder final : public IH264Encoder {
public:
    explicit VtH264Encoder(bool prefer_hw) : prefer_hw_(prefer_hw) {}
    ~VtH264Encoder() override { shutdown(); }

    bool init(int width, int height, int fps, int bitrate, std::string& err) override {
        shutdown();
        if (width < 16 || height < 16 || (width % 2) != 0 || (height % 2) != 0 ||
            fps < 1 || bitrate < 1000) {
            err = "invalid encoder configuration (requires even dimensions >= 16, fps >= 1, bitrate >= 1000)";
            return false;
        }

        @autoreleasepool {
            width_ = width;
            height_ = height;
            fps_ = fps;
            bitrate_ = bitrate;
            state_ = std::make_shared<VtEncodeState>();

            CFScopedRef<CFMutableDictionaryRef> enc_spec;
            if (prefer_hw_) {
                enc_spec.reset(CFDictionaryCreateMutable(
                    kCFAllocatorDefault, 1,
                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
                if (enc_spec) {
                    CFDictionarySetValue(
                        enc_spec.get(),
                        kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
                        kCFBooleanTrue);
                }
            }

            CFScopedRef<CFMutableDictionaryRef> src_attrs(CFDictionaryCreateMutable(
                kCFAllocatorDefault, 3,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
            if (src_attrs) {
                const int32_t nv12_fmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
                CFScopedRef<CFNumberRef> fmt_num(
                    CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &nv12_fmt));
                CFScopedRef<CFNumberRef> w_num(
                    CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &width));
                CFScopedRef<CFNumberRef> h_num(
                    CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height));
                if (fmt_num) {
                    CFDictionarySetValue(src_attrs.get(), kCVPixelBufferPixelFormatTypeKey, fmt_num.get());
                }
                if (w_num) {
                    CFDictionarySetValue(src_attrs.get(), kCVPixelBufferWidthKey, w_num.get());
                }
                if (h_num) {
                    CFDictionarySetValue(src_attrs.get(), kCVPixelBufferHeightKey, h_num.get());
                }
            }

            OSStatus st = VTCompressionSessionCreate(
                kCFAllocatorDefault,
                width, height,
                kCMVideoCodecType_H264,
                enc_spec.get(),
                src_attrs.get(),
                kCFAllocatorDefault,
                vt_compression_output_callback,
                state_.get(),
                session_.put());

            if (st != noErr && enc_spec) {
                st = VTCompressionSessionCreate(
                    kCFAllocatorDefault,
                    width, height,
                    kCMVideoCodecType_H264,
                    nullptr,
                    src_attrs.get(),
                    kCFAllocatorDefault,
                    vt_compression_output_callback,
                    state_.get(),
                    session_.put());
            }

            if (st != noErr || !session_) {
                shutdown();
                err = format_osstatus("VTCompressionSessionCreate failed", st);
                return false;
            }

            VTSessionSetProperty(session_.get(), kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
            VTSessionSetProperty(session_.get(), kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);

            const int32_t zero_delay = 0;
            CFScopedRef<CFNumberRef> delay_num(
                CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zero_delay));
            if (delay_num) {
                VTSessionSetProperty(session_.get(), kVTCompressionPropertyKey_MaxFrameDelayCount,
                                     delay_num.get());
            }

            if (VTSessionSetProperty(session_.get(), kVTCompressionPropertyKey_ProfileLevel,
                                     kVTProfileLevel_H264_Baseline_AutoLevel) != noErr) {
                VTSessionSetProperty(session_.get(), kVTCompressionPropertyKey_ProfileLevel,
                                     kVTProfileLevel_H264_Baseline_3_0);
            }

            const int32_t br_val = bitrate;
            CFScopedRef<CFNumberRef> br_num(
                CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &br_val));
            if (br_num) {
                VTSessionSetProperty(session_.get(), kVTCompressionPropertyKey_AverageBitRate,
                                     br_num.get());
            }

            const int32_t key_int = fps;
            CFScopedRef<CFNumberRef> ki_num(
                CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &key_int));
            if (ki_num) {
                VTSessionSetProperty(session_.get(), kVTCompressionPropertyKey_MaxKeyFrameInterval,
                                     ki_num.get());
            }

            const int32_t fps_val = fps;
            CFScopedRef<CFNumberRef> fps_num(
                CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fps_val));
            if (fps_num) {
                VTSessionSetProperty(session_.get(), kVTCompressionPropertyKey_ExpectedFrameRate,
                                     fps_num.get());
            }

            st = VTCompressionSessionPrepareToEncodeFrames(session_.get());
            if (st != noErr) {
                shutdown();
                err = format_osstatus("VTCompressionSessionPrepareToEncodeFrames failed", st);
                return false;
            }

            is_hw_ = false;
            CFTypeRef using_hw_ref = nullptr;
            if (VTSessionCopyProperty(
                    session_.get(),
                    kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                    kCFAllocatorDefault,
                    &using_hw_ref) == noErr &&
                using_hw_ref != nullptr) {
                CFScopedRef<CFTypeRef> hw_guard(using_hw_ref);
                if (CFGetTypeID(using_hw_ref) == CFBooleanGetTypeID()) {
                    is_hw_ = CFBooleanGetValue(static_cast<CFBooleanRef>(using_hw_ref));
                }
            }

            frame_index_ = 0;
            next_seq_ = 0;
            initialized_ = true;

            std::fprintf(stderr,
                         "ctdozlite-media-helper: macOS VideoToolbox H.264 encoder hw=%s %dx%d@%dfps %dbps\n",
                         is_hw_ ? "true" : "false", width_, height_, fps_, bitrate_);
            return true;
        }
    }

    bool encode_i420(const I420Buffer& frame, bool force_idr, EncodedFrame& out,
                     std::string& err) override {
        out.annexb_data.clear();
        out.is_idr = false;
        if (!initialized_ || !session_ || !state_) {
            err = "VideoToolbox encoder is not initialized";
            return false;
        }
        if (!frame.valid() || frame.width != width_ || frame.height != height_) {
            err = "invalid or mismatched input I420 frame";
            return false;
        }

        @autoreleasepool {
            CFScopedRef<CVPixelBufferRef> pb;
            CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session_.get());
            if (pool != nullptr) {
                if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, pb.put()) !=
                    kCVReturnSuccess) {
                    pb.reset();
                }
            }
            if (!pb) {
                const OSStatus pb_st = CVPixelBufferCreate(
                    kCFAllocatorDefault,
                    static_cast<size_t>(width_), static_cast<size_t>(height_),
                    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                    nullptr, pb.put());
                if (pb_st != kCVReturnSuccess || !pb) {
                    err = format_osstatus("CVPixelBufferCreate failed", pb_st);
                    return false;
                }
            }

            if (!i420_to_nv12_pixel_buffer(frame, pb.get())) {
                err = "failed to copy I420 into NV12 CVPixelBuffer";
                return false;
            }

            CFScopedRef<CFDictionaryRef> frame_props;
            if (force_idr) {
                const void* keys[] = {kVTEncodeFrameOptionKey_ForceKeyFrame};
                const void* vals[] = {kCFBooleanTrue};
                frame_props.reset(CFDictionaryCreate(
                    kCFAllocatorDefault, keys, vals, 1,
                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
            }

            const CMTime pts = CMTimeMake(static_cast<int64_t>(frame_index_), fps_);
            const CMTime dur = CMTimeMake(1, fps_);
            ++frame_index_;
            const uint64_t seq = ++next_seq_;

            VTEncodeInfoFlags info_flags = 0;
            const OSStatus enc_st = VTCompressionSessionEncodeFrame(
                session_.get(),
                pb.get(),
                pts,
                dur,
                frame_props.get(),
                reinterpret_cast<void*>(static_cast<uintptr_t>(seq)),
                &info_flags);
            if (enc_st != noErr) {
                err = format_osstatus("VTCompressionSessionEncodeFrame failed", enc_st);
                return false;
            }

            std::unique_lock<std::mutex> lock(state_->mutex);
            state_->cv.wait_for(lock, std::chrono::milliseconds(500), [this]() {
                return state_->closed || !state_->results.empty();
            });
            if (state_->closed) {
                err = "VideoToolbox encoder closed";
                return false;
            }
            if (state_->results.empty()) {
                return true;
            }

            VtEncodedOutput item = std::move(state_->results.front());
            state_->results.pop_front();
            lock.unlock();

            if (item.status != noErr) {
                err = format_osstatus("VideoToolbox encode callback failed", item.status);
                return false;
            }

            out.annexb_data = std::move(item.annexb_data);
            out.is_idr = item.is_idr;
            return true;
        }
    }

    std::string backend_name() const override {
        return is_hw_ ? "videotoolbox-hw" : "videotoolbox-sw";
    }

    bool is_hardware() const override { return is_hw_; }

private:
    void shutdown() noexcept {
        initialized_ = false;
        if (session_) {
            VTCompressionSessionCompleteFrames(session_.get(), kCMTimeInvalid);
            VTCompressionSessionInvalidate(session_.get());
        }
        if (state_) {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->closed = true;
            state_->results.clear();
            state_->cv.notify_all();
        }
        session_.reset();
        state_.reset();
    }

    bool prefer_hw_ = true;
    bool initialized_ = false;
    bool is_hw_ = false;
    int width_ = 0;
    int height_ = 0;
    int fps_ = 15;
    int bitrate_ = 260000;
    uint64_t frame_index_ = 0;
    uint64_t next_seq_ = 0;
    std::shared_ptr<VtEncodeState> state_;
    CFScopedRef<VTCompressionSessionRef> session_;
};

struct NalSpan {
    const uint8_t* ptr = nullptr;
    size_t len = 0;
};

std::vector<NalSpan> split_annexb_nalus(const uint8_t* data, size_t len) {
    std::vector<NalSpan> nalus;
    if (data == nullptr || len < 4) {
        return nalus;
    }

    auto find_sc = [&](size_t from, size_t& sc_pos, size_t& sc_len) -> bool {
        for (size_t i = from; i + 3 <= len; ++i) {
            if (data[i] == 0x00 && data[i + 1] == 0x00) {
                if (data[i + 2] == 0x01) {
                    sc_pos = i;
                    sc_len = 3;
                    return true;
                }
                if (data[i + 2] == 0x00 && i + 3 < len && data[i + 3] == 0x01) {
                    sc_pos = i;
                    sc_len = 4;
                    return true;
                }
            }
        }
        return false;
    };

    size_t sc_pos = 0;
    size_t sc_len = 0;
    if (!find_sc(0, sc_pos, sc_len)) {
        return nalus;
    }

    size_t nal_start = sc_pos + sc_len;
    while (nal_start < len) {
        size_t next_pos = 0;
        size_t next_len = 0;
        const bool has_next = find_sc(nal_start, next_pos, next_len);
        const size_t nal_end = has_next ? next_pos : len;
        if (nal_end > nal_start) {
            nalus.push_back({data + nal_start, nal_end - nal_start});
        }
        if (!has_next) {
            break;
        }
        nal_start = next_pos + next_len;
    }
    return nalus;
}

struct VtDecodeCallResult {
    int target_w = 0;
    int target_h = 0;
    DecodedFrame* out_rgba = nullptr;
    I420Buffer* scratch_i420 = nullptr;
    bool got_frame = false;
    OSStatus status = noErr;
};

void vt_decompression_output_callback(void* /*decompressionOutputRefCon*/,
                                      void* sourceFrameRefCon,
                                      OSStatus status,
                                      VTDecodeInfoFlags infoFlags,
                                      CVImageBufferRef imageBuffer,
                                      CMTime /*presentationTimeStamp*/,
                                      CMTime /*presentationDuration*/) {
    @autoreleasepool {
        if (sourceFrameRefCon == nullptr) {
            return;
        }
        auto* res = static_cast<VtDecodeCallResult*>(sourceFrameRefCon);
        res->status = status;
        if (status != noErr || (infoFlags & kVTDecodeInfo_FrameDropped) != 0 ||
            imageBuffer == nullptr || res->out_rgba == nullptr || res->scratch_i420 == nullptr) {
            return;
        }

        if (!cv_pixel_buffer_to_i420(imageBuffer, *res->scratch_i420) ||
            !res->scratch_i420->valid()) {
            res->status = kVTInvalidSessionErr;
            return;
        }

        res->out_rgba->width = res->target_w;
        res->out_rgba->height = res->target_h;
        res->out_rgba->rgba.resize(
            static_cast<size_t>(res->target_w) * static_cast<size_t>(res->target_h) * 4u);
        scale_letterbox_i420_to_rgba(
            res->scratch_i420->y(), res->scratch_i420->y_stride(),
            res->scratch_i420->u(), res->scratch_i420->u_stride(),
            res->scratch_i420->v(), res->scratch_i420->v_stride(),
            res->scratch_i420->width, res->scratch_i420->height,
            res->out_rgba->rgba.data(), res->target_w, res->target_h);
        res->got_frame = true;
    }
}

class VtH264Decoder final : public IH264Decoder {
public:
    explicit VtH264Decoder(bool prefer_hw) : prefer_hw_(prefer_hw) {}
    ~VtH264Decoder() override { teardown_session(); }

    bool init(std::string& err) override {
        teardown_session();
        err.clear();
        active_sps_.clear();
        active_pps_.clear();
        is_hw_ = prefer_hw_ && VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
        initialized_ = true;
        std::fprintf(stderr,
                     "ctdozlite-media-helper: macOS VideoToolbox H.264 decoder initialized (hw_supported=%s)\n",
                     is_hw_ ? "true" : "false");
        return true;
    }

    bool decode_annexb(const uint8_t* data, size_t len,
                       int target_w, int target_h,
                       DecodedFrame& out_rgba, bool& got_frame,
                       std::string& err) override {
        got_frame = false;
        out_rgba.width = 0;
        out_rgba.height = 0;
        out_rgba.rgba.clear();

        if (!initialized_) {
            err = "VideoToolbox decoder is not initialized";
            return false;
        }
        if (data == nullptr || len == 0 || target_w <= 0 || target_h <= 0) {
            err = "invalid decode_annexb arguments";
            return false;
        }

        @autoreleasepool {
            const std::vector<NalSpan> nalus = split_annexb_nalus(data, len);
            if (nalus.empty()) {
                return true;
            }

            std::vector<uint8_t> new_sps = active_sps_;
            std::vector<uint8_t> new_pps = active_pps_;
            bool saw_sps = false;
            bool saw_pps = false;
            std::vector<uint8_t> avcc_payload;

            for (const NalSpan& nal : nalus) {
                const uint8_t nal_type = nal.ptr[0] & 0x1Fu;
                if (nal_type == 7u) {
                    new_sps.assign(nal.ptr, nal.ptr + nal.len);
                    saw_sps = true;
                } else if (nal_type == 8u) {
                    new_pps.assign(nal.ptr, nal.ptr + nal.len);
                    saw_pps = true;
                } else if (nal_type == 9u) {
                    continue;
                } else if (nal_type >= 1u && nal_type <= 5u) {
                    const uint32_t nlen = static_cast<uint32_t>(nal.len);
                    const uint8_t hdr[4] = {
                        static_cast<uint8_t>((nlen >> 24) & 0xFFu),
                        static_cast<uint8_t>((nlen >> 16) & 0xFFu),
                        static_cast<uint8_t>((nlen >> 8) & 0xFFu),
                        static_cast<uint8_t>(nlen & 0xFFu),
                    };
                    avcc_payload.insert(avcc_payload.end(), hdr, hdr + 4);
                    avcc_payload.insert(avcc_payload.end(), nal.ptr, nal.ptr + nal.len);
                }
            }

            if ((saw_sps || saw_pps) && !new_sps.empty() && !new_pps.empty()) {
                if (!format_desc_ || new_sps != active_sps_ || new_pps != active_pps_) {
                    if (!update_format_and_session(new_sps, new_pps, err)) {
                        return false;
                    }
                }
            }

            if (avcc_payload.empty() || !session_ || !format_desc_) {
                return true;
            }

            CFScopedRef<CMBlockBufferRef> block_buf;
            OSStatus st = CMBlockBufferCreateWithMemoryBlock(
                kCFAllocatorDefault,
                nullptr,
                avcc_payload.size(),
                kCFAllocatorDefault,
                nullptr,
                0,
                avcc_payload.size(),
                0,
                block_buf.put());
            if (st != noErr || !block_buf) {
                err = format_osstatus("CMBlockBufferCreateWithMemoryBlock failed", st);
                return false;
            }
            st = CMBlockBufferReplaceDataBytes(
                avcc_payload.data(), block_buf.get(), 0, avcc_payload.size());
            if (st != noErr) {
                err = format_osstatus("CMBlockBufferReplaceDataBytes failed", st);
                return false;
            }

            const size_t sample_size = avcc_payload.size();
            CFScopedRef<CMSampleBufferRef> sample_buf;
            st = CMSampleBufferCreateReady(
                kCFAllocatorDefault,
                block_buf.get(),
                format_desc_.get(),
                1,
                0,
                nullptr,
                1,
                &sample_size,
                sample_buf.put());
            if (st != noErr || !sample_buf) {
                err = format_osstatus("CMSampleBufferCreateReady failed", st);
                return false;
            }

            VtDecodeCallResult call_res;
            call_res.target_w = target_w;
            call_res.target_h = target_h;
            call_res.out_rgba = &out_rgba;
            call_res.scratch_i420 = &decoded_i420_;

            VTDecodeInfoFlags info_flags = 0;
            st = VTDecompressionSessionDecodeFrame(
                session_.get(),
                sample_buf.get(),
                0,
                &call_res,
                &info_flags);
            if (st == kVTInvalidSessionErr && !active_sps_.empty() && !active_pps_.empty()) {
                teardown_session();
                if (update_format_and_session(active_sps_, active_pps_, err)) {
                    st = VTDecompressionSessionDecodeFrame(
                        session_.get(),
                        sample_buf.get(),
                        0,
                        &call_res,
                        &info_flags);
                }
            }
            if (st != noErr) {
                err = format_osstatus("VTDecompressionSessionDecodeFrame failed", st);
                return false;
            }

            const OSStatus wait_st = VTDecompressionSessionWaitForAsynchronousFrames(session_.get());
            if (wait_st != noErr) {
                err = format_osstatus("VTDecompressionSessionWaitForAsynchronousFrames failed", wait_st);
                return false;
            }
            if (call_res.status != noErr) {
                err = format_osstatus("VideoToolbox decode callback failed", call_res.status);
                return false;
            }

            got_frame = call_res.got_frame;
            return true;
        }
    }

    bool flush(int /*target_w*/, int /*target_h*/, DecodedFrame& out_rgba,
               bool& got_frame, std::string& err) override {
        got_frame = false;
        out_rgba.width = 0;
        out_rgba.height = 0;
        out_rgba.rgba.clear();
        err.clear();
        if (session_) {
            VTDecompressionSessionFinishDelayedFrames(session_.get());
            VTDecompressionSessionWaitForAsynchronousFrames(session_.get());
        }
        return true;
    }

    std::string backend_name() const override {
        return is_hw_ ? "videotoolbox-hw" : "videotoolbox-sw";
    }

    bool is_hardware() const override { return is_hw_; }

private:
    void teardown_session() noexcept {
        if (session_) {
            VTDecompressionSessionWaitForAsynchronousFrames(session_.get());
            VTDecompressionSessionInvalidate(session_.get());
            session_.reset();
        }
        format_desc_.reset();
    }

    bool update_format_and_session(const std::vector<uint8_t>& sps,
                                   const std::vector<uint8_t>& pps,
                                   std::string& err) {
        const uint8_t* param_ptrs[2] = {sps.data(), pps.data()};
        const size_t param_sizes[2] = {sps.size(), pps.size()};
        CFScopedRef<CMVideoFormatDescriptionRef> new_fmt;
        OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
            kCFAllocatorDefault,
            2,
            param_ptrs,
            param_sizes,
            4,
            new_fmt.put());
        if (st != noErr || !new_fmt) {
            err = format_osstatus("CMVideoFormatDescriptionCreateFromH264ParameterSets failed", st);
            return false;
        }

        if (session_ && VTDecompressionSessionCanAcceptFormatDescription(session_.get(), new_fmt.get())) {
            format_desc_ = std::move(new_fmt);
            active_sps_ = sps;
            active_pps_ = pps;
            return true;
        }

        if (session_) {
            VTDecompressionSessionWaitForAsynchronousFrames(session_.get());
            VTDecompressionSessionInvalidate(session_.get());
            session_.reset();
        }

        CFScopedRef<CFMutableDictionaryRef> dec_spec;
        if (prefer_hw_) {
            dec_spec.reset(CFDictionaryCreateMutable(
                kCFAllocatorDefault, 1,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
            if (dec_spec) {
                CFDictionarySetValue(
                    dec_spec.get(),
                    kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder,
                    kCFBooleanTrue);
            }
        }

        CFScopedRef<CFMutableDictionaryRef> dst_attrs(CFDictionaryCreateMutable(
            kCFAllocatorDefault, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
        if (dst_attrs) {
            const int32_t nv12_fmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            CFScopedRef<CFNumberRef> fmt_num(
                CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &nv12_fmt));
            if (fmt_num) {
                CFDictionarySetValue(dst_attrs.get(), kCVPixelBufferPixelFormatTypeKey, fmt_num.get());
            }
        }

        VTDecompressionOutputCallbackRecord cb{};
        cb.decompressionOutputCallback = vt_decompression_output_callback;
        cb.decompressionOutputRefCon = this;

        st = VTDecompressionSessionCreate(
            kCFAllocatorDefault,
            new_fmt.get(),
            dec_spec.get(),
            dst_attrs.get(),
            &cb,
            session_.put());
        if (st != noErr && dec_spec) {
            st = VTDecompressionSessionCreate(
                kCFAllocatorDefault,
                new_fmt.get(),
                nullptr,
                dst_attrs.get(),
                &cb,
                session_.put());
        }
        if (st != noErr || !session_) {
            err = format_osstatus("VTDecompressionSessionCreate failed", st);
            return false;
        }

        VTSessionSetProperty(session_.get(), kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);

        is_hw_ = false;
        CFTypeRef using_hw_ref = nullptr;
        if (VTSessionCopyProperty(
                session_.get(),
                kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                kCFAllocatorDefault,
                &using_hw_ref) == noErr &&
            using_hw_ref != nullptr) {
            CFScopedRef<CFTypeRef> hw_guard(using_hw_ref);
            if (CFGetTypeID(using_hw_ref) == CFBooleanGetTypeID()) {
                is_hw_ = CFBooleanGetValue(static_cast<CFBooleanRef>(using_hw_ref));
            }
        }

        format_desc_ = std::move(new_fmt);
        active_sps_ = sps;
        active_pps_ = pps;

        const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(format_desc_.get());
        std::fprintf(stderr,
                     "ctdozlite-media-helper: macOS VideoToolbox H.264 decoder active hw=%s %dx%d\n",
                     is_hw_ ? "true" : "false",
                     static_cast<int>(dims.width),
                     static_cast<int>(dims.height));
        return true;
    }

    bool prefer_hw_ = true;
    bool initialized_ = false;
    bool is_hw_ = false;
    std::vector<uint8_t> active_sps_;
    std::vector<uint8_t> active_pps_;
    I420Buffer decoded_i420_;
    CFScopedRef<CMVideoFormatDescriptionRef> format_desc_;
    CFScopedRef<VTDecompressionSessionRef> session_;
};

}  // namespace

std::vector<CameraInfo> enumerate_cameras_platform() {
    @autoreleasepool {
        NSArray<AVCaptureDevice*>* devices = discover_video_devices();
        std::vector<CameraInfo> out;
        if (devices == nil) {
            return out;
        }
        out.reserve(devices.count);
        for (AVCaptureDevice* dev in devices) {
            CameraInfo info;
            info.id = nsstring_to_std(dev.uniqueID);
            info.name = nsstring_to_std(dev.localizedName);
            if (info.id.empty()) {
                info.id = info.name;
            }
            if (info.name.empty()) {
                info.name = info.id;
            }
            info.backend = "avfoundation";
            if (!info.id.empty()) {
                out.push_back(std::move(info));
            }
        }
        return out;
    }
}

ProbeResult probe_platform_capabilities() {
    @autoreleasepool {
        ProbeResult res;
        res.capture_backends.push_back("avfoundation");

        std::string err;
        auto enc = create_h264_encoder(true);
        if (enc && enc->init(320, 240, 15, 260000, err)) {
            res.h264_encode = enc->backend_name();
            res.encode_hw = enc->is_hardware();
        } else {
            res.h264_encode = "none";
            res.encode_hw = false;
        }

        const bool hw_dec = VTIsHardwareDecodeSupported(kCMVideoCodecType_H264);
        res.h264_decode = hw_dec ? "videotoolbox-hw" : "videotoolbox-sw";
        res.decode_hw = hw_dec;
        return res;
    }
}

std::unique_ptr<ICameraCapture> create_camera_capture() {
    return std::make_unique<AvfCameraCapture>();
}

std::unique_ptr<IH264Encoder> create_h264_encoder(bool prefer_hw) {
    return std::make_unique<VtH264Encoder>(prefer_hw);
}

std::unique_ptr<IH264Decoder> create_h264_decoder(bool prefer_hw) {
    return std::make_unique<VtH264Decoder>(prefer_hw);
}

}  // namespace czmh
