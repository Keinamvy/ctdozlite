#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WINVER
#define WINVER 0x0601
#endif

#include "backend.hpp"
#include "pixel_ops.hpp"
#include "protocol.hpp"

#include <windows.h>
#include <objbase.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <mferror.h>
#include <strmif.h>
#include <codecapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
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

#ifdef _MSC_VER
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace czmh {
namespace {

// Define MFT CLSIDs, CodecAPI GUIDs, and MF interface IIDs explicitly so both MSVC
// and MinGW-w64 compile and link cleanly without extra UUID static libraries.
inline constexpr GUID kClsidCMSH264EncoderMFT = {
    0x6ca50344u, 0x051au, 0x4dedu, {0x97u, 0x79u, 0xa4u, 0x33u, 0x05u, 0x16u, 0x5eu, 0x35u}};
inline constexpr GUID kClsidCMSH264DecoderMFT = {
    0x62ce7e72u, 0x4c71u, 0x4d20u, {0xb1u, 0x5du, 0x45u, 0x28u, 0x31u, 0xa8u, 0x7du, 0x9du}};

inline constexpr GUID kIidIUnknown = {
    0x00000000u, 0x0000u, 0x0000u, {0xc0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x46u}};
inline constexpr GUID kIidIMFAttributes = {
    0x2cd2d921u, 0xc447u, 0x44a7u, {0xa1u, 0x3cu, 0x4au, 0xdau, 0xbfu, 0xc2u, 0x47u, 0xe3u}};
inline constexpr GUID kIidIMFMediaSource = {
    0x279a808du, 0xaec7u, 0x40c8u, {0x9cu, 0x6bu, 0xa6u, 0xb4u, 0x92u, 0xc7u, 0x8au, 0x66u}};
inline constexpr GUID kIidIMFTransform = {
    0xbf94c121u, 0x5b05u, 0x4e6fu, {0x80u, 0x00u, 0xbau, 0x59u, 0x89u, 0x61u, 0x41u, 0x4du}};
inline constexpr GUID kIidIMFMediaEventGenerator = {
    0x2cd0bd52u, 0xbcd5u, 0x4b89u, {0xb6u, 0x2cu, 0xeau, 0xdcu, 0x0cu, 0x03u, 0x1eu, 0x7du}};
inline constexpr GUID kIidIMFAsyncCallback = {
    0xa27003cfu, 0x2354u, 0x4f2au, {0x8du, 0x6au, 0xabu, 0x7cu, 0xffu, 0x15u, 0x43u, 0x7eu}};
inline constexpr GUID kIidIMFSourceReaderCallback = {
    0xdeec8d99u, 0xfa1du, 0x4d82u, {0x84u, 0xc2u, 0x2cu, 0x89u, 0x69u, 0x94u, 0x48u, 0x67u}};
inline constexpr GUID kIidIMF2DBuffer = {
    0x7dc9d5f9u, 0x9ed9u, 0x44ecu, {0x9bu, 0xbfu, 0x06u, 0x00u, 0xbbu, 0x58u, 0x9fu, 0xbbu}};
inline constexpr GUID kIidICodecAPI = {
    0x901db4c7u, 0x31ceu, 0x41a2u, {0x85u, 0xdcu, 0x8fu, 0xa0u, 0xbfu, 0x41u, 0xb8u, 0xdau}};

inline constexpr GUID kCodecApiAVEncCommonRateControlMode = {
    0x1c0608e9u, 0x370cu, 0x4710u, {0x8au, 0x58u, 0xcbu, 0x61u, 0x81u, 0xc4u, 0x24u, 0x23u}};
inline constexpr GUID kCodecApiAVEncCommonMeanBitRate = {
    0xf7222374u, 0x2144u, 0x4815u, {0xb5u, 0x50u, 0xa3u, 0x7fu, 0x8eu, 0x12u, 0xeeu, 0x52u}};
inline constexpr GUID kCodecApiAVEncCommonLowLatency = {
    0x9d3ecd55u, 0x89e8u, 0x490au, {0x97u, 0x0au, 0x0cu, 0x95u, 0x48u, 0xd5u, 0xa5u, 0x6eu}};
inline constexpr GUID kCodecApiAVEncMPVGOPSize = {
    0x95f31b26u, 0x95a4u, 0x41aau, {0x93u, 0x03u, 0x24u, 0x6au, 0x7fu, 0xc6u, 0xeeu, 0xf1u}};
inline constexpr GUID kCodecApiAVEncVideoForceKeyFrame = {
    0x398c1b98u, 0x8353u, 0x475au, {0x9eu, 0xf2u, 0x8fu, 0x26u, 0x5du, 0x26u, 0x03u, 0x45u}};
inline constexpr GUID kCodecApiAVLowLatencyMode = {
    0x9c27891au, 0xed7au, 0x40e1u, {0x88u, 0xe8u, 0xb2u, 0x27u, 0x27u, 0xa0u, 0x24u, 0xeeu}};

inline constexpr GUID kMftFriendlyNameAttribute = {
    0x314ffbaeu, 0x5b41u, 0x4c95u, {0x9cu, 0x19u, 0x4eu, 0x7du, 0x58u, 0x6fu, 0xacu, 0xe3u}};
inline constexpr GUID kMfTransformAsync = {
    0xf81a699au, 0x649au, 0x497du, {0x8cu, 0x73u, 0x29u, 0xf8u, 0xfeu, 0xd6u, 0xadu, 0x7au}};
inline constexpr GUID kMfTransformAsyncUnlock = {
    0xe5666d6bu, 0x3422u, 0x4eb6u, {0xa4u, 0x21u, 0xdau, 0x7du, 0xb1u, 0xf8u, 0xe2u, 0x07u}};
inline constexpr GUID kMfVideoFormatI420 = {
    0x30323449u, 0x0000u, 0x0010u, {0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u}};

inline constexpr UINT32 kH264ProfileBase = 66u;
inline constexpr UINT32 kRateControlCbr = 0u;
inline constexpr UINT32 kMftEnumSync = 0x00000001u;
inline constexpr UINT32 kMftEnumHardware = 0x00000004u;
inline constexpr UINT32 kMftEnumLocal = 0x00000010u;
inline constexpr UINT32 kMftEnumSortAndFilter = 0x00000040u;

template <typename T>
class ComPtr {
public:
    ComPtr() noexcept = default;
    explicit ComPtr(T* ptr) noexcept : ptr_(ptr) {}
    ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_ != nullptr) {
            ptr_->AddRef();
        }
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    ~ComPtr() { reset(); }

    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this != &other) {
            ComPtr tmp(other);
            swap(tmp);
        }
        return *this;
    }

    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    void reset() noexcept {
        if (ptr_ != nullptr) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

    void attach(T* ptr) noexcept {
        reset();
        ptr_ = ptr;
    }

    T* detach() noexcept {
        T* tmp = ptr_;
        ptr_ = nullptr;
        return tmp;
    }

    void copy_from(T* ptr) noexcept {
        if (ptr_ == ptr) {
            return;
        }
        reset();
        ptr_ = ptr;
        if (ptr_ != nullptr) {
            ptr_->AddRef();
        }
    }

    T** put() noexcept {
        reset();
        return &ptr_;
    }

    T* get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    void swap(ComPtr& other) noexcept { std::swap(ptr_, other.ptr_); }

private:
    T* ptr_ = nullptr;
};

struct CoTaskMemDeleter {
    void operator()(void* p) const noexcept {
        if (p != nullptr) {
            CoTaskMemFree(p);
        }
    }
};

class ActivateListGuard {
public:
    ~ActivateListGuard() { reset(); }

    IMFActivate*** put_array() noexcept {
        reset();
        return &items_;
    }

    UINT32* put_count() noexcept { return &count_; }

    UINT32 count() const noexcept { return count_; }
    IMFActivate* operator[](size_t idx) const noexcept {
        return (items_ != nullptr && idx < static_cast<size_t>(count_)) ? items_[idx] : nullptr;
    }

    void reset() noexcept {
        if (items_ != nullptr) {
            for (UINT32 i = 0; i < count_; ++i) {
                if (items_[i] != nullptr) {
                    items_[i]->Release();
                    items_[i] = nullptr;
                }
            }
            CoTaskMemFree(items_);
            items_ = nullptr;
        }
        count_ = 0;
    }

private:
    IMFActivate** items_ = nullptr;
    UINT32 count_ = 0;
};

class ComMfGuard {
public:
    ComMfGuard() noexcept : init_thread_id_(GetCurrentThreadId()) {
        const HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr_com)) {
            com_ok_ = true;
            should_uninit_com_ = true;
        } else if (hr_com == RPC_E_CHANGED_MODE) {
            com_ok_ = true;
            should_uninit_com_ = false;
        } else {
            last_hr_ = hr_com;
            return;
        }

        const HRESULT hr_mf = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (SUCCEEDED(hr_mf)) {
            mf_ok_ = true;
        } else {
            last_hr_ = hr_mf;
        }
    }

    ComMfGuard(const ComMfGuard&) = delete;
    ComMfGuard& operator=(const ComMfGuard&) = delete;

    ~ComMfGuard() {
        if (mf_ok_) {
            MFShutdown();
            mf_ok_ = false;
        }
        if (should_uninit_com_ && GetCurrentThreadId() == init_thread_id_) {
            CoUninitialize();
        }
        should_uninit_com_ = false;
    }

    bool ok() const noexcept { return com_ok_ && mf_ok_; }
    HRESULT last_hr() const noexcept { return last_hr_; }

private:
    DWORD init_thread_id_ = 0;
    bool com_ok_ = false;
    bool should_uninit_com_ = false;
    bool mf_ok_ = false;
    HRESULT last_hr_ = S_OK;
};

std::string format_hresult(const char* prefix, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s (hr=0x%08lx)", prefix, static_cast<unsigned long>(hr));
    return std::string(buf);
}

