#include "backend.hpp"
#include "pixel_ops.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace czmh {

std::vector<std::string> probe_capture_backends_linux();

namespace {

// OpenH264 2.x ABI structures and C++ vtable interfaces loaded at runtime via dlopen.
constexpr int kOpenH264VideoFormatI420 = 23;
constexpr int kOpenH264CameraRealtime = 0;
constexpr int kOpenH264RcBitrateMode = 1;
constexpr int kOpenH264ProfileBaseline = 66;
constexpr int kOpenH264Level30 = 30;
constexpr int kOpenH264ConstantId = 0;
constexpr int kOpenH264FrameTypeIdr = 1;
constexpr int kOpenH264BitstreamAvc = 0;
constexpr int kOpenH264EcSliceCopy = 2;

constexpr int kEncOptIdrInterval = 1;
constexpr int kEncOptRcFrameSkip = 9;
constexpr int kEncOptTraceLevel = 25;
constexpr int kEncOptTraceCallback = 26;
constexpr int kEncOptTraceCallbackCtx = 27;

constexpr int kDecOptEndOfStream = 1;
constexpr int kDecOptTraceLevel = 9;
constexpr int kDecOptTraceCallback = 10;
constexpr int kDecOptTraceCallbackCtx = 11;

constexpr int kWelsLogError = 1;

struct SEncParamBase {
    int iUsageType;
    int iPicWidth;
    int iPicHeight;
    int iTargetBitrate;
    int iRCMode;
    float fMaxFrameRate;
};
static_assert(sizeof(SEncParamBase) == 24, "SEncParamBase ABI size mismatch");

struct SSliceArgument {
    unsigned int uiSliceMode;
    unsigned int uiSliceNum;
    unsigned int uiSliceMbNum[35];
    unsigned int uiSliceSizeConstraint;
};
static_assert(sizeof(SSliceArgument) == 152, "SSliceArgument ABI size mismatch");

struct SSpatialLayerConfig {
    int iVideoWidth;
    int iVideoHeight;
    float fFrameRate;
    int iSpatialBitrate;
    int iMaxSpatialBitrate;
    int uiProfileIdc;
    int uiLevelIdc;
    int iDLayerQp;
    SSliceArgument sSliceArgument;
    uint8_t tail_fields[16];
};
static_assert(sizeof(SSpatialLayerConfig) == 200, "SSpatialLayerConfig ABI size mismatch");

struct SEncParamExt {
    int iUsageType;
    int iPicWidth;
    int iPicHeight;
    int iTargetBitrate;
    int iRCMode;
    float fMaxFrameRate;
    int iTemporalLayerNum;
    int iSpatialLayerNum;
    SSpatialLayerConfig sSpatialLayers[4];
    int iComplexityMode;
    unsigned int uiIntraPeriod;
    int iNumRefFrame;
    int eSpsPpsIdStrategy;
    bool bPrefixNalAddingCtrl;
    bool bEnableSSEI;
    bool bSimulcastAVC;
    uint8_t pad_after_simulcast;
    int iPaddingFlag;
    int iEntropyCodingModeFlag;
    bool bEnableFrameSkip;
    uint8_t pad_after_skip[3];
    int iMaxBitrate;
    int iMaxQp;
    int iMinQp;
    unsigned int uiMaxNalSize;
    bool bEnableLongTermReference;
    uint8_t pad_after_ltr[3];
    int iLTRRefNum;
    int iLtrMarkPeriod;
    unsigned short iMultipleThreadIdc;
    uint8_t tail_fields[30];
};
static_assert(sizeof(SEncParamExt) == 924, "SEncParamExt ABI size mismatch");
static_assert(offsetof(SEncParamExt, sSpatialLayers) == 0x20, "sSpatialLayers offset mismatch");
static_assert(offsetof(SEncParamExt, uiIntraPeriod) == 0x344, "uiIntraPeriod offset mismatch");
static_assert(offsetof(SEncParamExt, eSpsPpsIdStrategy) == 0x34c, "eSpsPpsIdStrategy offset mismatch");
static_assert(offsetof(SEncParamExt, bEnableFrameSkip) == 0x35c, "bEnableFrameSkip offset mismatch");
static_assert(offsetof(SEncParamExt, iMultipleThreadIdc) == 0x37c, "iMultipleThreadIdc offset mismatch");

struct SSourcePicture {
    int iColorFormat;
    int iStride[4];
    uint8_t pad_ptr[4];
    unsigned char* pData[4];
    int iPicWidth;
    int iPicHeight;
    long long uiTimeStamp;
};
static_assert(sizeof(SSourcePicture) == 72, "SSourcePicture ABI size mismatch");
static_assert(offsetof(SSourcePicture, pData) == 24, "pData offset mismatch");
static_assert(offsetof(SSourcePicture, iPicWidth) == 56, "iPicWidth offset mismatch");
static_assert(offsetof(SSourcePicture, iPicHeight) == 60, "iPicHeight offset mismatch");
static_assert(offsetof(SSourcePicture, uiTimeStamp) == 64, "uiTimeStamp offset mismatch");

struct SLayerBSInfo {
    unsigned char uiTemporalId;
    unsigned char uiSpatialId;
    unsigned char uiQualityId;
    uint8_t pad_0;
    int eFrameType;
    unsigned char uiLayerType;
    uint8_t pad_1[3];
    int iSubSeqId;
    int iNalCount;
    uint8_t pad_2[4];
    int* pNalLengthInByte;
    unsigned char* pBsBuf;
    uint64_t reserved_tail[2];
};
static_assert(sizeof(SLayerBSInfo) == 56, "SLayerBSInfo ABI size mismatch");
static_assert(offsetof(SLayerBSInfo, eFrameType) == 4, "eFrameType offset mismatch");
static_assert(offsetof(SLayerBSInfo, uiLayerType) == 8, "uiLayerType offset mismatch");
static_assert(offsetof(SLayerBSInfo, iNalCount) == 16, "iNalCount offset mismatch");
static_assert(offsetof(SLayerBSInfo, pNalLengthInByte) == 24, "pNalLengthInByte offset mismatch");
static_assert(offsetof(SLayerBSInfo, pBsBuf) == 32, "pBsBuf offset mismatch");

struct SFrameBSInfo {
    int iLayerNum;
    uint8_t pad_0[4];
    SLayerBSInfo sLayerInfo[128];
    int eFrameType;
    int iFrameSizeInBytes;
    long long uiTimeStamp;
};
static_assert(offsetof(SFrameBSInfo, sLayerInfo) == 8, "sLayerInfo offset mismatch");
static_assert(offsetof(SFrameBSInfo, eFrameType) == 0x1c08, "SFrameBSInfo::eFrameType offset mismatch");
static_assert(offsetof(SFrameBSInfo, iFrameSizeInBytes) == 0x1c0c, "iFrameSizeInBytes offset mismatch");
static_assert(offsetof(SFrameBSInfo, uiTimeStamp) == 0x1c10, "uiTimeStamp offset mismatch");

struct SVideoProperty {
    unsigned int size;
    int eVideoBsType;
};

struct SDecodingParam {
    char* pFileNameRestructed;
    unsigned int uiCpuLoad;
    unsigned char uiTargetDqLayer;
    uint8_t pad_0[3];
    int eEcActiveIdc;
    bool bParseOnly;
    uint8_t pad_1[3];
    SVideoProperty sVideoProperty;
};
static_assert(sizeof(SDecodingParam) == 32, "SDecodingParam ABI size mismatch");
static_assert(offsetof(SDecodingParam, eEcActiveIdc) == 16, "eEcActiveIdc offset mismatch");
static_assert(offsetof(SDecodingParam, bParseOnly) == 20, "bParseOnly offset mismatch");
static_assert(offsetof(SDecodingParam, sVideoProperty) == 24, "sVideoProperty offset mismatch");

struct SSysMEMBuffer {
    int iWidth;
    int iHeight;
    int iFormat;
    int iStride[2];
};

struct SBufferInfo {
    int iBufferStatus;
    uint8_t pad_0[4];
    unsigned long long uiInBsTimeStamp;
    unsigned long long uiOutYuvTimeStamp;
    union {
        SSysMEMBuffer sSystemBuffer;
    } UsrData;
    uint8_t pad_1[4];
    unsigned char* pDst[3];
};
static_assert(sizeof(SBufferInfo) == 72, "SBufferInfo ABI size mismatch");
static_assert(offsetof(SBufferInfo, UsrData) == 24, "UsrData offset mismatch");
static_assert(offsetof(SBufferInfo, pDst) == 48, "pDst offset mismatch");

struct ISVCEncoder;
struct ISVCEncoderVtbl {
    int (*Initialize)(ISVCEncoder* self, const SEncParamBase* pParam);
    int (*InitializeExt)(ISVCEncoder* self, const SEncParamExt* pParam);
    int (*GetDefaultParams)(ISVCEncoder* self, SEncParamExt* pParam);
    int (*Uninitialize)(ISVCEncoder* self);
    int (*EncodeFrame)(ISVCEncoder* self, const SSourcePicture* kpSrcPic, SFrameBSInfo* pBsInfo);
    int (*EncodeParameterSets)(ISVCEncoder* self, SFrameBSInfo* pBsInfo);
    int (*ForceIntraFrame)(ISVCEncoder* self, bool bIDR, int iLayerId);
    int (*SetOption)(ISVCEncoder* self, int eOptionId, void* pOption);
    int (*GetOption)(ISVCEncoder* self, int eOptionId, void* pOption);
};
struct ISVCEncoder {
    const ISVCEncoderVtbl* vtbl;
};

struct ISVCDecoder;
struct ISVCDecoderVtbl {
    long (*Initialize)(ISVCDecoder* self, const SDecodingParam* pParam);
    long (*Uninitialize)(ISVCDecoder* self);
    int (*DecodeFrame)(ISVCDecoder* self, const unsigned char* pSrc, int iSrcLen,
                       unsigned char** ppDst, int* pStride, int* iWidth, int* iHeight);
    int (*DecodeFrameNoDelay)(ISVCDecoder* self, const unsigned char* pSrc, int iSrcLen,
                              unsigned char** ppDst, SBufferInfo* pDstInfo);
    int (*DecodeFrame2)(ISVCDecoder* self, const unsigned char* pSrc, int iSrcLen,
                        unsigned char** ppDst, SBufferInfo* pDstInfo);
    int (*FlushFrame)(ISVCDecoder* self, unsigned char** ppDst, SBufferInfo* pDstInfo);
    int (*DecodeParser)(ISVCDecoder* self, const unsigned char* pSrc, int iSrcLen,
                        void* pDstInfo);
    int (*DecodeFrameEx)(ISVCDecoder* self, const unsigned char* pSrc, int iSrcLen,
                         unsigned char* pDst, int iDstStride,
                         int* iDstLen, int* iWidth, int* iHeight, int* iColorFormat);
    long (*SetOption)(ISVCDecoder* self, int eOptionId, void* pOption);
    long (*GetOption)(ISVCDecoder* self, int eOptionId, void* pOption);
};
struct ISVCDecoder {
    const ISVCDecoderVtbl* vtbl;
};

using WelsCreateSVCEncoderFn = int (*)(ISVCEncoder**);
using WelsDestroySVCEncoderFn = void (*)(ISVCEncoder*);
using WelsCreateDecoderFn = long (*)(ISVCDecoder**);
using WelsDestroyDecoderFn = void (*)(ISVCDecoder*);
using WelsTraceCallbackFn = void (*)(void* ctx, int level, const char* msg);

struct OpenH264Version {
    unsigned int uMajor;
    unsigned int uMinor;
    unsigned int uRevision;
    unsigned int uReserved;
};
using WelsGetCodecVersionExFn = void (*)(OpenH264Version*);

void openh264_stderr_trace(void* /*ctx*/, int level, const char* msg) {
    if (msg != nullptr && level <= kWelsLogError) {
        std::fprintf(stderr, "ctdozlite-media-helper: openh264: %s\n", msg);
    }
}

struct OpenH264Library {
    void* handle = nullptr;
    std::string loaded_name;
    WelsCreateSVCEncoderFn create_encoder = nullptr;
    WelsDestroySVCEncoderFn destroy_encoder = nullptr;
    WelsCreateDecoderFn create_decoder = nullptr;
    WelsDestroyDecoderFn destroy_decoder = nullptr;
    WelsGetCodecVersionExFn get_version = nullptr;

