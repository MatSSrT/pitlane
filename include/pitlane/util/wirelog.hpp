#pragma once

#include "pitlane/util/hint.hpp"
#include "pitlane/util/sendjoin.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <type_traits>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace pitlane {

// Stable literal. The pointer is stored, not copied. Only pass string literals.
struct LogLit {
    const char* p{nullptr};
};

PITLANE_INLINE LogLit lit(const char* p) noexcept { return LogLit{p}; }

// Event timestamp and thread id are captured by the producer before enqueueing;
// the background writer never invents time. The payload is the existing compact
// binary wire form: tags plus raw scalar bytes, never formatted on the hot path.
struct PackedLine {
    static constexpr std::size_t Cap = 512;
    uint8_t b[Cap]{};
    uint16_t used{1};
    uint8_t level{2};
    uint8_t ok{1};
    int64_t ts_ns{0};
    uint64_t seq{0};
    uint32_t tid{0};

    template <class T>
    void put(T v) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            append(5, &v, sizeof(LogLit));
        } else if constexpr (std::is_same<D, bool>::value) {
            int32_t x = v ? 1 : 0;
            append(0, &x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value && sizeof(D) <= 4) {
            int32_t x = static_cast<int32_t>(v);
            append(0, &x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value && sizeof(D) <= 4) {
            uint32_t x = static_cast<uint32_t>(v);
            append(1, &x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
            int64_t x = static_cast<int64_t>(v);
            append(2, &x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value) {
            uint64_t x = static_cast<uint64_t>(v);
            append(3, &x, sizeof x);
        } else if constexpr (std::is_floating_point<D>::value) {
            double x = static_cast<double>(v);
            append(4, &x, sizeof x);
        } else {
            static_assert(sizeof(D) == 0, "unsupported wire type");
        }
    }

    void put(LogLit s) noexcept { append(5, &s, sizeof s); }

    void put(const char* s) noexcept {
        if (!s) s = "";
        append(6, s, std::strlen(s) + 1);
    }

    void put(char* s) noexcept { put(static_cast<const char*>(s)); }

private:
    void append(uint8_t tag, const void* src, std::size_t n) noexcept {
        if (!ok || src == nullptr || used + 1 + n > Cap || b[0] == 255) {
            ok = 0;
            return;
        }
        b[used++] = tag;
        std::memcpy(b + used, src, n);
        used = static_cast<uint16_t>(used + n);
        ++b[0];
    }
};

struct WireLogStats {
    uint64_t published{0};
    uint64_t drained{0};
    uint64_t dropped{0};       // queue full or oversized record, normal lane
    uint64_t high_dropped{0};  // queue full or oversized record, high-priority lane
    uint64_t filtered{0};      // suppressed by the runtime level threshold
    uint64_t write_errors{0};
    uint64_t bytes_written{0};
    uint64_t batches{0};
    uint64_t high_water{0};    // maximum observed queue depth
    uint64_t queued{0};        // approximate current queue depth
    uint64_t rotations{0};
};

// Calibrated TSC wall clock: hot-path reads are a few cycles instead of a
// clock_gettime syscall path; the background writer resyncs the wall offset
// periodically. Falls back to clock_gettime if TSC calibration is unavailable.
int64_t wire_realtime_ns() noexcept;

// Cached per-thread kernel tid so the hot path never issues a syscall per line.
PITLANE_INLINE uint32_t wire_thread_tid() noexcept {
#if defined(__linux__)
    static thread_local uint32_t tid = 0;
    if (unlikely(tid == 0)) tid = static_cast<uint32_t>(::syscall(SYS_gettid));
    return tid;
#else
    return 0;
#endif
}

// Async logger. log() never formats and never takes the heap. A full normal
// lane drops the line; errors/warnings use a reserved high-priority lane so
// normal traffic cannot starve failure evidence. A background writer formats
// batches, appends with write(2), rotates, and tracks its own backpressure.
class WireLog {
public:
    static constexpr int kThread = 0;
    static constexpr int kCaller = 1;
    static constexpr uint32_t kRingCap = 8192;
    static constexpr uint32_t kHighRingCap = 1024;

    explicit WireLog(const char* path, int min_level = 3, int mode = kThread, const char* module = nullptr,
                     bool mirror_stderr = true);
    ~WireLog();

    WireLog(const WireLog&) = delete;
    WireLog& operator=(const WireLog&) = delete;

    // Runtime level threshold: 0=error, 1=warn, 2=info, 3=debug. Checked before
    // any timestamp read, sequence allocation, or payload packing.
    void set_min_level(int level) noexcept {
        min_.store(level < 0 ? 0 : (level > 3 ? 3 : level), std::memory_order_relaxed);
    }
    int min_level() const noexcept { return min_.load(std::memory_order_relaxed); }

    template <class... Ts>
    PITLANE_HOT bool log(int level, Ts... xs) noexcept {
        if (unlikely(level > min_.load(std::memory_order_relaxed))) {
            filtered_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return log_at_ns(wire_realtime_ns(), level, xs...);
    }

    // Same as log() but with a caller-supplied event timestamp in nanoseconds,
    // for paths that already read the clock for trading/audit logic.
    template <class... Ts>
    PITLANE_HOT bool log_at(int64_t ts_ns, int level, Ts... xs) noexcept {
        if (unlikely(level > min_.load(std::memory_order_relaxed))) {
            filtered_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return log_at_ns(ts_ns, level, xs...);
    }

    void pump() noexcept;
    void flush() noexcept;
    uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
    uint64_t high_dropped() const noexcept { return high_dropped_.load(std::memory_order_relaxed); }
    uint64_t filtered() const noexcept { return filtered_.load(std::memory_order_relaxed); }
    WireLogStats stats() const noexcept;

private:
    template <class... Ts>
    PITLANE_HOT bool log_at_ns(int64_t ts_ns, int level, Ts... xs) noexcept {
        PackedLine rec;
        rec.level = static_cast<uint8_t>(level < 0 ? 0 : (level > 255 ? 255 : level));
        rec.ts_ns = ts_ns;
        rec.tid = wire_thread_tid();
        rec.seq = next_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
        (rec.put(xs), ...);
        if (unlikely(!rec.ok)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            if (rec.level <= 1) high_dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Errors and warnings have a dedicated lane, so an info/debug storm
        // cannot evict failure evidence. If the high lane is full, fall back to
        // the normal lane before dropping.
        const bool high = rec.level <= 1;
        if (high && high_ring_ && high_ring_->try_push(rec)) {
            published_.fetch_add(1, std::memory_order_release);
            return true;
        }
        if (ring_ && ring_->try_push(rec)) {
            published_.fetch_add(1, std::memory_order_release);
            return true;
        }
        dropped_.fetch_add(1, std::memory_order_relaxed);
        if (high) high_dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void drain(bool force_all) noexcept;
    bool open_file() noexcept;
    void close_file() noexcept;
    void rotate() noexcept;
    void write_bytes(const char* data, std::size_t n) noexcept;
    void emit_stats_line(bool final) noexcept;
    static void* thread_main(void* self);

    int min_storage_{3};
    std::atomic<int> min_{3};
    int mode_{kThread};
    int fd_{-1};
    bool mirror_stderr_{true};
    char path_[512]{};
    char module_[40]{};
    uint32_t pid_{0};
    uint64_t max_bytes_{64ull * 1024ull * 1024ull};
    int rotate_keep_{5};
    uint64_t file_bytes_{0};
    uint64_t last_stats_us_{0};
    uint64_t last_stats_dropped_{0};
    uint64_t last_stats_errors_{0};
    SendJoinRing<PackedLine, kRingCap>* ring_{nullptr};
    SendJoinRing<PackedLine, kHighRingCap>* high_ring_{nullptr};
    void* thr_{nullptr};
    std::atomic<uint64_t> published_{0};
    std::atomic<uint64_t> drained_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> high_dropped_{0};
    std::atomic<uint64_t> filtered_{0};
    std::atomic<uint64_t> write_errors_{0};
    std::atomic<uint64_t> bytes_written_{0};
    std::atomic<uint64_t> batches_{0};
    std::atomic<uint64_t> high_water_{0};
    std::atomic<uint64_t> rotations_{0};
    std::atomic<uint64_t> next_seq_{0};
    std::atomic<uint8_t> running_{0};
    uint8_t thr_on_{0};
};

} // namespace pitlane