std::string utf16_to_utf8(const wchar_t* wstr) {
    if (wstr == nullptr || wstr[0] == L'\0') {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(needed - 1), '\0');
    const int written =
        WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    while (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

std::string get_allocated_string_attr(IMFAttributes* attrs, const GUID& key) {
    if (attrs == nullptr) {
        return {};
    }
    wchar_t* raw = nullptr;
    UINT32 len = 0;
    if (FAILED(attrs->GetAllocatedString(key, &raw, &len)) || raw == nullptr) {
        return {};
    }
    std::unique_ptr<wchar_t, CoTaskMemDeleter> guard(raw);
    return utf16_to_utf8(raw);
}

std::string to_lower_ascii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool contains_ci(const std::string& haystack, const char* needle_lower) {
    return to_lower_ascii(haystack).find(needle_lower) != std::string::npos;
}

bool is_filtered_camera_name(const std::string& name) {
    return contains_ci(name, "ir camera") ||
           contains_ci(name, "infrared") ||
           contains_ci(name, "obs virtual");
}

bool create_sample_with_buffer(DWORD byte_size, DWORD alignment, ComPtr<IMFSample>& out_sample,
                               ComPtr<IMFMediaBuffer>& out_buffer) {
    out_sample.reset();
    out_buffer.reset();
    if (byte_size == 0) {
        return false;
    }
    HRESULT hr = S_OK;
    if (alignment > 1 && (alignment & (alignment - 1)) == 0) {
        hr = MFCreateAlignedMemoryBuffer(byte_size, alignment - 1, out_buffer.put());
    } else if (alignment > 1 && ((alignment + 1) & alignment) == 0) {
        hr = MFCreateAlignedMemoryBuffer(byte_size, alignment, out_buffer.put());
    } else {
        hr = MFCreateMemoryBuffer(byte_size, out_buffer.put());
    }
    if (FAILED(hr) || !out_buffer) {
        return false;
    }
    if (FAILED(MFCreateSample(out_sample.put())) || !out_sample) {
        out_buffer.reset();
        return false;
    }
    if (FAILED(out_sample->AddBuffer(out_buffer.get()))) {
        out_sample.reset();
        out_buffer.reset();
        return false;
    }
    return true;
}

int32_t read_default_stride(IMFMediaType* media_type, const GUID& subtype, UINT32 width) {
    UINT32 raw_stride = 0;
    if (media_type != nullptr &&
        SUCCEEDED(media_type->GetUINT32(MF_MT_DEFAULT_STRIDE, &raw_stride))) {
        const int32_t signed_stride = static_cast<int32_t>(raw_stride);
        if (signed_stride != 0) {
            return signed_stride;
        }
    }
    if (IsEqualGUID(subtype, MFVideoFormat_YUY2)) {
        return static_cast<int32_t>(width) * 2;
    }
    if (IsEqualGUID(subtype, MFVideoFormat_RGB32)) {
        return static_cast<int32_t>(width) * 4;
    }
    if (IsEqualGUID(subtype, MFVideoFormat_RGB24)) {
        return ((static_cast<int32_t>(width) * 3) + 3) & ~3;
    }
    return static_cast<int32_t>(width);
}

struct FrameLayout {
    GUID subtype = GUID_NULL;
    int coded_w = 0;
    int coded_h = 0;
    int vis_w = 0;
    int vis_h = 0;
    int crop_x = 0;
    int crop_y = 0;
    int32_t default_stride = 0;
};

bool read_frame_layout(IMFMediaType* mt, FrameLayout& out) {
    if (mt == nullptr) {
        return false;
    }
    GUID subtype = GUID_NULL;
    if (FAILED(mt->GetGUID(MF_MT_SUBTYPE, &subtype))) {
        return false;
    }
    UINT32 w = 0;
    UINT32 h = 0;
    if (FAILED(MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h)) || w == 0 || h == 0) {
        return false;
    }
    out.subtype = subtype;
    out.coded_w = static_cast<int>(w);
    out.coded_h = static_cast<int>(h);
    out.vis_w = out.coded_w;
    out.vis_h = out.coded_h;
    out.crop_x = 0;
    out.crop_y = 0;

    MFVideoArea area{};
    UINT32 blob_size = 0;
    if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                              reinterpret_cast<UINT8*>(&area),
                              sizeof(area),
                              &blob_size)) &&
        blob_size == sizeof(area) &&
        area.Area.cx > 0 && area.Area.cy > 0 &&
        area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
        area.OffsetX.value + area.Area.cx <= out.coded_w &&
        area.OffsetY.value + area.Area.cy <= out.coded_h) {
        out.crop_x = static_cast<int>(area.OffsetX.value) & ~1;
        out.crop_y = static_cast<int>(area.OffsetY.value) & ~1;
        out.vis_w = static_cast<int>(area.Area.cx);
        out.vis_h = static_cast<int>(area.Area.cy);
    }

    out.default_stride = read_default_stride(mt, subtype, w);
    return true;
}

class ScopedSampleBufferLock {
public:
    ScopedSampleBufferLock() = default;
    ~ScopedSampleBufferLock() { unlock(); }

    bool lock(IMFSample* sample, int32_t fallback_stride) {
        unlock();
        if (sample == nullptr) {
            return false;
        }
        if (FAILED(sample->ConvertToContiguousBuffer(buffer_.put())) || !buffer_) {
            return false;
        }
        if (SUCCEEDED(buffer_->QueryInterface(kIidIMF2DBuffer,
                                              reinterpret_cast<void**>(buf2d_.put()))) &&
            buf2d_) {
            BYTE* scan0 = nullptr;
            LONG pitch = 0;
            if (SUCCEEDED(buf2d_->Lock2D(&scan0, &pitch)) && scan0 != nullptr && pitch != 0) {
                locked_2d_ = true;
                data_ = scan0;
                stride_ = static_cast<int32_t>(pitch);
                has_cur_len_ = false;
                cur_len_ = 0;
                return true;
            }
            buf2d_.reset();
        }
        BYTE* ptr = nullptr;
        DWORD max_len = 0;
        DWORD cur_len = 0;
        if (FAILED(buffer_->Lock(&ptr, &max_len, &cur_len)) || ptr == nullptr) {
            buffer_.reset();
            return false;
        }
        locked_1d_ = true;
        data_ = ptr;
        stride_ = fallback_stride;
        has_cur_len_ = true;
        cur_len_ = static_cast<size_t>(cur_len);
        return true;
    }

    void unlock() noexcept {
        if (locked_2d_ && buf2d_) {
            buf2d_->Unlock2D();
        }
        if (locked_1d_ && buffer_) {
            buffer_->Unlock();
        }
        locked_2d_ = false;
        locked_1d_ = false;
        buf2d_.reset();
        buffer_.reset();
        data_ = nullptr;
        stride_ = 0;
        has_cur_len_ = false;
        cur_len_ = 0;
    }

    const uint8_t* data() const noexcept { return data_; }
    int32_t stride() const noexcept { return stride_; }
    bool is_2d() const noexcept { return locked_2d_; }
    bool has_cur_len() const noexcept { return has_cur_len_; }
    size_t cur_len() const noexcept { return cur_len_; }

private:
    ComPtr<IMFMediaBuffer> buffer_;
    ComPtr<IMF2DBuffer> buf2d_;
    const uint8_t* data_ = nullptr;
    int32_t stride_ = 0;
    bool locked_2d_ = false;
    bool locked_1d_ = false;
    bool has_cur_len_ = false;
    size_t cur_len_ = 0;
};

bool convert_sample_to_i420(IMFSample* sample, const FrameLayout& layout,
                            std::vector<uint8_t>& scratch, I420Buffer& out_i420) {
    if (sample == nullptr || layout.coded_w <= 0 || layout.coded_h <= 0 ||
        layout.vis_w <= 0 || layout.vis_h <= 0) {
        return false;
    }
    ScopedSampleBufferLock lock;
    if (!lock.lock(sample, layout.default_stride)) {
        return false;
    }

    const int cw = layout.coded_w;
    const int ch = layout.coded_h;
    const int vw = layout.vis_w;
    const int vh = layout.vis_h;
    const int cx = layout.crop_x;
    const int cy = layout.crop_y;
    const int32_t stride = lock.stride();
    const int abs_stride = stride < 0 ? -stride : stride;
    if (abs_stride <= 0) {
        return false;
    }

    if (!out_i420.allocate(vw, vh)) {
        return false;
    }

    if (IsEqualGUID(layout.subtype, MFVideoFormat_NV12)) {
        if (stride < vw || stride < cw) {
            return false;
        }
        const size_t min_bytes = static_cast<size_t>(stride) * static_cast<size_t>(ch) +
                                 static_cast<size_t>(stride) * static_cast<size_t>((ch + 1) / 2);
        if (lock.has_cur_len() && lock.cur_len() < min_bytes) {
            return false;
        }
        const uint8_t* y_base = lock.data() +
            static_cast<size_t>(cy) * static_cast<size_t>(stride) + static_cast<size_t>(cx);
        const uint8_t* uv_base = lock.data() +
            static_cast<size_t>(ch) * static_cast<size_t>(stride) +
            static_cast<size_t>(cy / 2) * static_cast<size_t>(stride) + static_cast<size_t>(cx);
        nv12_planes_to_i420(
            y_base, stride, uv_base, stride, vw, vh,
            out_i420.y(), out_i420.y_stride(),
            out_i420.u(), out_i420.u_stride(),
            out_i420.v(), out_i420.v_stride());
        return true;
    }

    if (IsEqualGUID(layout.subtype, MFVideoFormat_IYUV) ||
        IsEqualGUID(layout.subtype, kMfVideoFormatI420) ||
        IsEqualGUID(layout.subtype, MFVideoFormat_YV12)) {
        if (stride < cw) {
            return false;
        }
        const int src_cstride = (stride + 1) / 2;
        const int src_ch = (ch + 1) / 2;
        const size_t y_bytes = static_cast<size_t>(stride) * static_cast<size_t>(ch);
        const size_t c_bytes = static_cast<size_t>(src_cstride) * static_cast<size_t>(src_ch);
        if (lock.has_cur_len() && lock.cur_len() < y_bytes + c_bytes * 2u) {
            return false;
        }
        const bool is_yv12 = IsEqualGUID(layout.subtype, MFVideoFormat_YV12);
        const uint8_t* src_y = lock.data() +
            static_cast<size_t>(cy) * static_cast<size_t>(stride) + static_cast<size_t>(cx);
        const uint8_t* p1 = lock.data() + y_bytes +
            static_cast<size_t>(cy / 2) * static_cast<size_t>(src_cstride) +
            static_cast<size_t>(cx / 2);
        const uint8_t* p2 = lock.data() + y_bytes + c_bytes +
            static_cast<size_t>(cy / 2) * static_cast<size_t>(src_cstride) +
            static_cast<size_t>(cx / 2);
        const uint8_t* src_u = is_yv12 ? p2 : p1;
        const uint8_t* src_v = is_yv12 ? p1 : p2;

        for (int r = 0; r < vh; ++r) {
            std::memcpy(
                out_i420.y() + static_cast<size_t>(r) * static_cast<size_t>(out_i420.y_stride()),
                src_y + static_cast<size_t>(r) * static_cast<size_t>(stride),
                static_cast<size_t>(vw));
        }
        const int vcw = out_i420.chroma_width();
        const int vch = out_i420.chroma_height();
        for (int r = 0; r < vch; ++r) {
            std::memcpy(
                out_i420.u() + static_cast<size_t>(r) * static_cast<size_t>(out_i420.u_stride()),
                src_u + static_cast<size_t>(r) * static_cast<size_t>(src_cstride),
                static_cast<size_t>(vcw));
            std::memcpy(
                out_i420.v() + static_cast<size_t>(r) * static_cast<size_t>(out_i420.v_stride()),
                src_v + static_cast<size_t>(r) * static_cast<size_t>(src_cstride),
                static_cast<size_t>(vcw));
        }
        return true;
    }

    if (IsEqualGUID(layout.subtype, MFVideoFormat_YUY2)) {
        const int min_row = ((cw + 1) / 2) * 4;
        if (stride < min_row) {
            return false;
        }
        const size_t min_bytes = static_cast<size_t>(stride) * static_cast<size_t>(ch);
        if (lock.has_cur_len() && lock.cur_len() < min_bytes) {
            return false;
        }
        const uint8_t* src = lock.data() +
            static_cast<size_t>(cy) * static_cast<size_t>(stride) +
            static_cast<size_t>(cx) * 2u;
        yuyv_to_i420_strided(
            src, stride, vw, vh,
            out_i420.y(), out_i420.y_stride(),
            out_i420.u(), out_i420.u_stride(),
            out_i420.v(), out_i420.v_stride());
        return true;
    }

    if (IsEqualGUID(layout.subtype, MFVideoFormat_RGB32)) {
        if (abs_stride < cw * 4) {
            return false;
        }
        const size_t min_bytes = static_cast<size_t>(abs_stride) * static_cast<size_t>(ch);
        if (lock.has_cur_len() && lock.cur_len() < min_bytes) {
            return false;
        }
        if (stride > 0) {
            const uint8_t* src = lock.data() +
                static_cast<size_t>(cy) * static_cast<size_t>(stride) +
                static_cast<size_t>(cx) * 4u;
            bgra_to_i420_strided(
                src, stride, vw, vh,
                out_i420.y(), out_i420.y_stride(),
                out_i420.u(), out_i420.u_stride(),
                out_i420.v(), out_i420.v_stride());
            return true;
        }

        // Flip bottom-up RGB32 buffers into a contiguous top-down scratch buffer.
        const int dst_stride = vw * 4;
        scratch.resize(static_cast<size_t>(dst_stride) * static_cast<size_t>(vh));
        for (int r = 0; r < vh; ++r) {
            const int src_row = cy + r;
            const uint8_t* row_ptr = nullptr;
            if (lock.is_2d()) {
                row_ptr = lock.data() + static_cast<ptrdiff_t>(src_row) * static_cast<ptrdiff_t>(stride);
            } else {
                const int mem_row = ch - 1 - src_row;
                row_ptr = lock.data() + static_cast<size_t>(mem_row) * static_cast<size_t>(abs_stride);
            }
            std::memcpy(
                scratch.data() + static_cast<size_t>(r) * static_cast<size_t>(dst_stride),
                row_ptr + static_cast<size_t>(cx) * 4u,
                static_cast<size_t>(dst_stride));
        }
        bgra_to_i420_strided(
            scratch.data(), dst_stride, vw, vh,
            out_i420.y(), out_i420.y_stride(),
            out_i420.u(), out_i420.u_stride(),
            out_i420.v(), out_i420.v_stride());
        return true;
    }

    return false;
}