    ~OpenH264Library() {
        unload();
    }

    bool load(std::string& err) {
        if (handle != nullptr) {
            return true;
        }
        const char* candidates[] = {
            "libopenh264.so.8",
            "libopenh264.so.7",
            "libopenh264.so.6",
            "libopenh264.so",
        };
        std::string last_err;
        for (const char* name : candidates) {
            void* h = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL);
            if (h == nullptr) {
                const char* e = ::dlerror();
                if (e != nullptr) {
                    last_err = e;
                }
                continue;
            }
            auto create_enc = reinterpret_cast<WelsCreateSVCEncoderFn>(
                ::dlsym(h, "WelsCreateSVCEncoder"));
            auto destroy_enc = reinterpret_cast<WelsDestroySVCEncoderFn>(
                ::dlsym(h, "WelsDestroySVCEncoder"));
            auto create_dec = reinterpret_cast<WelsCreateDecoderFn>(
                ::dlsym(h, "WelsCreateDecoder"));
            auto destroy_dec = reinterpret_cast<WelsDestroyDecoderFn>(
                ::dlsym(h, "WelsDestroyDecoder"));
            auto get_ver = reinterpret_cast<WelsGetCodecVersionExFn>(
                ::dlsym(h, "WelsGetCodecVersionEx"));
            if (create_enc == nullptr || destroy_enc == nullptr ||
                create_dec == nullptr || destroy_dec == nullptr) {
                ::dlclose(h);
                last_err = std::string("missing OpenH264 symbols in ") + name;
                continue;
            }
            handle = h;
            loaded_name = name;
            create_encoder = create_enc;
            destroy_encoder = destroy_enc;
            create_decoder = create_dec;
            destroy_decoder = destroy_dec;
            get_version = get_ver;
            return true;
        }
        err = "unable to load OpenH264 shared library" +
              (last_err.empty() ? std::string() : ": " + last_err);
        return false;
    }

