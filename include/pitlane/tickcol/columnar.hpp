#pragma once

// Aligned columnar frame for the tickcol columnar market-data layer. Columns are
// contiguous int64 arrays aligned to 64 bytes so vector loops use full-width
// loads without unaligned penalties; a frame owns its buffers and exposes a
// non-owning view for zero-copy operator calls and concurrent readers.

#include "pitlane/tickcol/schema.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace pitlane {

inline constexpr std::size_t kTickAlign = 64;

inline void* tickcol_aligned_alloc(std::size_t bytes) noexcept {
    if (bytes == 0) bytes = kTickAlign;
    bytes = (bytes + kTickAlign - 1) / kTickAlign * kTickAlign;
    void* p = nullptr;
    if (::posix_memalign(&p, kTickAlign, bytes) != 0) return nullptr;
    return p;
}

class TickBuffer {
public:
    TickBuffer() = default;
    TickBuffer(const TickBuffer&) = delete;
    TickBuffer& operator=(const TickBuffer&) = delete;
    TickBuffer(TickBuffer&& o) noexcept : data_(o.data_), size_(o.size_), cap_(o.cap_) {
        o.data_ = nullptr;
        o.size_ = 0;
        o.cap_ = 0;
    }
    TickBuffer& operator=(TickBuffer&& o) noexcept {
        if (this != &o) {
            release();
            data_ = o.data_;
            size_ = o.size_;
            cap_ = o.cap_;
            o.data_ = nullptr;
            o.size_ = 0;
            o.cap_ = 0;
        }
        return *this;
    }
    ~TickBuffer() { release(); }

    bool reserve(int64_t cap) noexcept {
        if (cap <= cap_) return true;
        if (cap <= 0) return true;
        const std::size_t bytes = static_cast<std::size_t>(cap) * sizeof(int64_t);
        void* p = tickcol_aligned_alloc(bytes);
        if (!p) return false;
        if (data_ && size_ > 0) std::memcpy(p, data_, static_cast<std::size_t>(size_) * sizeof(int64_t));
        std::free(data_);
        data_ = static_cast<int64_t*>(p);
        cap_ = cap;
        return true;
    }

    int64_t* data() noexcept { return data_; }
    const int64_t* data() const noexcept { return data_; }
    int64_t size() const noexcept { return size_; }
    int64_t capacity() const noexcept { return cap_; }
    void set_size(int64_t n) noexcept {
        if (n >= 0 && n <= cap_) size_ = n;
    }
    void clear() noexcept { size_ = 0; }
    bool push(int64_t v) noexcept {
        if (size_ >= cap_ && !reserve(cap_ ? cap_ * 2 : 64)) return false;
        data_[size_++] = v;
        return true;
    }
    void release() noexcept {
        std::free(data_);
        data_ = nullptr;
        size_ = 0;
        cap_ = 0;
    }

private:
    int64_t* data_{nullptr};
    int64_t size_{0};
    int64_t cap_{0};
};

struct TickFrameView {
    const TickSchema* schema{nullptr};
    const int64_t* cols[kTickMaxColumns]{};
    int64_t rows{0};

    int find(const char* name) const noexcept { return schema ? schema->find(name) : -1; }
    bool valid() const noexcept {
        if (!schema || !schema->valid() || rows < 0) return false;
        for (uint16_t c = 0; c < schema->ncols; ++c) {
            if (rows > 0 && !cols[c]) return false;
        }
        return true;
    }
    const int64_t* data(int c) const noexcept {
        return (c >= 0 && c < kTickMaxColumns) ? cols[c] : nullptr;
    }
    TickFrameView slice(int64_t begin, int64_t end) const noexcept {
        TickFrameView v;
        v.schema = schema;
        v.rows = 0;
        if (!valid() || end < begin) return v;
        if (begin < 0) begin = 0;
        if (end > rows) end = rows;
        if (end <= begin) return v;
        for (uint16_t c = 0; c < schema->ncols; ++c) v.cols[c] = cols[c] + begin;
        v.rows = end - begin;
        return v;
    }
};