void i420_to_nv12(const I420Buffer& src, uint8_t* dst, int dst_y_stride, int dst_uv_stride) {
    const int w = src.width;
    const int h = src.height;
    const int cw = src.chroma_width();
    const int ch = src.chroma_height();
    const uint8_t* sy = src.y();
    const uint8_t* su = src.u();
    const uint8_t* sv = src.v();

    for (int r = 0; r < h; ++r) {
        std::memcpy(
            dst + static_cast<size_t>(r) * static_cast<size_t>(dst_y_stride),
            sy + static_cast<size_t>(r) * static_cast<size_t>(src.y_stride()),
            static_cast<size_t>(w));
    }

    uint8_t* dst_uv = dst + static_cast<size_t>(dst_y_stride) * static_cast<size_t>(h);
    for (int cy = 0; cy < ch; ++cy) {
        const uint8_t* u_row = su + static_cast<size_t>(cy) * static_cast<size_t>(src.u_stride());
        const uint8_t* v_row = sv + static_cast<size_t>(cy) * static_cast<size_t>(src.v_stride());
        uint8_t* uv_row = dst_uv + static_cast<size_t>(cy) * static_cast<size_t>(dst_uv_stride);
        for (int cx = 0; cx < cw; ++cx) {
            uv_row[static_cast<size_t>(cx) * 2u] = u_row[cx];
            uv_row[static_cast<size_t>(cx) * 2u + 1u] = v_row[cx];
        }
    }
}

bool scan_annexb_is_idr(const uint8_t* data, size_t len) noexcept {
    if (data == nullptr || len < 4) {
        return false;
    }
    size_t i = 0;
    while (i + 3 <= len) {
        if (data[i] == 0x00 && data[i + 1] == 0x00) {
            size_t sc_len = 0;
            if (data[i + 2] == 0x01) {
                sc_len = 3;
            } else if (data[i + 2] == 0x00 && i + 3 < len && data[i + 3] == 0x01) {
                sc_len = 4;
            }
            if (sc_len > 0) {
                const size_t nal_pos = i + sc_len;
                if (nal_pos < len && (data[nal_pos] & 0x1Fu) == 5u) {
                    return true;
                }
                i = nal_pos;
                continue;
            }
        }
        ++i;
    }
    return false;
}

bool annexb_has_vcl(const uint8_t* data, size_t len) noexcept {
    if (data == nullptr || len < 4) {
        return false;
    }
    size_t i = 0;
    while (i + 3 <= len) {
        if (data[i] == 0x00 && data[i + 1] == 0x00) {
            size_t sc_len = 0;
            if (data[i + 2] == 0x01) {
                sc_len = 3;
            } else if (data[i + 2] == 0x00 && i + 3 < len && data[i + 3] == 0x01) {
                sc_len = 4;
            }
            if (sc_len > 0) {
                const size_t nal_pos = i + sc_len;
                if (nal_pos < len) {
                    const uint8_t nt = data[nal_pos] & 0x1Fu;
                    if (nt == 1u || nt == 5u) {
                        return true;
                    }
                }
                i = nal_pos;
                continue;
            }
        }
        ++i;
    }
    return false;
}

struct CaptureSharedState {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<I420Buffer> queue;
    IMFSourceReader* reader = nullptr;
    FrameLayout layout{};
    int target_w = 320;
    int target_h = 240;
    bool shutting_down = false;
    std::string fatal_error;
};

class MfSourceReaderCallback final : public IMFSourceReaderCallback {
public:
    explicit MfSourceReaderCallback(std::shared_ptr<CaptureSharedState> state)
        : state_(std::move(state)) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, kIidIUnknown) || IsEqualIID(riid, kIidIMFSourceReaderCallback)) {
            *ppv = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG next = static_cast<ULONG>(ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (next == 0) {
            delete this;
        }
        return next;
    }

    STDMETHODIMP OnReadSample(HRESULT hrStatus,
                              DWORD /*dwStreamIndex*/,
                              DWORD dwStreamFlags,
                              LONGLONG /*llTimestamp*/,
                              IMFSample* pSample) override {
        if (!state_) {
            return S_OK;
        }

        ComPtr<IMFSourceReader> reader_ref;
        FrameLayout layout_copy{};
        int target_w = 0;
        int target_h = 0;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->shutting_down || state_->reader == nullptr) {
                return S_OK;
            }
            if (FAILED(hrStatus)) {
                state_->fatal_error = format_hresult("Media Foundation ReadSample callback failed", hrStatus);
                state_->cv.notify_all();
                return S_OK;
            }
            if ((dwStreamFlags & MF_SOURCE_READERF_ERROR) != 0) {
                state_->fatal_error = "Media Foundation camera reported stream error";
                state_->cv.notify_all();
                return S_OK;
            }
            if ((dwStreamFlags & MF_SOURCE_READERF_ENDOFSTREAM) != 0) {
                state_->fatal_error = "Media Foundation camera reached end of stream";
                state_->cv.notify_all();
                return S_OK;
            }
            reader_ref.copy_from(state_->reader);
            layout_copy = state_->layout;
            target_w = state_->target_w;
            target_h = state_->target_h;
        }

        if ((dwStreamFlags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0 && reader_ref) {
            ComPtr<IMFMediaType> updated_mt;
            if (SUCCEEDED(reader_ref->GetCurrentMediaType(
                    static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                    updated_mt.put())) &&
                updated_mt) {
                FrameLayout next_layout{};
                if (read_frame_layout(updated_mt.get(), next_layout)) {
                    layout_copy = next_layout;
                    std::lock_guard<std::mutex> lock(state_->mutex);
                    state_->layout = next_layout;
                }
            }
        }

        if (pSample != nullptr) {
            I420Buffer raw_i420;
            if (convert_sample_to_i420(pSample, layout_copy, scratch_, raw_i420) && raw_i420.valid()) {
                I420Buffer scaled;
                if (raw_i420.width == target_w && raw_i420.height == target_h) {
                    scaled = std::move(raw_i420);
                } else if (scaled.allocate(target_w, target_h)) {
                    scale_letterbox_i420(
                        raw_i420.y(), raw_i420.y_stride(),
                        raw_i420.u(), raw_i420.u_stride(),
                        raw_i420.v(), raw_i420.v_stride(),
                        raw_i420.width, raw_i420.height,
                        scaled.y(), scaled.y_stride(),
                        scaled.u(), scaled.u_stride(),
                        scaled.v(), scaled.v_stride(),
                        target_w, target_h);
                }
                if (scaled.valid()) {
                    std::lock_guard<std::mutex> lock(state_->mutex);
                    if (!state_->shutting_down) {
                        while (state_->queue.size() >= 2) {
                            state_->queue.pop_front();
                        }
                        state_->queue.push_back(std::move(scaled));
                        state_->cv.notify_one();
                    }
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->shutting_down || state_->reader == nullptr) {
                return S_OK;
            }
        }
        const HRESULT hr_next = reader_ref->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            0, nullptr, nullptr, nullptr, nullptr);
        if (FAILED(hr_next)) {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (!state_->shutting_down) {
                state_->fatal_error = format_hresult("Media Foundation ReadSample enqueue failed", hr_next);
                state_->cv.notify_all();
            }
        }
        return S_OK;
    }

    STDMETHODIMP OnFlush(DWORD /*dwStreamIndex*/) override { return S_OK; }

    STDMETHODIMP OnEvent(DWORD /*dwStreamIndex*/, IMFMediaEvent* /*pEvent*/) override {
        return S_OK;
    }

private:
    ~MfSourceReaderCallback() = default;

    std::atomic<LONG> ref_count_{1};
    std::shared_ptr<CaptureSharedState> state_;
    std::vector<uint8_t> scratch_;
};

struct EnumeratedDevice {
    std::string id;
    std::string name;
    bool filtered = false;
};