    void unload() {
        create_encoder = nullptr;
        destroy_encoder = nullptr;
        create_decoder = nullptr;
        destroy_decoder = nullptr;
        get_version = nullptr;
        loaded_name.clear();
        if (handle != nullptr) {
            ::dlclose(handle);
            handle = nullptr;
        }
    }
};

struct VaapiProbeInfo {
    bool libva_loaded = false;
    bool initialized = false;
    bool h264_encode = false;
    bool h264_decode = false;
    std::string node_path;
};

void va_message_cb(void* /*ctx*/, const char* msg) {
    if (msg != nullptr && msg[0] != '\0') {
        std::fprintf(stderr, "ctdozlite-media-helper: libva: %s", msg);
    }
}

VaapiProbeInfo probe_vaapi_h264() {
    VaapiProbeInfo info;

    void* va_handle = ::dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
    void* vadrm_handle = ::dlopen("libva-drm.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (va_handle == nullptr || vadrm_handle == nullptr) {
        if (vadrm_handle != nullptr) {
            ::dlclose(vadrm_handle);
        }
        if (va_handle != nullptr) {
            ::dlclose(va_handle);
        }
        return info;
    }

    struct LibHandleGuard {
        void* h1;
        void* h2;
        ~LibHandleGuard() {
            if (h2 != nullptr) {
                ::dlclose(h2);
            }
            if (h1 != nullptr) {
                ::dlclose(h1);
            }
        }
    } lib_guard{va_handle, vadrm_handle};

    using VaGetDisplayDRMFn = void* (*)(int fd);
    using VaInitializeFn = int (*)(void* dpy, int* major, int* minor);
    using VaTerminateFn = int (*)(void* dpy);
    using VaMaxNumProfilesFn = int (*)(void* dpy);
    using VaMaxNumEntrypointsFn = int (*)(void* dpy);
    using VaQueryConfigProfilesFn = int (*)(void* dpy, int* profile_list, int* num_profiles);
    using VaQueryConfigEntrypointsFn = int (*)(void* dpy, int profile, int* entrypoint_list, int* num_entrypoints);
    using VaMsgCallbackFn = void (*)(void* user_context, const char* message);
    using VaSetCallbackFn = void* (*)(void* dpy, VaMsgCallbackFn cb, void* user_context);

    auto get_display_drm = reinterpret_cast<VaGetDisplayDRMFn>(::dlsym(vadrm_handle, "vaGetDisplayDRM"));
    auto va_init = reinterpret_cast<VaInitializeFn>(::dlsym(va_handle, "vaInitialize"));
    auto va_term = reinterpret_cast<VaTerminateFn>(::dlsym(va_handle, "vaTerminate"));
    auto va_max_profiles = reinterpret_cast<VaMaxNumProfilesFn>(::dlsym(va_handle, "vaMaxNumProfiles"));
    auto va_max_eps = reinterpret_cast<VaMaxNumEntrypointsFn>(::dlsym(va_handle, "vaMaxNumEntrypoints"));
    auto va_query_profiles = reinterpret_cast<VaQueryConfigProfilesFn>(::dlsym(va_handle, "vaQueryConfigProfiles"));
    auto va_query_eps = reinterpret_cast<VaQueryConfigEntrypointsFn>(::dlsym(va_handle, "vaQueryConfigEntrypoints"));
    auto va_set_info = reinterpret_cast<VaSetCallbackFn>(::dlsym(va_handle, "vaSetInfoCallback"));
    auto va_set_error = reinterpret_cast<VaSetCallbackFn>(::dlsym(va_handle, "vaSetErrorCallback"));

    if (get_display_drm == nullptr || va_init == nullptr || va_term == nullptr ||
        va_max_profiles == nullptr || va_max_eps == nullptr ||
        va_query_profiles == nullptr || va_query_eps == nullptr) {
        return info;
    }
    info.libva_loaded = true;

    constexpr int kVaProfileH264ConstrainedBaseline = 5;
    constexpr int kVaProfileH264Main = 6;
    constexpr int kVaProfileH264High = 7;
    constexpr int kVaEntrypointVLD = 1;
    constexpr int kVaEntrypointEncSlice = 6;
    constexpr int kVaEntrypointEncSliceLP = 8;

    for (int idx = 128; idx <= 131; ++idx) {
        const std::string node = "/dev/dri/renderD" + std::to_string(idx);
        struct stat st {};
        if (::stat(node.c_str(), &st) != 0) {
            continue;
        }
        const int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }

        void* dpy = get_display_drm(fd);
        if (dpy != nullptr) {
            if (va_set_info != nullptr) {
                (void)va_set_info(dpy, va_message_cb, nullptr);
            }
            if (va_set_error != nullptr) {
                (void)va_set_error(dpy, va_message_cb, nullptr);
            }
            int major = 0;
            int minor = 0;
            if (va_init(dpy, &major, &minor) == 0) {
                info.initialized = true;
                const int max_p = std::clamp(va_max_profiles(dpy), 1, 256);
                const int max_e = std::clamp(va_max_eps(dpy), 1, 64);
                std::vector<int> profiles(static_cast<size_t>(max_p));
                std::vector<int> eps(static_cast<size_t>(max_e));
                int num_profiles = 0;
                if (va_query_profiles(dpy, profiles.data(), &num_profiles) == 0 && num_profiles > 0) {
                    const int count_p = std::min(num_profiles, max_p);
                    for (int i = 0; i < count_p; ++i) {
                        const int p = profiles[static_cast<size_t>(i)];
                        if (p != kVaProfileH264ConstrainedBaseline &&
                            p != kVaProfileH264Main &&
                            p != kVaProfileH264High) {
                            continue;
                        }
                        int num_eps = 0;
                        if (va_query_eps(dpy, p, eps.data(), &num_eps) == 0 && num_eps > 0) {
                            const int count_e = std::min(num_eps, max_e);
                            for (int j = 0; j < count_e; ++j) {
                                const int ep = eps[static_cast<size_t>(j)];
                                if (ep == kVaEntrypointVLD) {
                                    info.h264_decode = true;
                                } else if (ep == kVaEntrypointEncSlice || ep == kVaEntrypointEncSliceLP) {
                                    info.h264_encode = true;
                                }
                            }
                        }
                    }
                }
                if (info.h264_encode || info.h264_decode) {
                    info.node_path = node;
                }
            }
            (void)va_term(dpy);
        }
        ::close(fd);
        if (info.h264_encode && info.h264_decode) {
            break;
        }
    }
    return info;
}

