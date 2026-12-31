#pragma once

// Raw quote ingest: a self-describing raw frame file is memory-mapped and each
// frame is transcoded in place into canonical quote column slots (zero-copy
// from wire bytes to the engine) while preserving the original exchange
// timestamp. Two neutral wire layouts are built in:
//   1 = I64x8:  exchange_us,local_us,bid_px,ask_px,last_px,bid_qty,ask_qty,last_qty
//   2 = I32x6:  exchange_us + six int32 fields (local_us mirrors exchange_us)
// Venue-specific adapters can register an additional TickRawDecoder for their
// own wire layout at the boundary without changing the engine or store.

#include "pitlane/tickcol/engine.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pitlane {

inline constexpr char kTickRawMagic[8] = {'P', 'L', 'R', 'A', 'W', 'Q', '0', '1'};
inline constexpr uint32_t kTickRawVersion = 1;
inline constexpr uint32_t kTickRawHeaderBytes = 64;
inline constexpr int kTickMaxRawDecoders = 8;

enum class TickRawLayout : uint16_t {
    I64x8 = 1,
    I32x6 = 2,
};

inline uint32_t tickcol_raw_frame_bytes(TickRawLayout layout) noexcept {
    return layout == TickRawLayout::I64x8 ? 64u : (layout == TickRawLayout::I32x6 ? 32u : 0u);
}