bool enumerate_raw_devices(std::vector<EnumeratedDevice>& out_devices,
                           ActivateListGuard* out_activates) {
    out_devices.clear();
    ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(attrs.put(), 1)) || !attrs) {
        return false;
    }
    if (FAILED(attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                              MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) {
        return false;
    }

    ActivateListGuard local_activates;
    ActivateListGuard* list = out_activates != nullptr ? out_activates : &local_activates;
    const HRESULT hr = MFEnumDeviceSources(attrs.get(), list->put_array(), list->put_count());
    if (FAILED(hr)) {
        return false;
    }

    out_devices.reserve(list->count());
    for (UINT32 i = 0; i < list->count(); ++i) {
        IMFActivate* act = (*list)[i];
        std::string name = get_allocated_string_attr(act, MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
        std::string symlink =
            get_allocated_string_attr(act, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK);
        if (name.empty()) {
            name = symlink;
        }
        if (symlink.empty()) {
            symlink = name;
        }
        EnumeratedDevice dev;
        dev.id = std::move(symlink);
        dev.name = std::move(name);
        dev.filtered = is_filtered_camera_name(dev.name);
        out_devices.push_back(std::move(dev));
    }
    return true;
}

class MfCameraCapture final : public ICameraCapture {
public:
    ~MfCameraCapture() override { close(); }

    bool open(const CaptureConfig& cfg, std::string& err) override {
        close();
        if (!com_mf_.ok()) {
            err = format_hresult("Media Foundation initialization failed", com_mf_.last_hr());
            return false;
        }
        if (cfg.width <= 0 || cfg.height <= 0) {
            err = "invalid capture dimensions";
            return false;
        }

        std::vector<EnumeratedDevice> devices;
        ActivateListGuard activates;
        if (!enumerate_raw_devices(devices, &activates) || devices.empty()) {
            err = "no Media Foundation video capture devices found";
            return false;
        }

        constexpr size_t kInvalidIdx = static_cast<size_t>(-1);
        size_t selected_idx = kInvalidIdx;
        if (cfg.device.empty()) {
            for (size_t i = 0; i < devices.size(); ++i) {
                if (!devices[i].filtered && !devices[i].id.empty()) {
                    selected_idx = i;
                    break;
                }
            }
            if (selected_idx == kInvalidIdx) {
                selected_idx = 0;
            }
        } else {
            for (size_t i = 0; i < devices.size(); ++i) {
                if (devices[i].id == cfg.device || devices[i].name == cfg.device) {
                    selected_idx = i;
                    break;
                }
            }
            if (selected_idx == kInvalidIdx) {
                const std::string needle = to_lower_ascii(cfg.device);
                for (size_t i = 0; i < devices.size(); ++i) {
                    if (to_lower_ascii(devices[i].id) == needle ||
                        to_lower_ascii(devices[i].name) == needle) {
                        selected_idx = i;
                        break;
                    }
                }
            }
        }

        if (selected_idx == kInvalidIdx || activates[selected_idx] == nullptr) {
            err = "requested camera device not found: " + cfg.device;
            return false;
        }

        HRESULT hr = activates[selected_idx]->ActivateObject(
            kIidIMFMediaSource, reinterpret_cast<void**>(media_source_.put()));
        if (FAILED(hr) || !media_source_) {
            err = format_hresult("ActivateObject(IMFMediaSource) failed", hr);
            return false;
        }

        state_ = std::make_shared<CaptureSharedState>();
        state_->target_w = cfg.width;
        state_->target_h = cfg.height;

        callback_.attach(new MfSourceReaderCallback(state_));

        ComPtr<IMFAttributes> reader_attrs;
        hr = MFCreateAttributes(reader_attrs.put(), 2);
        if (FAILED(hr) || !reader_attrs) {
            close();
            err = format_hresult("MFCreateAttributes failed", hr);
            return false;
        }
        hr = reader_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        if (FAILED(hr)) {
            close();
            err = format_hresult("SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING) failed", hr);
            return false;
        }
        hr = reader_attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, callback_.get());
        if (FAILED(hr)) {
            close();
            err = format_hresult("SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK) failed", hr);
            return false;
        }

        hr = MFCreateSourceReaderFromMediaSource(
            media_source_.get(), reader_attrs.get(), reader_.put());
        if (FAILED(hr) || !reader_) {
            close();
            err = format_hresult("MFCreateSourceReaderFromMediaSource failed", hr);
            return false;
        }

        if (!configure_reader_media_type(cfg, err)) {
            close();
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->reader = reader_.get();
            state_->shutting_down = false;
        }

        hr = reader_->ReadSample(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
            0, nullptr, nullptr, nullptr, nullptr);
        if (FAILED(hr)) {
            close();
            err = format_hresult("initial ReadSample failed", hr);
            return false;
        }

        return true;
    }

    bool read_frame_i420(I420Buffer& out_scaled_i420, int timeout_ms, std::string& err) override {
        err.clear();
        if (!state_ || !reader_) {
            err = "camera capture is not open";
            return false;
        }

        std::unique_lock<std::mutex> lock(state_->mutex);
        const auto wait_dur = std::chrono::milliseconds(std::max(1, timeout_ms));
        state_->cv.wait_for(lock, wait_dur, [this]() {
            return state_->shutting_down || !state_->fatal_error.empty() || !state_->queue.empty();
        });

        if (!state_->fatal_error.empty()) {
            err = state_->fatal_error;
            return false;
        }
        if (state_->shutting_down) {
            err = "camera capture stopped";
            return false;
        }
        if (state_->queue.empty()) {
            return false;
        }

        out_scaled_i420 = std::move(state_->queue.front());
        state_->queue.pop_front();
        return out_scaled_i420.valid();
    }

    std::string backend_name() const override { return "mediafoundation"; }

    void close() override {
        if (state_) {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->shutting_down = true;
            state_->reader = nullptr;
            state_->queue.clear();
            state_->cv.notify_all();
        }
        if (reader_) {
            reader_->Flush(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS));
            reader_.reset();
        }
        if (media_source_) {
            media_source_->Shutdown();
            media_source_.reset();
        }
        callback_.reset();
        state_.reset();
    }

private:
    static int subtype_rank(const GUID& st) noexcept {
        if (IsEqualGUID(st, MFVideoFormat_NV12)) {
            return 4;
        }
        if (IsEqualGUID(st, MFVideoFormat_YUY2)) {
            return 3;
        }
        if (IsEqualGUID(st, MFVideoFormat_RGB32)) {
            return 2;
        }
        if (IsEqualGUID(st, MFVideoFormat_IYUV) || IsEqualGUID(st, kMfVideoFormatI420)) {
            return 3;
        }
        return 1;
    }

    bool configure_reader_media_type(const CaptureConfig& cfg, std::string& err) {
        const DWORD stream_idx = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

        ComPtr<IMFMediaType> best_native;
        int64_t best_score = INT64_MIN;
        UINT32 best_w = 0;
        UINT32 best_h = 0;
        UINT32 best_fps_num = static_cast<UINT32>(std::max(1, cfg.fps));
        UINT32 best_fps_den = 1;

        for (DWORD idx = 0;; ++idx) {
            ComPtr<IMFMediaType> native_mt;
            const HRESULT hr = reader_->GetNativeMediaType(stream_idx, idx, native_mt.put());
            if (FAILED(hr) || !native_mt) {
                break;
            }
            UINT32 w = 0;
            UINT32 h = 0;
            if (FAILED(MFGetAttributeSize(native_mt.get(), MF_MT_FRAME_SIZE, &w, &h)) ||
                w == 0 || h == 0) {
                continue;
            }
            GUID st = GUID_NULL;
            native_mt->GetGUID(MF_MT_SUBTYPE, &st);
            UINT32 fn = 30;
            UINT32 fd = 1;
            MFGetAttributeRatio(native_mt.get(), MF_MT_FRAME_RATE, &fn, &fd);
            const double fps = fd > 0 ? static_cast<double>(fn) / static_cast<double>(fd) : 30.0;

            const bool meets_res =
                static_cast<int>(w) >= cfg.width && static_cast<int>(h) >= cfg.height;
            const int64_t area_diff = std::abs(
                static_cast<int64_t>(w) * static_cast<int64_t>(h) -
                static_cast<int64_t>(cfg.width) * static_cast<int64_t>(cfg.height));
            const int64_t fps_penalty =
                fps + 0.5 >= static_cast<double>(cfg.fps) ? 0 : 10000000LL;
            const int64_t score = (meets_res ? 1000000000LL : 0LL) +
                                  static_cast<int64_t>(subtype_rank(st)) * 1000000LL -
                                  area_diff - fps_penalty;
            if (score > best_score) {
                best_score = score;
                best_native = native_mt;
                best_w = w;
                best_h = h;
                best_fps_num = fn;
                best_fps_den = fd > 0 ? fd : 1;
            }
        }

        if (best_native) {
            reader_->SetCurrentMediaType(stream_idx, nullptr, best_native.get());
        }

        const GUID preferred_subtypes[] = {
            MFVideoFormat_NV12,
            MFVideoFormat_YUY2,
            MFVideoFormat_RGB32,
        };

        auto is_supported_current = [&](FrameLayout& layout_out) -> bool {
            ComPtr<IMFMediaType> cur;
            if (FAILED(reader_->GetCurrentMediaType(stream_idx, cur.put())) || !cur) {
                return false;
            }
            if (!read_frame_layout(cur.get(), layout_out)) {
                return false;
            }
            return IsEqualGUID(layout_out.subtype, MFVideoFormat_NV12) ||
                   IsEqualGUID(layout_out.subtype, MFVideoFormat_YUY2) ||
                   IsEqualGUID(layout_out.subtype, MFVideoFormat_RGB32) ||
                   IsEqualGUID(layout_out.subtype, MFVideoFormat_IYUV) ||
                   IsEqualGUID(layout_out.subtype, kMfVideoFormatI420);
        };

        FrameLayout actual_layout{};
        bool configured = is_supported_current(actual_layout);
        if (!configured) {
            for (const GUID& target_sub : preferred_subtypes) {
                ComPtr<IMFMediaType> req;
                if (FAILED(MFCreateMediaType(req.put())) || !req) {
                    continue;
                }
                req->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                req->SetGUID(MF_MT_SUBTYPE, target_sub);
                if (best_w > 0 && best_h > 0) {
                    MFSetAttributeSize(req.get(), MF_MT_FRAME_SIZE, best_w, best_h);
                    MFSetAttributeRatio(req.get(), MF_MT_FRAME_RATE, best_fps_num, best_fps_den);
                }
                if (SUCCEEDED(reader_->SetCurrentMediaType(stream_idx, nullptr, req.get())) &&
                    is_supported_current(actual_layout)) {
                    configured = true;
                    break;
                }

                ComPtr<IMFMediaType> minimal;
                if (SUCCEEDED(MFCreateMediaType(minimal.put())) && minimal) {
                    minimal->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    minimal->SetGUID(MF_MT_SUBTYPE, target_sub);
                    if (SUCCEEDED(reader_->SetCurrentMediaType(stream_idx, nullptr, minimal.get())) &&
                        is_supported_current(actual_layout)) {
                        configured = true;
                        break;
                    }
                }
            }
        }

        if (!configured) {
            err = "failed to negotiate NV12, YUY2, or RGB32 media type on camera source reader";
            return false;
        }

        state_->layout = actual_layout;
        return true;
    }

    ComMfGuard com_mf_;
    std::shared_ptr<CaptureSharedState> state_;
    ComPtr<IMFMediaSource> media_source_;
    ComPtr<MfSourceReaderCallback> callback_;
    ComPtr<IMFSourceReader> reader_;
};

struct AsyncMftState {
    std::mutex mutex;
    std::condition_variable cv;
    IMFMediaEventGenerator* event_gen = nullptr;
    int pending_input = 0;
    int pending_output = 0;
    bool drain_complete = false;
    bool shutting_down = false;
    HRESULT stream_error = S_OK;
};

class MfTransformEventListener final : public IMFAsyncCallback {
public:
    explicit MfTransformEventListener(std::shared_ptr<AsyncMftState> state)
        : state_(std::move(state)) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, kIidIUnknown) || IsEqualIID(riid, kIidIMFAsyncCallback)) {
            *ppv = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG next = static_cast<ULONG>(ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (next == 0) {
            delete this;
        }
        return next;
    }

    STDMETHODIMP GetParameters(DWORD* /*pdwFlags*/, DWORD* /*pdwQueue*/) override {
        return E_NOTIMPL;
    }

    STDMETHODIMP Invoke(IMFAsyncResult* pAsyncResult) override {
        if (!state_ || pAsyncResult == nullptr) {
            return S_OK;
        }
        ComPtr<IMFMediaEventGenerator> gen;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->shutting_down || state_->event_gen == nullptr) {
                return S_OK;
            }
            gen.copy_from(state_->event_gen);
        }

        ComPtr<IMFMediaEvent> ev;
        const HRESULT hr_end = gen->EndGetEvent(pAsyncResult, ev.put());
        if (FAILED(hr_end) || !ev) {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (!state_->shutting_down) {
                state_->stream_error = FAILED(hr_end) ? hr_end : E_FAIL;
                state_->cv.notify_all();
            }
            return S_OK;
        }

        MediaEventType met = MEUnknown;
        ev->GetType(&met);
        HRESULT ev_status = S_OK;
        ev->GetStatus(&ev_status);

        bool should_rearm = false;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->shutting_down) {
                return S_OK;
            }
            if (FAILED(ev_status)) {
                state_->stream_error = ev_status;
            } else if (met == METransformNeedInput) {
                ++state_->pending_input;
            } else if (met == METransformHaveOutput) {
                ++state_->pending_output;
            } else if (met == METransformDrainComplete) {
                state_->drain_complete = true;
            }
            state_->cv.notify_all();
            should_rearm = !state_->shutting_down && state_->event_gen != nullptr;
        }

        if (should_rearm) {
            const HRESULT hr_begin = gen->BeginGetEvent(this, nullptr);
            if (FAILED(hr_begin)) {
                std::lock_guard<std::mutex> lock(state_->mutex);
                if (!state_->shutting_down) {
                    state_->stream_error = hr_begin;
                    state_->cv.notify_all();
                }
            }
        }
        return S_OK;
    }