bool annexb_contains_idr(const std::vector<uint8_t>& data) noexcept {
    const size_t n = data.size();
    for (size_t i = 0; i + 4 <= n; ++i) {
        if (data[i] == 0x00 && data[i + 1] == 0x00) {
            if (data[i + 2] == 0x01 && i + 3 < n) {
                if ((data[i + 3] & 0x1Fu) == 5u) {
                    return true;
                }
            } else if (data[i + 2] == 0x00 && i + 3 < n && data[i + 3] == 0x01 && i + 4 < n) {
                if ((data[i + 4] & 0x1Fu) == 5u) {
                    return true;
                }
            }
        }
    }
    return false;
}

class OpenH264Encoder final : public IH264Encoder {
public:
    ~OpenH264Encoder() override {
        cleanup();
    }

    bool init(int width, int height, int fps, int bitrate, std::string& err) override {
        cleanup();
        if (width <= 0 || height <= 0 || fps <= 0 || bitrate <= 0) {
            err = "invalid encoder dimensions, fps, or bitrate";
            return false;
        }
        if (!lib_.load(err)) {
            return false;
        }
        if (lib_.create_encoder(&encoder_) != 0 || encoder_ == nullptr) {
            err = "WelsCreateSVCEncoder failed";
            cleanup();
            return false;
        }

        WelsTraceCallbackFn cb = openh264_stderr_trace;
        void* cb_ctx = nullptr;
        int trace_level = kWelsLogError;
        (void)encoder_->vtbl->SetOption(encoder_, kEncOptTraceCallbackCtx, &cb_ctx);
        (void)encoder_->vtbl->SetOption(encoder_, kEncOptTraceCallback, reinterpret_cast<void*>(&cb));
        (void)encoder_->vtbl->SetOption(encoder_, kEncOptTraceLevel, &trace_level);

        SEncParamExt ext{};
        if (encoder_->vtbl->GetDefaultParams(encoder_, &ext) != 0) {
            err = "OpenH264 GetDefaultParams failed";
            cleanup();
            return false;
        }

        ext.iUsageType = kOpenH264CameraRealtime;
        ext.iPicWidth = width;
        ext.iPicHeight = height;
        ext.iTargetBitrate = bitrate;
        ext.iRCMode = kOpenH264RcBitrateMode;
        ext.fMaxFrameRate = static_cast<float>(fps);
        ext.iTemporalLayerNum = 1;
        ext.iSpatialLayerNum = 1;
        ext.sSpatialLayers[0].iVideoWidth = width;
        ext.sSpatialLayers[0].iVideoHeight = height;
        ext.sSpatialLayers[0].fFrameRate = static_cast<float>(fps);
        ext.sSpatialLayers[0].iSpatialBitrate = bitrate;
        ext.sSpatialLayers[0].iMaxSpatialBitrate = bitrate;
        ext.sSpatialLayers[0].uiProfileIdc = kOpenH264ProfileBaseline;
        ext.sSpatialLayers[0].uiLevelIdc = kOpenH264Level30;
        ext.uiIntraPeriod = static_cast<unsigned int>(std::max(1, fps));
        ext.iNumRefFrame = 1;
        ext.eSpsPpsIdStrategy = kOpenH264ConstantId;
        ext.bEnableFrameSkip = false;
        ext.iMultipleThreadIdc = 1;

        if (encoder_->vtbl->InitializeExt(encoder_, &ext) != 0) {
            err = "OpenH264 InitializeExt failed";
            cleanup();
            return false;
        }

        int idr_interval = std::max(1, fps);
        (void)encoder_->vtbl->SetOption(encoder_, kEncOptIdrInterval, &idr_interval);
        bool frame_skip = false;
        (void)encoder_->vtbl->SetOption(encoder_, kEncOptRcFrameSkip, &frame_skip);

        width_ = width;
        height_ = height;
        fps_ = fps;
        frame_index_ = 0;

        if (lib_.get_version != nullptr) {
            OpenH264Version ver{};
            lib_.get_version(&ver);
            std::fprintf(stderr,
                         "ctdozlite-media-helper: openh264 encoder ready (%s %u.%u.%u) %dx%d@%dfps %dbps\n",
                         lib_.loaded_name.c_str(), ver.uMajor, ver.uMinor, ver.uRevision,
                         width, height, fps, bitrate);
        }
        return true;
    }