namespace tickcol_raw_detail {
inline void put_u32(char* p, uint32_t v) noexcept { std::memcpy(p, &v, 4); }
inline void put_u16(char* p, uint16_t v) noexcept { std::memcpy(p, &v, 2); }
inline void put_u64(char* p, uint64_t v) noexcept { std::memcpy(p, &v, 8); }
inline void put_i64(char* p, int64_t v) noexcept { std::memcpy(p, &v, 8); }
inline void put_i32(char* p, int32_t v) noexcept { std::memcpy(p, &v, 4); }
inline uint32_t get_u32(const char* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
inline uint16_t get_u16(const char* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}
inline uint64_t get_u64(const char* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}
inline int64_t get_i64(const char* p) noexcept {
    int64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}
inline int32_t get_i32(const char* p) noexcept {
    int32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
inline void set_err(char* err, int cap, const char* msg) noexcept {
    if (!err || cap <= 0) return;
    std::snprintf(err, static_cast<std::size_t>(cap), "%s", msg ? msg : "raw quote error");
}
} // namespace tickcol_raw_detail

// A decoder writes one canonical quote row directly into eight pre-reserved
// column slots. The slots point into the engine row that will be published
// atomically if decode returns true.
struct TickRawDecoder {
    uint16_t layout{0};
    uint32_t frame_bytes{0};
    bool (*decode)(const uint8_t* frame, uint32_t len, int64_t* const* out) noexcept {nullptr};
};

inline bool tickcol_raw_decode_i64x8(const uint8_t* f, uint32_t len, int64_t* const* out) noexcept {
    if (!f || !out || len != 64) return false;
    const char* p = reinterpret_cast<const char*>(f);
    for (int c = 0; c < kTickQuoteColumns; ++c) *out[c] = tickcol_raw_detail::get_i64(p + c * 8);
    return true;
}

inline bool tickcol_raw_decode_i32x6(const uint8_t* f, uint32_t len, int64_t* const* out) noexcept {
    if (!f || !out || len != 32) return false;
    const char* p = reinterpret_cast<const char*>(f);
    const int64_t exch = tickcol_raw_detail::get_i64(p);
    *out[kTickQuoteExch] = exch;
    *out[kTickQuoteLocal] = exch;
    *out[kTickQuoteBidPx] = tickcol_raw_detail::get_i32(p + 8);
    *out[kTickQuoteAskPx] = tickcol_raw_detail::get_i32(p + 12);
    *out[kTickQuoteLastPx] = tickcol_raw_detail::get_i32(p + 16);
    *out[kTickQuoteBidQty] = tickcol_raw_detail::get_i32(p + 20);
    *out[kTickQuoteAskQty] = tickcol_raw_detail::get_i32(p + 24);
    *out[kTickQuoteLastQty] = tickcol_raw_detail::get_i32(p + 28);
    return true;
}

inline bool tickcol_raw_builtin_decoder(uint16_t layout, TickRawDecoder& out) noexcept {
    if (layout == static_cast<uint16_t>(TickRawLayout::I64x8)) {
        out = TickRawDecoder{layout, 64u, &tickcol_raw_decode_i64x8};
        return true;
    }
    if (layout == static_cast<uint16_t>(TickRawLayout::I32x6)) {
        out = TickRawDecoder{layout, 32u, &tickcol_raw_decode_i32x6};
        return true;
    }
    return false;
}

class TickRawDecoderTable {
public:
    bool add(const TickRawDecoder& decoder) noexcept {
        if (decoder.layout == 0 || decoder.frame_bytes == 0 || !decoder.decode) return false;
        if (find(decoder.layout)) return false;
        if (count_ >= kTickMaxRawDecoders) return false;
        items_[count_++] = decoder;
        return true;
    }
    const TickRawDecoder* find(uint16_t layout) const noexcept {
        for (int i = 0; i < count_; ++i) {
            if (items_[i].layout == layout) return &items_[i];
        }
        return nullptr;
    }
    int size() const noexcept { return count_; }

private:
    TickRawDecoder items_[kTickMaxRawDecoders]{};
    int count_{0};
};

class TickRawQuoteWriter {
public:
    TickRawQuoteWriter() = default;
    TickRawQuoteWriter(const TickRawQuoteWriter&) = delete;
    TickRawQuoteWriter& operator=(const TickRawQuoteWriter&) = delete;
    ~TickRawQuoteWriter() { close(); }

    bool open(const char* path, TickRawLayout layout, uint64_t frames) noexcept {
        const uint32_t fsz = tickcol_raw_frame_bytes(layout);
        if (fsz == 0) {
            err_[0] = '\0';
            set_err("invalid raw layout");
            return false;
        }
        return open_custom(path, static_cast<uint16_t>(layout), fsz, frames);
    }

    bool open_custom(const char* path, uint16_t layout, uint32_t frame_bytes, uint64_t frames) noexcept {
        close();
        err_[0] = '\0';
        if (!path || !path[0] || layout == 0 || frame_bytes == 0 || frame_bytes > 0xFFFFu) {
            set_err("invalid raw path, layout or frame size");
            return false;
        }
        layout_ = layout;
        frame_bytes_ = frame_bytes;
        frames_ = 0;
        expected_ = frames;
        fd_ = ::open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd_ < 0) {
            set_err("cannot create raw quote file");
            return false;
        }
        char h[kTickRawHeaderBytes];
        std::memset(h, 0, sizeof h);
        std::memcpy(h, kTickRawMagic, 8);
        tickcol_raw_detail::put_u32(h + 8, kTickRawVersion);
        tickcol_raw_detail::put_u16(h + 12, layout);
        tickcol_raw_detail::put_u16(h + 14, static_cast<uint16_t>(frame_bytes));
        tickcol_raw_detail::put_u64(h + 16, frames);
        if (!write_all(h, sizeof h)) {
            set_err("write raw header failed");
            close();
            return false;
        }
        return true;
    }

    bool append(const int64_t* row) noexcept {
        if (fd_ < 0 || !row) {
            set_err("raw writer closed or null row");
            return false;
        }
        char buf[64];
        std::memset(buf, 0, sizeof buf);
        if (layout_ == static_cast<uint16_t>(TickRawLayout::I64x8)) {
            for (int c = 0; c < kTickQuoteColumns; ++c) tickcol_raw_detail::put_i64(buf + c * 8, row[c]);
            if (!append_raw(buf, 64)) {
                set_err("write raw frame failed");
                return false;
            }
        } else if (layout_ == static_cast<uint16_t>(TickRawLayout::I32x6)) {
            if (row[kTickQuoteExch] != row[kTickQuoteLocal] || row[kTickQuoteBidPx] < INT32_MIN ||
                row[kTickQuoteBidPx] > INT32_MAX || row[kTickQuoteAskPx] < INT32_MIN ||
                row[kTickQuoteAskPx] > INT32_MAX || row[kTickQuoteLastPx] < INT32_MIN ||
                row[kTickQuoteLastPx] > INT32_MAX || row[kTickQuoteBidQty] < INT32_MIN ||
                row[kTickQuoteBidQty] > INT32_MAX || row[kTickQuoteAskQty] < INT32_MIN ||
                row[kTickQuoteAskQty] > INT32_MAX || row[kTickQuoteLastQty] < INT32_MIN ||
                row[kTickQuoteLastQty] > INT32_MAX) {
                set_err("row does not fit I32x6 layout");
                return false;
            }
            tickcol_raw_detail::put_i64(buf, row[kTickQuoteExch]);
            tickcol_raw_detail::put_i32(buf + 8, static_cast<int32_t>(row[kTickQuoteBidPx]));
            tickcol_raw_detail::put_i32(buf + 12, static_cast<int32_t>(row[kTickQuoteAskPx]));
            tickcol_raw_detail::put_i32(buf + 16, static_cast<int32_t>(row[kTickQuoteLastPx]));
            tickcol_raw_detail::put_i32(buf + 20, static_cast<int32_t>(row[kTickQuoteBidQty]));
            tickcol_raw_detail::put_i32(buf + 24, static_cast<int32_t>(row[kTickQuoteAskQty]));
            tickcol_raw_detail::put_i32(buf + 28, static_cast<int32_t>(row[kTickQuoteLastQty]));
            if (!append_raw(buf, 32)) {
                set_err("write raw frame failed");
                return false;
            }
        } else {
            set_err("append(row) requires a built-in layout; use append_raw");
            return false;
        }
        return true;
    }

    // Writes one already-encoded frame. The decoder registered by the reader
    // defines the frame contents; the writer only enforces the declared size.
    bool append_raw(const void* frame, uint32_t len) noexcept {
        if (fd_ < 0 || !frame || len != frame_bytes_) {
            set_err("raw frame invalid for declared layout");
            return false;
        }
        if (!write_all(frame, len)) {
            set_err("write raw frame failed");
            return false;
        }
        ++frames_;
        return true;
    }

    bool finish() noexcept {
        if (fd_ < 0) {
            set_err("raw writer closed");
            return false;
        }
        if (expected_ != 0 && frames_ != expected_) {
            set_err("raw frame count mismatch");
            return false;
        }
        char h[kTickRawHeaderBytes];
        if (::pread(fd_, h, sizeof h, 0) != static_cast<ssize_t>(sizeof h)) {
            set_err("raw header readback failed");
            return false;
        }
        tickcol_raw_detail::put_u64(h + 16, frames_);
        if (::pwrite(fd_, h, sizeof h, 0) != static_cast<ssize_t>(sizeof h)) {
            set_err("raw header update failed");
            return false;
        }
        return true;
    }

    void close() noexcept {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        frames_ = 0;
        frame_bytes_ = 0;
    }

    uint64_t frames() const noexcept { return frames_; }
    const char* error() const noexcept { return err_; }

private:
    void set_err(const char* msg) noexcept { tickcol_raw_detail::set_err(err_, sizeof err_, msg); }
    bool write_all(const void* p, std::size_t n) noexcept {
        const char* s = static_cast<const char*>(p);
        while (n > 0) {
            const ssize_t got = ::write(fd_, s, n);
            if (got <= 0) return false;
            s += got;
            n -= static_cast<std::size_t>(got);
        }
        return true;
    }

    int fd_{-1};
    uint16_t layout_{static_cast<uint16_t>(TickRawLayout::I64x8)};
    uint32_t frame_bytes_{0};
    uint64_t frames_{0};
    uint64_t expected_{0};
    char err_[160]{};
};

class TickRawQuoteReader {
public:
    TickRawQuoteReader() = default;
    TickRawQuoteReader(const TickRawQuoteReader&) = delete;
    TickRawQuoteReader& operator=(const TickRawQuoteReader&) = delete;
    ~TickRawQuoteReader() { close(); }