private:
    ~MfTransformEventListener() = default;

    std::atomic<LONG> ref_count_{1};
    std::shared_ptr<AsyncMftState> state_;
};

void set_codec_uint32(ICodecAPI* api, const GUID& key, UINT32 value) {
    if (api == nullptr) {
        return;
    }
    VARIANT var{};
    var.vt = VT_UI4;
    var.ulVal = value;
    api->SetValue(&key, &var);
}

void set_codec_bool(ICodecAPI* api, const GUID& key, bool value) {
    if (api == nullptr) {
        return;
    }
    VARIANT var{};
    var.vt = VT_BOOL;
    var.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    if (FAILED(api->SetValue(&key, &var))) {
        VARIANT uvar{};
        uvar.vt = VT_UI4;
        uvar.ulVal = value ? 1u : 0u;
        api->SetValue(&key, &uvar);
    }
}

bool query_stream_ids(IMFTransform* mft, DWORD& in_id, DWORD& out_id) {
    in_id = 0;
    out_id = 0;
    const HRESULT hr = mft->GetStreamIDs(1, &in_id, 1, &out_id);
    if (hr == E_NOTIMPL) {
        in_id = 0;
        out_id = 0;
        return true;
    }
    return SUCCEEDED(hr);
}

bool unlock_if_async_mft(IMFTransform* mft, bool& out_is_async) {
    out_is_async = false;
    ComPtr<IMFAttributes> attrs;
    if (FAILED(mft->GetAttributes(attrs.put())) || !attrs) {
        return true;
    }
    UINT32 async_flag = 0;
    if (SUCCEEDED(attrs->GetUINT32(kMfTransformAsync, &async_flag)) && async_flag != 0) {
        out_is_async = true;
        if (FAILED(attrs->SetUINT32(kMfTransformAsyncUnlock, 1))) {
            return false;
        }
    }
    return true;
}

class MfH264Encoder final : public IH264Encoder {
public:
    explicit MfH264Encoder(bool prefer_hw) : prefer_hw_(prefer_hw) {}
    ~MfH264Encoder() override { shutdown(); }

    bool init(int width, int height, int fps, int bitrate, std::string& err) override {
        shutdown();
        if (!com_mf_.ok()) {
            err = format_hresult("Media Foundation initialization failed", com_mf_.last_hr());
            return false;
        }
        if (width < 16 || height < 16 || (width % 2) != 0 || (height % 2) != 0 ||
            fps < 1 || bitrate < 1000) {
            err = "invalid encoder configuration (requires even dimensions >= 16, fps >= 1, bitrate >= 1000)";
            return false;
        }

        width_ = width;
        height_ = height;
        fps_ = fps;
        bitrate_ = bitrate;
        frame_duration_100ns_ = 10000000LL / static_cast<LONGLONG>(fps);

        if (prefer_hw_) {
            MFT_REGISTER_TYPE_INFO out_info{};
            out_info.guidMajorType = MFMediaType_Video;
            out_info.guidSubtype = MFVideoFormat_H264;

            ActivateListGuard hw_list;
            if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                    kMftEnumHardware | kMftEnumSortAndFilter,
                                    nullptr, &out_info,
                                    hw_list.put_array(), hw_list.put_count()))) {
                for (UINT32 i = 0; i < hw_list.count(); ++i) {
                    IMFActivate* act = hw_list[i];
                    if (act == nullptr) {
                        continue;
                    }
                    std::string label = get_allocated_string_attr(act, kMftFriendlyNameAttribute);
                    if (label.empty()) {
                        label = "hw-h264-mft";
                    }
                    ComPtr<IMFTransform> mft;
                    if (SUCCEEDED(act->ActivateObject(kIidIMFTransform,
                                                      reinterpret_cast<void**>(mft.put()))) &&
                        mft) {
                        if (try_setup_encoder(mft, true, label, err)) {
                            return true;
                        }
                    }
                    act->ShutdownObject();
                }
            }
        }

        {
            ComPtr<IMFTransform> sw_mft;
            const HRESULT hr_co = CoCreateInstance(
                kClsidCMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                kIidIMFTransform, reinterpret_cast<void**>(sw_mft.put()));
            if (SUCCEEDED(hr_co) && sw_mft) {
                if (try_setup_encoder(sw_mft, false, "CMSH264EncoderMFT", err)) {
                    return true;
                }
            }
        }

        {
            MFT_REGISTER_TYPE_INFO out_info{};
            out_info.guidMajorType = MFMediaType_Video;
            out_info.guidSubtype = MFVideoFormat_H264;
            ActivateListGuard sw_list;
            if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                                    kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter,
                                    nullptr, &out_info,
                                    sw_list.put_array(), sw_list.put_count()))) {
                for (UINT32 i = 0; i < sw_list.count(); ++i) {
                    IMFActivate* act = sw_list[i];
                    if (act == nullptr) {
                        continue;
                    }
                    std::string label = get_allocated_string_attr(act, kMftFriendlyNameAttribute);
                    if (label.empty()) {
                        label = "sw-h264-mft";
                    }
                    ComPtr<IMFTransform> mft;
                    if (SUCCEEDED(act->ActivateObject(kIidIMFTransform,
                                                      reinterpret_cast<void**>(mft.put()))) &&
                        mft) {
                        if (try_setup_encoder(mft, false, label, err)) {
                            return true;
                        }
                    }
                    act->ShutdownObject();
                }
            }
        }

        if (err.empty()) {
            err = "no compatible Media Foundation H.264 encoder found";
        }
        return false;
    }

    bool encode_i420(const I420Buffer& frame, bool force_idr, EncodedFrame& out,
                     std::string& err) override {
        out.annexb_data.clear();
        out.is_idr = false;
        if (!initialized_ || !transform_) {
            err = "encoder is not initialized";
            return false;
        }
        if (!frame.valid() || frame.width != width_ || frame.height != height_) {
            err = "invalid or mismatched input I420 frame";
            return false;
        }

        const DWORD nv12_size = static_cast<DWORD>(width_) * static_cast<DWORD>(height_) * 3u / 2u;
        ComPtr<IMFSample> in_sample;
        ComPtr<IMFMediaBuffer> in_buf;
        if (!create_sample_with_buffer(nv12_size, 16, in_sample, in_buf)) {
            err = "failed to allocate NV12 input sample";
            return false;
        }

        BYTE* dst_ptr = nullptr;
        DWORD max_len = 0;
        HRESULT hr = in_buf->Lock(&dst_ptr, &max_len, nullptr);
        if (FAILED(hr) || dst_ptr == nullptr || max_len < nv12_size) {
            if (SUCCEEDED(hr)) {
                in_buf->Unlock();
            }
            err = format_hresult("failed to lock NV12 input buffer", hr);
            return false;
        }
        i420_to_nv12(frame, dst_ptr, width_, width_);
        in_buf->Unlock();
        in_buf->SetCurrentLength(nv12_size);

        const LONGLONG pts = static_cast<LONGLONG>(frame_index_) * frame_duration_100ns_;
        ++frame_index_;
        in_sample->SetSampleTime(pts);
        in_sample->SetSampleDuration(frame_duration_100ns_);

        if (is_async_) {
            if (!wait_for_async_input_slot(err)) {
                return false;
            }
            if (force_idr && codec_api_) {
                set_codec_uint32(codec_api_.get(), kCodecApiAVEncVideoForceKeyFrame, 1u);
            }
            hr = transform_->ProcessInput(in_id_, in_sample.get(), 0);
            if (FAILED(hr)) {
                err = format_hresult("async encoder ProcessInput failed", hr);
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(async_state_->mutex);
                if (async_state_->pending_input > 0) {
                    --async_state_->pending_input;
                }
            }
            if (!wait_and_drain_async_outputs(out.annexb_data, err)) {
                return false;
            }
        } else {
            if (force_idr && codec_api_) {
                set_codec_uint32(codec_api_.get(), kCodecApiAVEncVideoForceKeyFrame, 1u);
            }
            hr = transform_->ProcessInput(in_id_, in_sample.get(), 0);
            if (hr == MF_E_NOTACCEPTING) {
                if (!drain_sync_outputs(out.annexb_data, err)) {
                    return false;
                }
                hr = transform_->ProcessInput(in_id_, in_sample.get(), 0);
            }
            if (FAILED(hr)) {
                err = format_hresult("sync encoder ProcessInput failed", hr);
                return false;
            }
            if (!drain_sync_outputs(out.annexb_data, err)) {
                return false;
            }
        }

        out.is_idr = scan_annexb_is_idr(out.annexb_data.data(), out.annexb_data.size());
        return true;
    }

    std::string backend_name() const override {
        return is_hw_ ? "mediafoundation-hw" : "mediafoundation-sw";
    }

    bool is_hardware() const override { return is_hw_; }