    bool encode_i420(const I420Buffer& frame, bool force_idr, EncodedFrame& out, std::string& err) override {
        err.clear();
        out.annexb_data.clear();
        out.is_idr = false;

        if (encoder_ == nullptr) {
            err = "OpenH264 encoder is not initialized";
            return false;
        }
        if (!frame.valid() || frame.width != width_ || frame.height != height_) {
            err = "input I420 frame dimensions do not match encoder";
            return false;
        }

        if (force_idr) {
            (void)encoder_->vtbl->ForceIntraFrame(encoder_, true, -1);
        }

        SSourcePicture pic{};
        pic.iColorFormat = kOpenH264VideoFormatI420;
        pic.iStride[0] = frame.y_stride();
        pic.iStride[1] = frame.u_stride();
        pic.iStride[2] = frame.v_stride();
        pic.pData[0] = const_cast<unsigned char*>(frame.y());
        pic.pData[1] = const_cast<unsigned char*>(frame.u());
        pic.pData[2] = const_cast<unsigned char*>(frame.v());
        pic.iPicWidth = frame.width;
        pic.iPicHeight = frame.height;
        pic.uiTimeStamp = (static_cast<long long>(frame_index_) * 1000LL) /
                          static_cast<long long>(std::max(1, fps_));
        ++frame_index_;

        SFrameBSInfo bs_info{};
        const int rc = encoder_->vtbl->EncodeFrame(encoder_, &pic, &bs_info);
        if (rc != 0) {
            err = "OpenH264 EncodeFrame failed with code " + std::to_string(rc);
            return false;
        }

        const int layer_count = std::clamp(bs_info.iLayerNum, 0, 128);
        size_t total_bytes = 0;
        for (int i = 0; i < layer_count; ++i) {
            const SLayerBSInfo& layer = bs_info.sLayerInfo[i];
            if (layer.pBsBuf == nullptr || layer.pNalLengthInByte == nullptr || layer.iNalCount <= 0) {
                continue;
            }
            for (int n = 0; n < layer.iNalCount; ++n) {
                if (layer.pNalLengthInByte[n] > 0) {
                    total_bytes += static_cast<size_t>(layer.pNalLengthInByte[n]);
                }
            }
        }
        out.annexb_data.reserve(total_bytes);
        for (int i = 0; i < layer_count; ++i) {
            const SLayerBSInfo& layer = bs_info.sLayerInfo[i];
            if (layer.pBsBuf == nullptr || layer.pNalLengthInByte == nullptr || layer.iNalCount <= 0) {
                continue;
            }
            size_t layer_bytes = 0;
            for (int n = 0; n < layer.iNalCount; ++n) {
                if (layer.pNalLengthInByte[n] > 0) {
                    layer_bytes += static_cast<size_t>(layer.pNalLengthInByte[n]);
                }
            }
            if (layer_bytes > 0) {
                out.annexb_data.insert(
                    out.annexb_data.end(),
                    layer.pBsBuf,
                    layer.pBsBuf + layer_bytes);
            }
        }

        out.is_idr = (bs_info.eFrameType == kOpenH264FrameTypeIdr) ||
                     annexb_contains_idr(out.annexb_data);
        return true;
    }