    // Built-in layouts are always available. Pass an extra table to decode a
    // venue/custom wire layout by its numeric layout id.
    bool open(const char* path, const TickRawDecoderTable* extra = nullptr) noexcept {
        close();
        err_[0] = '\0';
        if (!path || !path[0]) {
            set_err("invalid raw path");
            return false;
        }
        fd_ = ::open(path, O_RDONLY);
        if (fd_ < 0) {
            set_err("cannot open raw quote file");
            return false;
        }
        struct stat st {};
        if (::fstat(fd_, &st) != 0 || st.st_size < static_cast<off_t>(kTickRawHeaderBytes)) {
            set_err("raw file too short");
            close();
            return false;
        }
        size_ = static_cast<std::size_t>(st.st_size);
        void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
        if (p == MAP_FAILED) {
            set_err("mmap raw file failed");
            close();
            return false;
        }
        map_ = static_cast<const char*>(p);
        const char* h = map_;
        const uint16_t layout = tickcol_raw_detail::get_u16(h + 12);
        const uint32_t fsz = tickcol_raw_detail::get_u16(h + 14);
        if (std::memcmp(h, kTickRawMagic, 8) != 0 || tickcol_raw_detail::get_u32(h + 8) != kTickRawVersion ||
            layout == 0 || fsz == 0) {
            set_err("bad raw quote header");
            close();
            return false;
        }
        const TickRawDecoder* d = extra ? extra->find(layout) : nullptr;
        if (!d) {
            if (!tickcol_raw_builtin_decoder(layout, decoder_)) {
                set_err("unknown raw layout");
                close();
                return false;
            }
            d = &decoder_;
        }
        if (d->frame_bytes != fsz) {
            set_err("raw frame size mismatch");
            close();
            return false;
        }
        decoder_ = *d;
        layout_ = layout;
        frame_bytes_ = fsz;
        frames_ = tickcol_raw_detail::get_u64(h + 16);
        const uint64_t payload_bytes = size_ - kTickRawHeaderBytes;
        if (payload_bytes % fsz != 0 || frames_ != payload_bytes / fsz) {
            set_err("raw file size does not match frame count");
            close();
            return false;
        }
        decoded_ = 0;
        first_ts_ = 0;
        last_ts_ = 0;
        return true;
    }