private:
    void shutdown() noexcept {
        initialized_ = false;
        if (async_state_) {
            std::lock_guard<std::mutex> lock(async_state_->mutex);
            async_state_->shutting_down = true;
            async_state_->event_gen = nullptr;
            async_state_->cv.notify_all();
        }
        if (transform_) {
            transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        }
        event_gen_.reset();
        event_listener_.reset();
        async_state_.reset();
        codec_api_.reset();
        transform_.reset();
    }

    void apply_encoder_codec_settings() {
        if (!codec_api_) {
            return;
        }
        set_codec_uint32(codec_api_.get(), kCodecApiAVEncCommonRateControlMode, kRateControlCbr);
        set_codec_uint32(codec_api_.get(), kCodecApiAVEncCommonMeanBitRate,
                         static_cast<UINT32>(bitrate_));
        set_codec_uint32(codec_api_.get(), kCodecApiAVEncMPVGOPSize, static_cast<UINT32>(fps_));
        set_codec_bool(codec_api_.get(), kCodecApiAVEncCommonLowLatency, true);
        set_codec_bool(codec_api_.get(), kCodecApiAVLowLatencyMode, true);
    }

    bool configure_output_type(IMFTransform* mft) {
        ComPtr<IMFMediaType> out_mt;
        if (FAILED(MFCreateMediaType(out_mt.put())) || !out_mt) {
            return false;
        }
        out_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out_mt->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate_));
        out_mt->SetUINT32(MF_MT_MPEG2_PROFILE, kH264ProfileBase);
        MFSetAttributeSize(out_mt.get(), MF_MT_FRAME_SIZE,
                           static_cast<UINT32>(width_), static_cast<UINT32>(height_));
        MFSetAttributeRatio(out_mt.get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps_), 1);
        out_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeRatio(out_mt.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        if (SUCCEEDED(mft->SetOutputType(out_id_, out_mt.get(), 0))) {
            return true;
        }
        return false;
    }

    bool configure_input_type(IMFTransform* mft) {
        ComPtr<IMFMediaType> in_mt;
        if (SUCCEEDED(MFCreateMediaType(in_mt.put())) && in_mt) {
            in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            MFSetAttributeSize(in_mt.get(), MF_MT_FRAME_SIZE,
                               static_cast<UINT32>(width_), static_cast<UINT32>(height_));
            MFSetAttributeRatio(in_mt.get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps_), 1);
            in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeRatio(in_mt.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            in_mt->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(width_));
            if (SUCCEEDED(mft->SetInputType(in_id_, in_mt.get(), 0))) {
                return true;
            }
        }

        for (DWORD idx = 0;; ++idx) {
            ComPtr<IMFMediaType> avail;
            if (FAILED(mft->GetInputAvailableType(in_id_, idx, avail.put())) || !avail) {
                break;
            }
            GUID st = GUID_NULL;
            avail->GetGUID(MF_MT_SUBTYPE, &st);
            if (!IsEqualGUID(st, MFVideoFormat_NV12)) {
                continue;
            }
            MFSetAttributeSize(avail.get(), MF_MT_FRAME_SIZE,
                               static_cast<UINT32>(width_), static_cast<UINT32>(height_));
            MFSetAttributeRatio(avail.get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps_), 1);
            avail->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeRatio(avail.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (SUCCEEDED(mft->SetInputType(in_id_, avail.get(), 0))) {
                return true;
            }
        }
        return false;
    }

    bool try_setup_encoder(ComPtr<IMFTransform>& mft, bool hw, const std::string& label,
                           std::string& err) {
        bool async_mode = false;
        if (!unlock_if_async_mft(mft.get(), async_mode)) {
            err = "failed to unlock async encoder MFT";
            return false;
        }
        if (!query_stream_ids(mft.get(), in_id_, out_id_)) {
            err = "GetStreamIDs failed on encoder MFT";
            return false;
        }

        ComPtr<ICodecAPI> api;
        mft->QueryInterface(kIidICodecAPI, reinterpret_cast<void**>(api.put()));
        codec_api_ = api;
        apply_encoder_codec_settings();

        if (!configure_output_type(mft.get())) {
            codec_api_.reset();
            err = "SetOutputType(H264 Constrained Baseline) failed on " + label;
            return false;
        }
        if (!configure_input_type(mft.get())) {
            codec_api_.reset();
            err = "SetInputType(NV12) failed on " + label;
            return false;
        }
        apply_encoder_codec_settings();

        if (FAILED(mft->GetOutputStreamInfo(out_id_, &out_info_))) {
            codec_api_.reset();
            err = "GetOutputStreamInfo failed on " + label;
            return false;
        }

        if (async_mode) {
            ComPtr<IMFMediaEventGenerator> gen;
            if (FAILED(mft->QueryInterface(kIidIMFMediaEventGenerator,
                                           reinterpret_cast<void**>(gen.put()))) ||
                !gen) {
                codec_api_.reset();
                err = "async encoder missing IMFMediaEventGenerator: " + label;
                return false;
            }
            auto state = std::make_shared<AsyncMftState>();
            state->event_gen = gen.get();
            ComPtr<MfTransformEventListener> listener(new MfTransformEventListener(state));
            const HRESULT hr_begin = gen->BeginGetEvent(listener.get(), nullptr);
            if (FAILED(hr_begin)) {
                codec_api_.reset();
                err = format_hresult("BeginGetEvent failed on encoder", hr_begin);
                return false;
            }
            async_state_ = std::move(state);
            event_gen_ = std::move(gen);
            event_listener_ = std::move(listener);
        }

        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        const HRESULT hr_start = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        if (FAILED(hr_start) && hr_start != E_NOTIMPL) {
            shutdown();
            err = format_hresult("MFT_MESSAGE_NOTIFY_START_OF_STREAM failed", hr_start);
            return false;
        }

        transform_ = mft;
        is_hw_ = hw;
        is_async_ = async_mode;
        frame_index_ = 0;
        initialized_ = true;

        std::fprintf(stderr,
                     "ctdozlite-media-helper: Windows H.264 encoder='%s' hw=%s async=%s %dx%d@%dfps %dbps\n",
                     label.c_str(),
                     is_hw_ ? "true" : "false",
                     is_async_ ? "true" : "false",
                     width_, height_, fps_, bitrate_);
        return true;
    }

    bool pull_one_output_sample(std::vector<uint8_t>& out_annexb, bool& got_sample,
                                bool& has_more, std::string& err) {
        got_sample = false;
        has_more = false;
        const bool mft_provides =
            (out_info_.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

        ComPtr<IMFSample> client_sample;
        ComPtr<IMFMediaBuffer> client_buf;
        if (!mft_provides) {
            const DWORD fallback_sz = static_cast<DWORD>(
                std::max<size_t>(65536u, static_cast<size_t>(width_) * static_cast<size_t>(height_) * 2u));
            const DWORD alloc_sz = out_info_.cbSize > 0 ? out_info_.cbSize : fallback_sz;
            if (!create_sample_with_buffer(alloc_sz, out_info_.cbAlignment, client_sample, client_buf)) {
                err = "failed to allocate encoder output sample";
                return false;
            }
        }

        MFT_OUTPUT_DATA_BUFFER out_buf{};
        out_buf.dwStreamID = out_id_;
        out_buf.pSample = mft_provides ? nullptr : client_sample.get();
        DWORD status = 0;
        const HRESULT hr = transform_->ProcessOutput(0, 1, &out_buf, &status);

        ComPtr<IMFCollection> events_guard;
        if (out_buf.pEvents != nullptr) {
            events_guard.attach(out_buf.pEvents);
            out_buf.pEvents = nullptr;
        }

        ComPtr<IMFSample> owned_mft_sample;
        if (mft_provides && out_buf.pSample != nullptr) {
            owned_mft_sample.attach(out_buf.pSample);
        } else if (!mft_provides && out_buf.pSample != nullptr &&
                   out_buf.pSample != client_sample.get()) {
            owned_mft_sample.attach(out_buf.pSample);
        }

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return true;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (!configure_output_type(transform_.get())) {
                ComPtr<IMFMediaType> avail;
                if (SUCCEEDED(transform_->GetOutputAvailableType(out_id_, 0, avail.put())) &&
                    avail) {
                    transform_->SetOutputType(out_id_, avail.get(), 0);
                }
            }
            transform_->GetOutputStreamInfo(out_id_, &out_info_);
            has_more = true;
            return true;
        }
        if (FAILED(hr)) {
            err = format_hresult("encoder ProcessOutput failed", hr);
            return false;
        }

        IMFSample* active_sample =
            owned_mft_sample ? owned_mft_sample.get() : client_sample.get();
        if (active_sample != nullptr) {
            ComPtr<IMFMediaBuffer> contig;
            if (SUCCEEDED(active_sample->ConvertToContiguousBuffer(contig.put())) && contig) {
                BYTE* ptr = nullptr;
                DWORD cur_len = 0;
                if (SUCCEEDED(contig->Lock(&ptr, nullptr, &cur_len)) && ptr != nullptr &&
                    cur_len > 0) {
                    out_annexb.insert(out_annexb.end(), ptr, ptr + cur_len);
                    got_sample = true;
                }
                if (ptr != nullptr) {
                    contig->Unlock();
                }
            }
        }

        if ((status & MFT_PROCESS_OUTPUT_STATUS_NEW_STREAMS) != 0) {
            query_stream_ids(transform_.get(), in_id_, out_id_);
            transform_->GetOutputStreamInfo(out_id_, &out_info_);
        }
        has_more = (out_buf.dwStatus & MFT_OUTPUT_DATA_BUFFER_INCOMPLETE) != 0;
        return true;
    }

    bool drain_sync_outputs(std::vector<uint8_t>& out_annexb, std::string& err) {
        for (int iter = 0; iter < 16; ++iter) {
            bool got_sample = false;
            bool has_more = false;
            if (!pull_one_output_sample(out_annexb, got_sample, has_more, err)) {
                return false;
            }
            if (!got_sample && !has_more) {
                break;
            }
        }
        return true;
    }

    bool wait_for_async_input_slot(std::string& err) {
        for (;;) {
            int avail_out = 0;
            {
                std::unique_lock<std::mutex> lock(async_state_->mutex);
                async_state_->cv.wait_for(lock, std::chrono::milliseconds(2000), [this]() {
                    return async_state_->shutting_down ||
                           FAILED(async_state_->stream_error) ||
                           async_state_->pending_input > 0 ||
                           async_state_->pending_output > 0;
                });
                if (async_state_->shutting_down) {
                    err = "async encoder shut down";
                    return false;
                }
                if (FAILED(async_state_->stream_error)) {
                    err = format_hresult("async encoder event error", async_state_->stream_error);
                    return false;
                }
                if (async_state_->pending_input > 0) {
                    return true;
                }
                avail_out = async_state_->pending_output;
                if (avail_out == 0) {
                    err = "timed out waiting for async encoder METransformNeedInput";
                    return false;
                }
            }
            std::vector<uint8_t> discarded;
            if (!drain_async_pending_outputs(discarded, err)) {
                return false;
            }
        }
    }

    bool drain_async_pending_outputs(std::vector<uint8_t>& out_annexb, std::string& err) {
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(async_state_->mutex);
                if (async_state_->pending_output <= 0) {
                    break;
                }
                --async_state_->pending_output;
            }
            bool got_sample = false;
            bool has_more = false;
            if (!pull_one_output_sample(out_annexb, got_sample, has_more, err)) {
                return false;
            }
            while (has_more) {
                if (!pull_one_output_sample(out_annexb, got_sample, has_more, err)) {
                    return false;
                }
            }
        }
        return true;
    }

    bool wait_and_drain_async_outputs(std::vector<uint8_t>& out_annexb, std::string& err) {
        {
            std::unique_lock<std::mutex> lock(async_state_->mutex);
            async_state_->cv.wait_for(lock, std::chrono::milliseconds(150), [this]() {
                return async_state_->shutting_down ||
                       FAILED(async_state_->stream_error) ||
                       async_state_->pending_output > 0;
            });
            if (async_state_->shutting_down) {
                err = "async encoder shut down";
                return false;
            }
            if (FAILED(async_state_->stream_error)) {
                err = format_hresult("async encoder event error", async_state_->stream_error);
                return false;
            }
        }
        return drain_async_pending_outputs(out_annexb, err);
    }

    ComMfGuard com_mf_;
    bool prefer_hw_ = true;
    bool initialized_ = false;
    bool is_hw_ = false;
    bool is_async_ = false;
    int width_ = 0;
    int height_ = 0;
    int fps_ = 15;
    int bitrate_ = 260000;
    LONGLONG frame_duration_100ns_ = 666666;
    uint64_t frame_index_ = 0;
    DWORD in_id_ = 0;
    DWORD out_id_ = 0;
    MFT_OUTPUT_STREAM_INFO out_info_{};
    ComPtr<IMFTransform> transform_;
    ComPtr<ICodecAPI> codec_api_;
    std::shared_ptr<AsyncMftState> async_state_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<MfTransformEventListener> event_listener_;
};

class MfH264Decoder final : public IH264Decoder {
public:
    explicit MfH264Decoder(bool prefer_hw) : prefer_hw_(prefer_hw) {}
    ~MfH264Decoder() override { shutdown(); }