    std::string backend_name() const override {
        return "openh264";
    }

    bool is_hardware() const override {
        return false;
    }

private:
    void cleanup() {
        if (encoder_ != nullptr) {
            (void)encoder_->vtbl->Uninitialize(encoder_);
            if (lib_.destroy_encoder != nullptr) {
                lib_.destroy_encoder(encoder_);
            }
            encoder_ = nullptr;
        }
        lib_.unload();
        width_ = 0;
        height_ = 0;
        fps_ = 0;
        frame_index_ = 0;
    }

    OpenH264Library lib_;
    ISVCEncoder* encoder_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    int fps_ = 0;
    uint64_t frame_index_ = 0;
};

class OpenH264Decoder final : public IH264Decoder {
public:
    ~OpenH264Decoder() override {
        cleanup();
    }

    bool init(std::string& err) override {
        cleanup();
        if (!lib_.load(err)) {
            return false;
        }
        if (lib_.create_decoder(&decoder_) != 0 || decoder_ == nullptr) {
            err = "WelsCreateDecoder failed";
            cleanup();
            return false;
        }

        SDecodingParam param{};
        param.pFileNameRestructed = nullptr;
        param.uiCpuLoad = 0;
        param.uiTargetDqLayer = 0xFFu;
        param.eEcActiveIdc = kOpenH264EcSliceCopy;
        param.bParseOnly = false;
        param.sVideoProperty.size = sizeof(SVideoProperty);
        param.sVideoProperty.eVideoBsType = kOpenH264BitstreamAvc;

        if (decoder_->vtbl->Initialize(decoder_, &param) != 0) {
            err = "OpenH264 decoder Initialize failed";
            cleanup();
            return false;
        }

        WelsTraceCallbackFn cb = openh264_stderr_trace;
        void* cb_ctx = nullptr;
        int trace_level = kWelsLogError;
        (void)decoder_->vtbl->SetOption(decoder_, kDecOptTraceCallbackCtx, &cb_ctx);
        (void)decoder_->vtbl->SetOption(decoder_, kDecOptTraceCallback, reinterpret_cast<void*>(&cb));
        (void)decoder_->vtbl->SetOption(decoder_, kDecOptTraceLevel, &trace_level);

        if (lib_.get_version != nullptr) {
            OpenH264Version ver{};
            lib_.get_version(&ver);
            std::fprintf(stderr,
                         "ctdozlite-media-helper: openh264 decoder ready (%s %u.%u.%u)\n",
                         lib_.loaded_name.c_str(), ver.uMajor, ver.uMinor, ver.uRevision);
        }
        return true;
    }

