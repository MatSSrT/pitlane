#pragma once

// In-memory columnar compute table with a lock-free published-prefix
// contract: one writer fills preallocated aligned columns and publishes rows
// with release semantics; readers acquire the row count and query that stable
// prefix through zero-copy TickFrameView. Capacity is fixed to avoid reallocation
// on the hot path.

#include "pitlane/tickcol/columnar.hpp"

#include <atomic>
#include <cstring>

namespace pitlane {

class TickEngine {
public:
    TickEngine() = default;
    TickEngine(const TickEngine&) = delete;
    TickEngine& operator=(const TickEngine&) = delete;

    bool init(const TickSchema& schema, int64_t capacity) noexcept {
        published_.store(0, std::memory_order_relaxed);
        frame_.release();
        if (!schema.valid() || capacity <= 0) return false;
        if (!frame_.init(schema)) return false;
        if (!frame_.reserve(capacity)) return false;
        schema_ = schema;
        capacity_ = capacity;
        frame_.rows = capacity;
        for (uint16_t c = 0; c < schema.ncols; ++c) frame_.cols[c].set_size(0);
        return true;
    }

    int64_t capacity() const noexcept { return capacity_; }
    int64_t published() const noexcept { return published_.load(std::memory_order_acquire); }
    const TickSchema& schema() const noexcept { return schema_; }

    bool append_row(const int64_t* vals) noexcept {
        const int64_t at = published_.load(std::memory_order_relaxed);
        if (at < 0 || at >= capacity_) return false;
        for (uint16_t c = 0; c < schema_.ncols; ++c) frame_.cols[c].data()[at] = vals ? vals[c] : 0;
        published_.store(at + 1, std::memory_order_release);
        return true;
    }

    // Zero-copy write path for raw protocol decoders: the callback fills each
    // column slot in place at row `at`; the row becomes visible only after the
    // callback succeeds and the release publish happens.
    template <class DecodeFn>
    bool append_decoded(DecodeFn&& fn) noexcept {
        const int64_t at = published_.load(std::memory_order_relaxed);
        if (at < 0 || at >= capacity_) return false;
        if (!fn(frame_.cols, schema_.ncols, at)) return false;
        published_.store(at + 1, std::memory_order_release);
        return true;
    }

    bool append_frame(const TickFrameView& v) noexcept {
        if (!v.valid() || v.schema->ncols != schema_.ncols || !tickcol_schema_equal(*v.schema, schema_)) return false;
        const int64_t at = published_.load(std::memory_order_relaxed);
        if (v.rows < 0 || at + v.rows > capacity_) return false;
        if (v.rows > 0) {
            for (uint16_t c = 0; c < schema_.ncols; ++c) {
                std::memcpy(frame_.cols[c].data() + at, v.cols[c], static_cast<std::size_t>(v.rows) * sizeof(int64_t));
            }
        }
        published_.store(at + v.rows, std::memory_order_release);
        return true;
    }

    TickFrameView view() const noexcept {
        const int64_t n = published_.load(std::memory_order_acquire);
        return frame_.view_rows(n);
    }

    TickFrameView slice(int64_t begin, int64_t end) const noexcept { return view().slice(begin, end); }

    uint64_t checksum() const noexcept { return tickcol_frame_checksum(view()); }

    void release() noexcept {
        published_.store(0, std::memory_order_relaxed);
        frame_.release();
        schema_ = TickSchema{};
        capacity_ = 0;
    }

private:
    TickSchema schema_{};
    TickFrame frame_{};
    int64_t capacity_{0};
    alignas(64) std::atomic<int64_t> published_{0};
};

} // namespace pitlane
