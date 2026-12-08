#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace czmh {

inline constexpr size_t kFrameHeaderSize = 16;
inline constexpr std::array<uint8_t, 4> kFrameMagic = {'C', 'Z', 'M', 'H'};

inline constexpr uint8_t kFrameKindH264Au = 1;
inline constexpr uint8_t kFrameKindPreviewRgba = 2;
inline constexpr uint8_t kFrameFlagIdr = 0x01;

// Cap buffered Annex-B bytes so malformed streams without start codes cannot grow unboundedly.
inline constexpr size_t kMaxAnnexBBufferBytes = 4u * 1024u * 1024u;

inline constexpr std::array<uint8_t, 6> kH264Aud = {0x00, 0x00, 0x00, 0x01, 0x09, 0xF0};

struct FrameHeader {
    uint8_t kind = 0;
    uint8_t flags = 0;
    uint16_t reserved = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint32_t payload_len = 0;
};

inline void write_u16_le(uint8_t* dst, uint16_t val) noexcept {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
}

inline void write_u32_le(uint8_t* dst, uint32_t val) noexcept {
    dst[0] = static_cast<uint8_t>(val & 0xFFu);
    dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
}

inline uint16_t read_u16_le(const uint8_t* src) noexcept {
    return static_cast<uint16_t>(src[0]) |
           (static_cast<uint16_t>(src[1]) << 8);
}

inline uint32_t read_u32_le(const uint8_t* src) noexcept {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8) |
           (static_cast<uint32_t>(src[2]) << 16) |
           (static_cast<uint32_t>(src[3]) << 24);
}

inline void encode_frame_header(const FrameHeader& hdr, uint8_t out[kFrameHeaderSize]) noexcept {
    out[0] = kFrameMagic[0];
    out[1] = kFrameMagic[1];
    out[2] = kFrameMagic[2];
    out[3] = kFrameMagic[3];
    out[4] = hdr.kind;
    out[5] = hdr.flags;
    write_u16_le(out + 6, hdr.reserved);
    write_u16_le(out + 8, hdr.width);
    write_u16_le(out + 10, hdr.height);
    write_u32_le(out + 12, hdr.payload_len);
}

inline std::array<uint8_t, kFrameHeaderSize> encode_frame_header(const FrameHeader& hdr) noexcept {
    std::array<uint8_t, kFrameHeaderSize> out{};
    encode_frame_header(hdr, out.data());
    return out;
}

inline bool decode_frame_header(const uint8_t* data, size_t len, FrameHeader& out) noexcept {
    if (data == nullptr || len < kFrameHeaderSize) {
        return false;
    }
    if (data[0] != kFrameMagic[0] || data[1] != kFrameMagic[1] ||
        data[2] != kFrameMagic[2] || data[3] != kFrameMagic[3]) {
        return false;
    }
    const uint8_t kind = data[4];
    if (kind != kFrameKindH264Au && kind != kFrameKindPreviewRgba) {
        return false;
    }
    out.kind = kind;
    out.flags = data[5];
    out.reserved = read_u16_le(data + 6);
    out.width = read_u16_le(data + 8);
    out.height = read_u16_le(data + 10);
    out.payload_len = read_u32_le(data + 12);
    return true;
}

inline bool write_exact(int fd, const void* data, size_t len) noexcept {
    if (len == 0) {
        return true;
    }
    if (fd < 0 || data == nullptr) {
        return false;
    }
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t written = 0;
    while (written < len) {
        const size_t remaining = len - written;
#ifdef _WIN32
        const unsigned int chunk = remaining > 0x40000000u
            ? 0x40000000u
            : static_cast<unsigned int>(remaining);
        const int n = ::_write(fd, ptr + written, chunk);
#else
        const ssize_t n = ::write(fd, ptr + written, remaining);
#endif
        if (n < 0) {
#ifdef EINTR
            if (errno == EINTR) {
                continue;
            }
#endif
            return false;
        }
        if (n == 0) {
            return false;
        }
        written += static_cast<size_t>(n);
    }
    return true;
}

inline bool read_exact(int fd, void* data, size_t len, bool* out_eof = nullptr) noexcept {
    if (out_eof != nullptr) {
        *out_eof = false;
    }
    if (len == 0) {
        return true;
    }
    if (fd < 0 || data == nullptr) {
        return false;
    }
    auto* ptr = static_cast<uint8_t*>(data);
    size_t total = 0;
    while (total < len) {
        const size_t remaining = len - total;
#ifdef _WIN32
        const unsigned int chunk = remaining > 0x40000000u
            ? 0x40000000u
            : static_cast<unsigned int>(remaining);
        const int n = ::_read(fd, ptr + total, chunk);
#else
        const ssize_t n = ::read(fd, ptr + total, remaining);
#endif
        if (n < 0) {
#ifdef EINTR
            if (errno == EINTR) {
                continue;
            }
#endif
            return false;
        }
        if (n == 0) {
            if (out_eof != nullptr) {
                *out_eof = true;
            }
            return false;
        }
        total += static_cast<size_t>(n);
    }
    return true;
}