struct TickFrame {
    TickSchema schema{};
    TickBuffer cols[kTickMaxColumns]{};
    int64_t rows{0};

    bool init(const TickSchema& s) noexcept {
        // The stored schema was validated when it was adopted, so an equal
        // incoming schema is valid too; check reuse before paying validation.
        if (schema.ncols > 0 && tickcol_schema_equal(schema, s)) {
            clear();
            return true;
        }
        if (!s.valid()) return false;
        clear();
        for (int c = 0; c < kTickMaxColumns; ++c) cols[c].release();
        schema = s;
        rows = 0;
        return true;
    }

    void clear() noexcept {
        rows = 0;
        for (uint16_t c = 0; c < schema.ncols; ++c) cols[c].set_size(0);
    }

    void release() noexcept {
        for (int c = 0; c < kTickMaxColumns; ++c) cols[c].release();
        schema = TickSchema{};
        rows = 0;
    }

    bool reserve(int64_t n) noexcept {
        if (n < 0) return false;
        for (uint16_t c = 0; c < schema.ncols; ++c) {
            if (!cols[c].reserve(n)) return false;
        }
        return true;
    }

    int64_t capacity() const noexcept {
        if (schema.ncols == 0) return 0;
        int64_t cap = cols[0].capacity();
        for (uint16_t c = 1; c < schema.ncols; ++c) {
            const int64_t v = cols[c].capacity();
            if (v < cap) cap = v;
        }
        return cap;
    }

    bool resize_rows(int64_t n) noexcept {
        if (n < rows || n < 0) return false;
        if (n > capacity() && !reserve(n)) return false;
        for (uint16_t c = 0; c < schema.ncols; ++c) cols[c].set_size(n);
        rows = n;
        return true;
    }

    bool write_row(int64_t at, const int64_t* vals) noexcept {
        if (at < 0 || at > capacity() || schema.ncols == 0) return false;
        for (uint16_t c = 0; c < schema.ncols; ++c) {
            cols[c].data()[at] = vals ? vals[c] : 0;
        }
        if (at >= rows) rows = at + 1;
        return true;
    }

    bool push_row(const int64_t* vals) noexcept {
        if (rows >= capacity()) {
            const int64_t next = capacity() ? capacity() * 2 : 1024;
            if (!reserve(next)) return false;
        }
        for (uint16_t c = 0; c < schema.ncols; ++c) cols[c].data()[rows] = vals ? vals[c] : 0;
        ++rows;
        return true;
    }

    TickFrameView view() const noexcept { return view_rows(rows); }

    TickFrameView view_rows(int64_t n) const noexcept {
        TickFrameView v;
        v.schema = &schema;
        if (n < 0) n = 0;
        if (n > rows) n = rows;
        if (n > capacity()) n = capacity();
        v.rows = n;
        for (uint16_t c = 0; c < schema.ncols; ++c) v.cols[c] = cols[c].data();
        return v;
    }
};

inline uint64_t tickcol_fnv_u64(uint64_t h, uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ull;
    return h;
}

inline uint64_t tickcol_frame_checksum(const TickFrameView& v) noexcept {
    uint64_t h = 1469598103934665603ull;
    if (!v.schema) return h;
    h = tickcol_fnv_u64(h, v.schema->ncols);
    h = tickcol_fnv_u64(h, static_cast<uint64_t>(v.rows));
    for (uint16_t c = 0; c < v.schema->ncols; ++c) {
        const int64_t* p = v.cols[c];
        if (!p) continue;
        for (int64_t i = 0; i < v.rows; ++i) h = tickcol_fnv_u64(h, static_cast<uint64_t>(p[i]));
    }
    return h;
}

} // namespace pitlane