    void close() noexcept {
        if (map_) ::munmap(const_cast<char*>(map_), size_);
        map_ = nullptr;
        size_ = 0;
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        frames_ = 0;
        decoded_ = 0;
        layout_ = 0;
        frame_bytes_ = 0;
    }

    bool ok() const noexcept { return map_ != nullptr; }
    const char* error() const noexcept { return err_; }
    TickRawLayout layout() const noexcept { return static_cast<TickRawLayout>(layout_); }
    uint16_t layout_id() const noexcept { return layout_; }
    uint64_t frames() const noexcept { return frames_; }
    uint64_t decoded() const noexcept { return decoded_; }
    int64_t first_ts() const noexcept { return first_ts_; }
    int64_t last_ts() const noexcept { return last_ts_; }
    const char* raw_ptr(uint64_t frame) const noexcept {
        if (!map_ || frame >= frames_) return nullptr;
        return map_ + kTickRawHeaderBytes + frame * frame_bytes_;
    }

    // Transcodes every frame directly into the engine's column slots. Strictly
    // validates original timestamps are non-decreasing; a timestamp regression
    // fails the pump without publishing the offending row, keeping the already
    // published prefix intact.
    bool pump(TickEngine& engine) noexcept {
        if (!ok()) {
            set_err("reader not open");
            return false;
        }
        const TickSchema qs = tickcol_quote_schema();
        if (!tickcol_schema_equal(engine.schema(), qs)) {
            set_err("engine schema is not the quote schema");
            return false;
        }
        bool have_prev = false;
        int64_t prev = 0;
        for (uint64_t i = 0; i < frames_; ++i) {
            const char* p = raw_ptr(i);
            if (!p) {
                set_err("null raw frame");
                return false;
            }
            bool regressed = false;
            int64_t decoded_ts = 0;
            const uint8_t* frame = reinterpret_cast<const uint8_t*>(p);
            const bool okrow = engine.append_decoded([&](TickBuffer* cols, uint16_t ncols, int64_t at) {
                if (ncols != kTickQuoteColumns) return false;
                int64_t* slots[kTickQuoteColumns];
                for (int c = 0; c < kTickQuoteColumns; ++c) slots[c] = cols[c].data() + at;
                if (!decoder_.decode(frame, frame_bytes_, slots)) return false;
                decoded_ts = *slots[kTickQuoteExch];
                if (have_prev && decoded_ts < prev) {
                    regressed = true;
                    return false;
                }
                return true;
            });
            if (!okrow) {
                set_err(regressed ? "raw timestamp regression" : "engine capacity or decode failure");
                return false;
            }
            if (!have_prev) first_ts_ = decoded_ts;
            last_ts_ = decoded_ts;
            prev = decoded_ts;
            have_prev = true;
            ++decoded_;
        }
        return true;
    }

private:
    void set_err(const char* msg) noexcept { tickcol_raw_detail::set_err(err_, sizeof err_, msg); }
    int fd_{-1};
    const char* map_{nullptr};
    std::size_t size_{0};
    uint32_t frame_bytes_{0};
    uint16_t layout_{0};
    TickRawDecoder decoder_{};
    uint64_t frames_{0};
    uint64_t decoded_{0};
    int64_t first_ts_{0};
    int64_t last_ts_{0};
    char err_[160]{};
};

} // namespace pitlane