    bool init(std::string& err) override {
        shutdown();
        if (!com_mf_.ok()) {
            err = format_hresult("Media Foundation initialization failed", com_mf_.last_hr());
            return false;
        }

        if (prefer_hw_) {
            MFT_REGISTER_TYPE_INFO in_info{};
            in_info.guidMajorType = MFMediaType_Video;
            in_info.guidSubtype = MFVideoFormat_H264;
            ActivateListGuard hw_list;
            if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                                    kMftEnumHardware | kMftEnumSortAndFilter,
                                    &in_info, nullptr,
                                    hw_list.put_array(), hw_list.put_count()))) {
                for (UINT32 i = 0; i < hw_list.count(); ++i) {
                    IMFActivate* act = hw_list[i];
                    if (act == nullptr) {
                        continue;
                    }
                    std::string label = get_allocated_string_attr(act, kMftFriendlyNameAttribute);
                    if (label.empty()) {
                        label = "hw-h264-decoder";
                    }
                    ComPtr<IMFTransform> mft;
                    if (SUCCEEDED(act->ActivateObject(kIidIMFTransform,
                                                      reinterpret_cast<void**>(mft.put()))) &&
                        mft) {
                        if (try_setup_decoder(mft, true, label, err)) {
                            return true;
                        }
                    }
                    act->ShutdownObject();
                }
            }
        }

        {
            ComPtr<IMFTransform> sw_mft;
            const HRESULT hr_co = CoCreateInstance(
                kClsidCMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER,
                kIidIMFTransform, reinterpret_cast<void**>(sw_mft.put()));
            if (SUCCEEDED(hr_co) && sw_mft) {
                if (try_setup_decoder(sw_mft, false, "CMSH264DecoderMFT", err)) {
                    return true;
                }
            }
        }

        {
            MFT_REGISTER_TYPE_INFO in_info{};
            in_info.guidMajorType = MFMediaType_Video;
            in_info.guidSubtype = MFVideoFormat_H264;
            ActivateListGuard sw_list;
            if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                                    kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter,
                                    &in_info, nullptr,
                                    sw_list.put_array(), sw_list.put_count()))) {
                for (UINT32 i = 0; i < sw_list.count(); ++i) {
                    IMFActivate* act = sw_list[i];
                    if (act == nullptr) {
                        continue;
                    }
                    std::string label = get_allocated_string_attr(act, kMftFriendlyNameAttribute);
                    if (label.empty()) {
                        label = "sw-h264-decoder";
                    }
                    ComPtr<IMFTransform> mft;
                    if (SUCCEEDED(act->ActivateObject(kIidIMFTransform,
                                                      reinterpret_cast<void**>(mft.put()))) &&
                        mft) {
                        if (try_setup_decoder(mft, false, label, err)) {
                            return true;
                        }
                    }
                    act->ShutdownObject();
                }
            }
        }

        if (err.empty()) {
            err = "no compatible Media Foundation H.264 decoder found";
        }
        return false;
    }

    bool decode_annexb(const uint8_t* data, size_t len,
                       int target_w, int target_h,
                       DecodedFrame& out_rgba, bool& got_frame,
                       std::string& err) override {
        got_frame = false;
        out_rgba.width = 0;
        out_rgba.height = 0;
        out_rgba.rgba.clear();

        if (!initialized_ || !transform_) {
            err = "decoder is not initialized";
            return false;
        }
        if (data == nullptr || len == 0 || target_w <= 0 || target_h <= 0) {
            err = "invalid decode_annexb arguments";
            return false;
        }

        if (draining_) {
            transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
            if (async_state_) {
                std::lock_guard<std::mutex> lock(async_state_->mutex);
                async_state_->drain_complete = false;
            }
            draining_ = false;
        }

        ComPtr<IMFSample> in_sample;
        ComPtr<IMFMediaBuffer> in_buf;
        if (!create_sample_with_buffer(static_cast<DWORD>(len), 16, in_sample, in_buf)) {
            err = "failed to allocate H.264 decoder input sample";
            return false;
        }
        BYTE* dst = nullptr;
        DWORD max_len = 0;
        HRESULT hr = in_buf->Lock(&dst, &max_len, nullptr);
        if (FAILED(hr) || dst == nullptr || max_len < len) {
            if (SUCCEEDED(hr)) {
                in_buf->Unlock();
            }
            err = format_hresult("failed to lock H.264 decoder input buffer", hr);
            return false;
        }
        std::memcpy(dst, data, len);
        in_buf->Unlock();
        in_buf->SetCurrentLength(static_cast<DWORD>(len));

        const LONGLONG pts = static_cast<LONGLONG>(frame_index_) * 333333LL;
        ++frame_index_;
        in_sample->SetSampleTime(pts);
        in_sample->SetSampleDuration(333333LL);

        const bool has_vcl = annexb_has_vcl(data, len);

        if (is_async_) {
            if (!wait_for_async_input_slot(target_w, target_h, out_rgba, got_frame, err)) {
                return false;
            }
            hr = transform_->ProcessInput(in_id_, in_sample.get(), 0);
            if (FAILED(hr)) {
                err = format_hresult("async decoder ProcessInput failed", hr);
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(async_state_->mutex);
                if (async_state_->pending_input > 0) {
                    --async_state_->pending_input;
                }
            }
            if (!got_frame) {
                const int wait_ms = has_vcl ? 80 : 2;
                if (!wait_and_pull_async_frame(wait_ms, target_w, target_h,
                                               out_rgba, got_frame, err)) {
                    return false;
                }
            }
            return true;
        }

        hr = transform_->ProcessInput(in_id_, in_sample.get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            if (!pull_sync_frame(target_w, target_h, out_rgba, got_frame, err)) {
                return false;
            }
            hr = transform_->ProcessInput(in_id_, in_sample.get(), 0);
        }
        if (FAILED(hr)) {
            err = format_hresult("sync decoder ProcessInput failed", hr);
            return false;
        }

        if (!got_frame) {
            return pull_sync_frame(target_w, target_h, out_rgba, got_frame, err);
        }
        return true;
    }

    bool flush(int target_w, int target_h, DecodedFrame& out_rgba,
               bool& got_frame, std::string& err) override {
        got_frame = false;
        out_rgba.width = 0;
        out_rgba.height = 0;
        out_rgba.rgba.clear();

        if (!initialized_ || !transform_) {
            return true;
        }
        if (target_w <= 0 || target_h <= 0) {
            err = "invalid flush target dimensions";
            return false;
        }

        if (!draining_) {
            if (async_state_) {
                std::lock_guard<std::mutex> lock(async_state_->mutex);
                async_state_->drain_complete = false;
            }
            transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            draining_ = true;
        }

        if (is_async_) {
            for (;;) {
                bool drain_done = false;
                {
                    std::unique_lock<std::mutex> lock(async_state_->mutex);
                    async_state_->cv.wait_for(lock, std::chrono::milliseconds(500), [this]() {
                        return async_state_->shutting_down ||
                               FAILED(async_state_->stream_error) ||
                               async_state_->pending_output > 0 ||
                               async_state_->drain_complete;
                    });
                    if (async_state_->shutting_down) {
                        draining_ = false;
                        return true;
                    }
                    if (FAILED(async_state_->stream_error)) {
                        err = format_hresult("async decoder drain error", async_state_->stream_error);
                        draining_ = false;
                        return false;
                    }
                    if (async_state_->pending_output > 0) {
                        --async_state_->pending_output;
                    } else {
                        drain_done = true;
                    }
                }
                if (drain_done) {
                    draining_ = false;
                    return true;
                }
                bool need_more = false;
                if (!pull_one_decoded_frame(target_w, target_h, out_rgba, got_frame,
                                            need_more, err)) {
                    draining_ = false;
                    return false;
                }
                if (got_frame) {
                    return true;
                }
            }
        }

        bool need_more = false;
        if (!pull_one_decoded_frame(target_w, target_h, out_rgba, got_frame, need_more, err)) {
            draining_ = false;
            return false;
        }
        if (!got_frame && need_more) {
            draining_ = false;
        }
        return true;
    }

    std::string backend_name() const override {
        return is_hw_ ? "mediafoundation-hw" : "mediafoundation-sw";
    }

    bool is_hardware() const override { return is_hw_; }