inline bool write_frame_header(int fd, const FrameHeader& hdr) noexcept {
    const auto bytes = encode_frame_header(hdr);
    return write_exact(fd, bytes.data(), bytes.size());
}

inline bool write_frame(int fd, uint8_t kind, uint8_t flags,
                        uint16_t width, uint16_t height,
                        const void* payload, size_t payload_len) noexcept {
    if (payload_len > 0xFFFFFFFFu) {
        return false;
    }
    FrameHeader hdr;
    hdr.kind = kind;
    hdr.flags = flags;
    hdr.reserved = 0;
    hdr.width = width;
    hdr.height = height;
    hdr.payload_len = static_cast<uint32_t>(payload_len);
    if (!write_frame_header(fd, hdr)) {
        return false;
    }
    return write_exact(fd, payload, payload_len);
}

inline void configure_binary_stdio() noexcept {
#ifdef _WIN32
    ::_setmode(::_fileno(stdin), _O_BINARY);
    ::_setmode(::_fileno(stdout), _O_BINARY);
#endif
}

inline bool starts_with_h264_aud(const uint8_t* data, size_t len) noexcept {
    if (data == nullptr) {
        return false;
    }
    if (len >= 5 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x00 &&
        data[3] == 0x01 && (data[4] & 0x1Fu) == 9u) {
        return true;
    }
    if (len >= 4 && data[0] == 0x00 && data[1] == 0x00 && data[2] == 0x01 &&
        (data[3] & 0x1Fu) == 9u) {
        return true;
    }
    return false;
}

// Incremental H.264 Annex-B access-unit splitter supporting both AUD-delimited streams
// and streams without AUD (splitting on SPS/PPS/SEI or primary slice first_mb_in_slice == 0).
class AnnexBExtractor {
public:
    void reset() {
        stream_buf_.clear();
        read_pos_ = 0;
        have_open_nal_ = false;
        open_nal_prefix_len_ = 0;
        scan_pos_ = 0;
        current_au_.clear();
        current_au_has_vcl_ = false;
    }

    void feed(const uint8_t* data, size_t len, std::vector<std::vector<uint8_t>>& out_aus) {
        if (data == nullptr || len == 0) {
            return;
        }
        const size_t buffered = stream_buf_.size() - read_pos_;
        if (len > kMaxAnnexBBufferBytes || buffered + len > kMaxAnnexBBufferBytes) {
            reset();
            if (len > kMaxAnnexBBufferBytes) {
                return;
            }
        }
        stream_buf_.insert(stream_buf_.end(), data, data + len);

        for (;;) {
            size_t sc_pos = 0;
            size_t sc_len = 0;
            if (!have_open_nal_) {
                if (find_start_code(stream_buf_.data(), stream_buf_.size(), scan_pos_, sc_pos, sc_len)) {
                    read_pos_ = sc_pos;
                    have_open_nal_ = true;
                    open_nal_prefix_len_ = sc_len;
                    scan_pos_ = sc_pos + sc_len;
                } else {
                    const size_t avail = stream_buf_.size() - read_pos_;
                    if (avail > 3) {
                        read_pos_ = stream_buf_.size() - 3;
                    }
                    scan_pos_ = read_pos_;
                    break;
                }
            } else {
                const size_t search_from = std::max(scan_pos_, read_pos_ + open_nal_prefix_len_);
                if (find_start_code(stream_buf_.data(), stream_buf_.size(), search_from, sc_pos, sc_len)) {
                    const uint8_t* nal_ptr = stream_buf_.data() + read_pos_;
                    const size_t nal_total_len = sc_pos - read_pos_;
                    emit_complete_nal(nal_ptr, nal_total_len, open_nal_prefix_len_, out_aus);
                    read_pos_ = sc_pos;
                    open_nal_prefix_len_ = sc_len;
                    scan_pos_ = sc_pos + sc_len;
                } else {
                    const size_t min_scan = read_pos_ + open_nal_prefix_len_;
                    const size_t tail = stream_buf_.size() > 3 ? stream_buf_.size() - 3 : 0;
                    scan_pos_ = std::max(min_scan, tail);
                    break;
                }
            }
        }

        if (read_pos_ > 0) {
            stream_buf_.erase(
                stream_buf_.begin(),
                stream_buf_.begin() + static_cast<std::ptrdiff_t>(read_pos_));
            scan_pos_ = scan_pos_ >= read_pos_ ? scan_pos_ - read_pos_ : 0;
            read_pos_ = 0;
        }
    }