    bool decode_annexb(const uint8_t* data, size_t len,
                       int target_w, int target_h,
                       DecodedFrame& out_rgba, bool& got_frame,
                       std::string& err) override {
        err.clear();
        got_frame = false;

        if (decoder_ == nullptr) {
            err = "OpenH264 decoder is not initialized";
            return false;
        }
        if (data == nullptr || len == 0 || len > 0x3FFFFFFFu) {
            err = "invalid Annex-B input buffer";
            return false;
        }
        if (target_w <= 0 || target_h <= 0 || target_w > 4096 || target_h > 4096) {
            err = "invalid target RGBA dimensions";
            return false;
        }

        unsigned char* dst[3] = {nullptr, nullptr, nullptr};
        SBufferInfo buf_info{};
        const int rc = decoder_->vtbl->DecodeFrameNoDelay(
            decoder_, data, static_cast<int>(len), dst, &buf_info);

        constexpr int kDsOutOfMemory = 0x2000;
        constexpr int kDsInvalidArgument = 0x1000;
        if ((rc & (kDsOutOfMemory | kDsInvalidArgument)) != 0) {
            err = "OpenH264 DecodeFrameNoDelay fatal error code " + std::to_string(rc);
            return false;
        }

        return extract_rgba_frame(dst, buf_info, target_w, target_h, out_rgba, got_frame, err);
    }

    bool flush(int target_w, int target_h, DecodedFrame& out_rgba,
               bool& got_frame, std::string& err) override {
        err.clear();
        got_frame = false;
        if (decoder_ == nullptr) {
            return true;
        }
        if (target_w <= 0 || target_h <= 0 || target_w > 4096 || target_h > 4096) {
            err = "invalid target RGBA dimensions";
            return false;
        }
        if (!eos_sent_) {
            int eos = 1;
            (void)decoder_->vtbl->SetOption(decoder_, kDecOptEndOfStream, &eos);
            eos_sent_ = true;
        }
        unsigned char* dst[3] = {nullptr, nullptr, nullptr};
        SBufferInfo buf_info{};
        (void)decoder_->vtbl->FlushFrame(decoder_, dst, &buf_info);
        return extract_rgba_frame(dst, buf_info, target_w, target_h, out_rgba, got_frame, err);
    }