private:
    void shutdown() noexcept {
        initialized_ = false;
        draining_ = false;
        if (async_state_) {
            std::lock_guard<std::mutex> lock(async_state_->mutex);
            async_state_->shutting_down = true;
            async_state_->event_gen = nullptr;
            async_state_->cv.notify_all();
        }
        if (transform_) {
            transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        }
        event_gen_.reset();
        event_listener_.reset();
        async_state_.reset();
        codec_api_.reset();
        transform_.reset();
    }

    bool configure_input_type(IMFTransform* mft) {
        auto try_set = [&](UINT32 w, UINT32 h) -> bool {
            ComPtr<IMFMediaType> in_mt;
            if (FAILED(MFCreateMediaType(in_mt.put())) || !in_mt) {
                return false;
            }
            in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive);
            if (w > 0 && h > 0) {
                MFSetAttributeSize(in_mt.get(), MF_MT_FRAME_SIZE, w, h);
            }
            return SUCCEEDED(mft->SetInputType(in_id_, in_mt.get(), 0));
        };
        return try_set(640, 480) || try_set(0, 0);
    }

    bool negotiate_output_type(IMFTransform* mft, bool require_success) {
        const GUID preferred[] = {
            MFVideoFormat_NV12,
            MFVideoFormat_IYUV,
            kMfVideoFormatI420,
            MFVideoFormat_YV12,
        };
        for (const GUID& wanted : preferred) {
            for (DWORD idx = 0;; ++idx) {
                ComPtr<IMFMediaType> avail;
                if (FAILED(mft->GetOutputAvailableType(out_id_, idx, avail.put())) || !avail) {
                    break;
                }
                GUID st = GUID_NULL;
                avail->GetGUID(MF_MT_SUBTYPE, &st);
                if (!IsEqualGUID(st, wanted)) {
                    continue;
                }
                if (SUCCEEDED(mft->SetOutputType(out_id_, avail.get(), 0))) {
                    ComPtr<IMFMediaType> cur;
                    if (FAILED(mft->GetOutputCurrentType(out_id_, cur.put())) || !cur) {
                        cur = avail;
                    }
                    read_frame_layout(cur.get(), out_layout_);
                    mft->GetOutputStreamInfo(out_id_, &out_info_);
                    return true;
                }
            }
        }
        return !require_success;
    }

    bool try_setup_decoder(ComPtr<IMFTransform>& mft, bool hw, const std::string& label,
                           std::string& err) {
        bool async_mode = false;
        if (!unlock_if_async_mft(mft.get(), async_mode)) {
            err = "failed to unlock async decoder MFT";
            return false;
        }
        if (!query_stream_ids(mft.get(), in_id_, out_id_)) {
            err = "GetStreamIDs failed on decoder MFT";
            return false;
        }

        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft->GetAttributes(attrs.put())) && attrs) {
            attrs->SetUINT32(kCodecApiAVLowLatencyMode, 1u);
        }
        ComPtr<ICodecAPI> api;
        if (SUCCEEDED(mft->QueryInterface(kIidICodecAPI, reinterpret_cast<void**>(api.put()))) &&
            api) {
            codec_api_ = api;
            set_codec_bool(codec_api_.get(), kCodecApiAVLowLatencyMode, true);
        }

        if (!configure_input_type(mft.get())) {
            codec_api_.reset();
            err = "SetInputType(H264) failed on " + label;
            return false;
        }
        if (!negotiate_output_type(mft.get(), true)) {
            codec_api_.reset();
            err = "negotiate_output_type(NV12/IYUV/I420) failed on " + label;
            return false;
        }

        if (async_mode) {
            ComPtr<IMFMediaEventGenerator> gen;
            if (FAILED(mft->QueryInterface(kIidIMFMediaEventGenerator,
                                           reinterpret_cast<void**>(gen.put()))) ||
                !gen) {
                codec_api_.reset();
                err = "async decoder missing IMFMediaEventGenerator: " + label;
                return false;
            }
            auto state = std::make_shared<AsyncMftState>();
            state->event_gen = gen.get();
            ComPtr<MfTransformEventListener> listener(new MfTransformEventListener(state));
            const HRESULT hr_begin = gen->BeginGetEvent(listener.get(), nullptr);
            if (FAILED(hr_begin)) {
                codec_api_.reset();
                err = format_hresult("BeginGetEvent failed on decoder", hr_begin);
                return false;
            }
            async_state_ = std::move(state);
            event_gen_ = std::move(gen);
            event_listener_ = std::move(listener);
        }

        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        const HRESULT hr_start = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        if (FAILED(hr_start) && hr_start != E_NOTIMPL) {
            shutdown();
            err = format_hresult("decoder START_OF_STREAM failed", hr_start);
            return false;
        }

        transform_ = mft;
        is_hw_ = hw;
        is_async_ = async_mode;
        frame_index_ = 0;
        draining_ = false;
        initialized_ = true;

        std::fprintf(stderr,
                     "ctdozlite-media-helper: Windows H.264 decoder='%s' hw=%s async=%s\n",
                     label.c_str(),
                     is_hw_ ? "true" : "false",
                     is_async_ ? "true" : "false");
        return true;
    }

    bool pull_one_decoded_frame(int target_w, int target_h,
                                DecodedFrame& out_rgba, bool& got_frame,
                                bool& need_more_input, std::string& err) {
        got_frame = false;
        need_more_input = false;

        for (int stream_change_tries = 0; stream_change_tries < 4; ++stream_change_tries) {
            const bool mft_provides =
                (out_info_.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;

            ComPtr<IMFSample> client_sample;
            ComPtr<IMFMediaBuffer> client_buf;
            if (!mft_provides) {
                DWORD fallback_sz = 640u * 480u * 2u;
                if (out_layout_.coded_w > 0 && out_layout_.coded_h > 0) {
                    fallback_sz = static_cast<DWORD>(out_layout_.coded_w) *
                                  static_cast<DWORD>(out_layout_.coded_h) * 2u;
                }
                const DWORD alloc_sz = out_info_.cbSize > 0 ? out_info_.cbSize : fallback_sz;
                if (!create_sample_with_buffer(alloc_sz, out_info_.cbAlignment,
                                               client_sample, client_buf)) {
                    err = "failed to allocate decoder output sample";
                    return false;
                }
            }

            MFT_OUTPUT_DATA_BUFFER out_buf{};
            out_buf.dwStreamID = out_id_;
            out_buf.pSample = mft_provides ? nullptr : client_sample.get();
            DWORD status = 0;
            const HRESULT hr = transform_->ProcessOutput(0, 1, &out_buf, &status);

            ComPtr<IMFCollection> events_guard;
            if (out_buf.pEvents != nullptr) {
                events_guard.attach(out_buf.pEvents);
                out_buf.pEvents = nullptr;
            }

            ComPtr<IMFSample> owned_mft_sample;
            if (mft_provides && out_buf.pSample != nullptr) {
                owned_mft_sample.attach(out_buf.pSample);
            } else if (!mft_provides && out_buf.pSample != nullptr &&
                       out_buf.pSample != client_sample.get()) {
                owned_mft_sample.attach(out_buf.pSample);
            }

            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (!negotiate_output_type(transform_.get(), true)) {
                    err = "failed to renegotiate decoder output type on stream change";
                    return false;
                }
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                need_more_input = true;
                return true;
            }
            if (FAILED(hr)) {
                err = format_hresult("decoder ProcessOutput failed", hr);
                return false;
            }

            if ((status & MFT_PROCESS_OUTPUT_STATUS_NEW_STREAMS) != 0) {
                query_stream_ids(transform_.get(), in_id_, out_id_);
                negotiate_output_type(transform_.get(), false);
            }

            IMFSample* active_sample =
                owned_mft_sample ? owned_mft_sample.get() : client_sample.get();
            if (active_sample == nullptr) {
                return true;
            }

            if (!convert_sample_to_i420(active_sample, out_layout_, scratch_, decoded_i420_) ||
                !decoded_i420_.valid()) {
                err = "failed to convert decoded sample to I420";
                return false;
            }

            out_rgba.width = target_w;
            out_rgba.height = target_h;
            out_rgba.rgba.resize(static_cast<size_t>(target_w) * static_cast<size_t>(target_h) * 4u);
            scale_letterbox_i420_to_rgba(
                decoded_i420_.y(), decoded_i420_.y_stride(),
                decoded_i420_.u(), decoded_i420_.u_stride(),
                decoded_i420_.v(), decoded_i420_.v_stride(),
                decoded_i420_.width, decoded_i420_.height,
                out_rgba.rgba.data(), target_w, target_h);
            got_frame = true;
            return true;
        }

        err = "decoder exceeded stream change negotiation attempts";
        return false;
    }

    bool pull_sync_frame(int target_w, int target_h,
                         DecodedFrame& out_rgba, bool& got_frame, std::string& err) {
        bool need_more = false;
        return pull_one_decoded_frame(target_w, target_h, out_rgba, got_frame, need_more, err);
    }

    bool wait_for_async_input_slot(int target_w, int target_h,
                                   DecodedFrame& out_rgba, bool& got_frame, std::string& err) {
        for (;;) {
            bool should_pull_output = false;
            {
                std::unique_lock<std::mutex> lock(async_state_->mutex);
                async_state_->cv.wait_for(lock, std::chrono::milliseconds(2000), [this]() {
                    return async_state_->shutting_down ||
                           FAILED(async_state_->stream_error) ||
                           async_state_->pending_input > 0 ||
                           async_state_->pending_output > 0;
                });
                if (async_state_->shutting_down) {
                    err = "async decoder shut down";
                    return false;
                }
                if (FAILED(async_state_->stream_error)) {
                    err = format_hresult("async decoder event error", async_state_->stream_error);
                    return false;
                }
                if (async_state_->pending_input > 0) {
                    return true;
                }
                if (async_state_->pending_output > 0) {
                    --async_state_->pending_output;
                    should_pull_output = true;
                } else {
                    err = "timed out waiting for async decoder METransformNeedInput";
                    return false;
                }
            }
            if (should_pull_output) {
                bool need_more = false;
                DecodedFrame temp_rgba;
                bool temp_got = false;
                if (!pull_one_decoded_frame(target_w, target_h, temp_rgba, temp_got,
                                            need_more, err)) {
                    return false;
                }
                if (temp_got && !got_frame) {
                    out_rgba = std::move(temp_rgba);
                    got_frame = true;
                }
            }
        }
    }

    bool wait_and_pull_async_frame(int wait_ms, int target_w, int target_h,
                                   DecodedFrame& out_rgba, bool& got_frame, std::string& err) {
        bool have_output = false;
        {
            std::unique_lock<std::mutex> lock(async_state_->mutex);
            async_state_->cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [this]() {
                return async_state_->shutting_down ||
                       FAILED(async_state_->stream_error) ||
                       async_state_->pending_output > 0;
            });
            if (async_state_->shutting_down) {
                err = "async decoder shut down";
                return false;
            }
            if (FAILED(async_state_->stream_error)) {
                err = format_hresult("async decoder event error", async_state_->stream_error);
                return false;
            }
            if (async_state_->pending_output > 0) {
                --async_state_->pending_output;
                have_output = true;
            }
        }
        if (!have_output) {
            return true;
        }
        bool need_more = false;
        return pull_one_decoded_frame(target_w, target_h, out_rgba, got_frame, need_more, err);
    }

    ComMfGuard com_mf_;
    bool prefer_hw_ = true;
    bool initialized_ = false;
    bool is_hw_ = false;
    bool is_async_ = false;
    bool draining_ = false;
    uint64_t frame_index_ = 0;
    DWORD in_id_ = 0;
    DWORD out_id_ = 0;
    MFT_OUTPUT_STREAM_INFO out_info_{};
    FrameLayout out_layout_{};
    I420Buffer decoded_i420_;
    std::vector<uint8_t> scratch_;
    ComPtr<IMFTransform> transform_;
    ComPtr<ICodecAPI> codec_api_;
    std::shared_ptr<AsyncMftState> async_state_;
    ComPtr<IMFMediaEventGenerator> event_gen_;
    ComPtr<MfTransformEventListener> event_listener_;
};

}  // namespace

std::vector<CameraInfo> enumerate_cameras_platform() {
    ComMfGuard com_mf;
    if (!com_mf.ok()) {
        std::fprintf(stderr, "ctdozlite-media-helper: Media Foundation init failed (hr=0x%08lx)\n",
                     static_cast<unsigned long>(com_mf.last_hr()));
        return {};
    }

    std::vector<EnumeratedDevice> raw;
    if (!enumerate_raw_devices(raw, nullptr) || raw.empty()) {
        return {};
    }

    std::vector<CameraInfo> kept;
    std::vector<CameraInfo> all;
    kept.reserve(raw.size());
    all.reserve(raw.size());
    for (const auto& dev : raw) {
        if (dev.id.empty() && dev.name.empty()) {
            continue;
        }
        CameraInfo info;
        info.id = dev.id.empty() ? dev.name : dev.id;
        info.name = dev.name.empty() ? dev.id : dev.name;
        info.backend = "mediafoundation";
        if (!dev.filtered) {
            kept.push_back(info);
        }
        all.push_back(std::move(info));
    }
    return kept.empty() ? all : kept;
}

ProbeResult probe_platform_capabilities() {
    ProbeResult res;
    ComMfGuard com_mf;
    if (!com_mf.ok()) {
        return res;
    }

    res.capture_backends.push_back("mediafoundation");

    std::string err;
    auto enc = create_h264_encoder(true);
    if (enc && enc->init(320, 240, 15, 260000, err)) {
        res.h264_encode = enc->backend_name();
        res.encode_hw = enc->is_hardware();
    } else {
        res.h264_encode = "none";
        res.encode_hw = false;
    }

    err.clear();
    auto dec = create_h264_decoder(true);
    if (dec && dec->init(err)) {
        res.h264_decode = dec->backend_name();
        res.decode_hw = dec->is_hardware();
    } else {
        res.h264_decode = "none";
        res.decode_hw = false;
    }

    return res;
}

std::unique_ptr<ICameraCapture> create_camera_capture() {
    return std::make_unique<MfCameraCapture>();
}

std::unique_ptr<IH264Encoder> create_h264_encoder(bool prefer_hw) {
    return std::make_unique<MfH264Encoder>(prefer_hw);
}

std::unique_ptr<IH264Decoder> create_h264_decoder(bool prefer_hw) {
    return std::make_unique<MfH264Decoder>(prefer_hw);
}

}  // namespace czmh