    void flush(std::vector<std::vector<uint8_t>>& out_aus) {
        if (have_open_nal_ && stream_buf_.size() > read_pos_ + open_nal_prefix_len_) {
            emit_complete_nal(
                stream_buf_.data() + read_pos_,
                stream_buf_.size() - read_pos_,
                open_nal_prefix_len_,
                out_aus);
        }
        stream_buf_.clear();
        read_pos_ = 0;
        have_open_nal_ = false;
        open_nal_prefix_len_ = 0;
        scan_pos_ = 0;
        if (!current_au_.empty()) {
            out_aus.push_back(std::move(current_au_));
            current_au_.clear();
            current_au_has_vcl_ = false;
        }
    }

    bool has_pending_vcl() const noexcept {
        if (current_au_has_vcl_) {
            return true;
        }
        if (have_open_nal_ && stream_buf_.size() > read_pos_ + open_nal_prefix_len_) {
            const uint8_t nal_type = stream_buf_[read_pos_ + open_nal_prefix_len_] & 0x1Fu;
            return nal_type == 1u || nal_type == 5u;
        }
        return false;
    }

    bool has_pending_data() const noexcept {
        return !current_au_.empty() ||
               (have_open_nal_ && stream_buf_.size() > read_pos_ + open_nal_prefix_len_);
    }

private:
    static bool find_start_code(const uint8_t* p, size_t len, size_t from,
                                size_t& sc_pos, size_t& sc_len) noexcept {
        for (size_t i = from; i + 3 <= len; ++i) {
            if (p[i] == 0x00 && p[i + 1] == 0x00) {
                if (p[i + 2] == 0x01) {
                    sc_pos = i;
                    sc_len = 3;
                    return true;
                }
                if (p[i + 2] == 0x00 && i + 3 < len && p[i + 3] == 0x01) {
                    sc_pos = i;
                    sc_len = 4;
                    return true;
                }
            }
        }
        return false;
    }

    void emit_complete_nal(const uint8_t* nal_ptr, size_t nal_total_len, size_t prefix_len,
                           std::vector<std::vector<uint8_t>>& out_aus) {
        if (nal_total_len <= prefix_len) {
            return;
        }
        const uint8_t nal_type = nal_ptr[prefix_len] & 0x1Fu;
        bool starts_new_au = false;
        if (nal_type == 9u) {
            starts_new_au = !current_au_.empty();
        } else if (current_au_has_vcl_) {
            if (nal_type == 6u || nal_type == 7u || nal_type == 8u) {
                starts_new_au = true;
            } else if ((nal_type == 1u || nal_type == 5u) && nal_total_len > prefix_len + 1) {
                // In H.264 slice_header(), ue(0) for first_mb_in_slice == 0 has MSB 1.
                if ((nal_ptr[prefix_len + 1] & 0x80u) != 0u) {
                    starts_new_au = true;
                }
            }
        }

        if (starts_new_au && !current_au_.empty()) {
            out_aus.push_back(std::move(current_au_));
            current_au_.clear();
            current_au_has_vcl_ = false;
        }

        if (nal_total_len > kMaxAnnexBBufferBytes ||
            current_au_.size() > kMaxAnnexBBufferBytes - nal_total_len) {
            current_au_.clear();
            current_au_has_vcl_ = false;
            return;
        }

        current_au_.insert(current_au_.end(), nal_ptr, nal_ptr + nal_total_len);
        if (nal_type == 1u || nal_type == 5u) {
            current_au_has_vcl_ = true;
        }
    }

    std::vector<uint8_t> stream_buf_;
    size_t read_pos_ = 0;
    bool have_open_nal_ = false;
    size_t open_nal_prefix_len_ = 0;
    size_t scan_pos_ = 0;
    std::vector<uint8_t> current_au_;
    bool current_au_has_vcl_ = false;
};

inline std::vector<std::vector<uint8_t>> extract_annexb_access_units(
    const uint8_t* data, size_t len, bool flush_trailing = true) {
    std::vector<std::vector<uint8_t>> aus;
    AnnexBExtractor extractor;
    extractor.feed(data, len, aus);
    if (flush_trailing) {
        extractor.flush(aus);
    }
    return aus;
}

inline std::string json_escape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    static constexpr char kHex[] = "0123456789abcdef";
    for (unsigned char c : input) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20u) {
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0x0Fu]);
                    out.push_back(kHex[c & 0x0Fu]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

}  // namespace czmh