    std::string backend_name() const override {
        return "openh264";
    }

    bool is_hardware() const override {
        return false;
    }

private:
    bool extract_rgba_frame(unsigned char* const dst[3], const SBufferInfo& buf_info,
                            int target_w, int target_h,
                            DecodedFrame& out_rgba, bool& got_frame, std::string& err) {
        if (buf_info.iBufferStatus != 1) {
            return true;
        }
        const SSysMEMBuffer& sb = buf_info.UsrData.sSystemBuffer;
        const int src_w = sb.iWidth;
        const int src_h = sb.iHeight;
        const int y_stride = sb.iStride[0];
        const int uv_stride = sb.iStride[1];
        if (sb.iFormat != kOpenH264VideoFormatI420 ||
            src_w <= 0 || src_h <= 0 || src_w > 4096 || src_h > 4096 ||
            y_stride < src_w || uv_stride < (src_w + 1) / 2 ||
            dst[0] == nullptr || dst[1] == nullptr || dst[2] == nullptr) {
            err = "unexpected OpenH264 decoded buffer layout";
            return false;
        }

        out_rgba.width = target_w;
        out_rgba.height = target_h;
        out_rgba.rgba.resize(static_cast<size_t>(target_w) * static_cast<size_t>(target_h) * 4u);
        scale_letterbox_i420_to_rgba(
            dst[0], y_stride,
            dst[1], uv_stride,
            dst[2], uv_stride,
            src_w, src_h,
            out_rgba.rgba.data(), target_w, target_h);
        got_frame = true;
        return true;
    }

    void cleanup() {
        if (decoder_ != nullptr) {
            (void)decoder_->vtbl->Uninitialize(decoder_);
            if (lib_.destroy_decoder != nullptr) {
                lib_.destroy_decoder(decoder_);
            }
            decoder_ = nullptr;
        }
        lib_.unload();
        eos_sent_ = false;
    }

    OpenH264Library lib_;
    ISVCDecoder* decoder_ = nullptr;
    bool eos_sent_ = false;
};

}  // namespace

ProbeResult probe_platform_capabilities() {
    ProbeResult res;
    res.capture_backends = probe_capture_backends_linux();

    const VaapiProbeInfo va = probe_vaapi_h264();
    if (va.h264_encode || va.h264_decode) {
        std::fprintf(stderr,
                     "ctdozlite-media-helper: VA-API H.264 capability detected on %s (enc=%s dec=%s); active codec uses openh264\n",
                     va.node_path.c_str(),
                     va.h264_encode ? "true" : "false",
                     va.h264_decode ? "true" : "false");
    }

    OpenH264Library lib;
    std::string load_err;
    if (lib.load(load_err)) {
        ISVCEncoder* enc = nullptr;
        if (lib.create_encoder(&enc) == 0 && enc != nullptr) {
            res.h264_encode = "openh264";
            res.encode_hw = false;
            lib.destroy_encoder(enc);
        }
        ISVCDecoder* dec = nullptr;
        if (lib.create_decoder(&dec) == 0 && dec != nullptr) {
            res.h264_decode = "openh264";
            res.decode_hw = false;
            lib.destroy_decoder(dec);
        }
    } else {
        std::fprintf(stderr, "ctdozlite-media-helper: %s\n", load_err.c_str());
    }

    return res;
}

std::unique_ptr<IH264Encoder> create_h264_encoder(bool prefer_hw) {
    if (prefer_hw) {
        const VaapiProbeInfo va = probe_vaapi_h264();
        if (va.h264_encode) {
            std::fprintf(stderr,
                         "ctdozlite-media-helper: VA-API H.264 encode probed on %s; falling back to openh264\n",
                         va.node_path.c_str());
        } else {
            std::fprintf(stderr,
                         "ctdozlite-media-helper: VA-API H.264 encode unavailable; using openh264 fallback\n");
        }
    }
    return std::make_unique<OpenH264Encoder>();
}

std::unique_ptr<IH264Decoder> create_h264_decoder(bool prefer_hw) {
    if (prefer_hw) {
        const VaapiProbeInfo va = probe_vaapi_h264();
        if (va.h264_decode) {
            std::fprintf(stderr,
                         "ctdozlite-media-helper: VA-API H.264 decode probed on %s; falling back to openh264\n",
                         va.node_path.c_str());
        } else {
            std::fprintf(stderr,
                         "ctdozlite-media-helper: VA-API H.264 decode unavailable; using openh264 fallback\n");
        }
    }
    return std::make_unique<OpenH264Decoder>();
}

}  // namespace czmh
