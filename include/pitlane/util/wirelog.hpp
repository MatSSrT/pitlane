#pragma once

#include "pitlane/util/hint.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace pitlane {

// Inline string literal. The caller keeps the text alive until log() returns;
// log() copies the bytes into the fixed record, so nothing references the
// literal after the call and a recovery record is self-contained across
// process restarts. Array literals carry their compile-time length.
struct LogLit {
    const char* p{nullptr};
    uint32_t len{0};
};

template <std::size_t N>
constexpr uint32_t lit_len(const char (&s)[N]) noexcept {
    for (std::size_t i = 0; i < N; ++i) {
        if (s[i] == '\0') return static_cast<uint32_t>(i);
    }
    return static_cast<uint32_t>(N - 1);
}

template <std::size_t N>
PITLANE_INLINE constexpr LogLit lit(const char (&s)[N]) noexcept {
    return LogLit{s, lit_len(s)};
}
PITLANE_INLINE LogLit lit(const char* p) noexcept {
    return LogLit{p, p ? static_cast<uint32_t>(std::strlen(p)) : 0u};
}

// Event timestamp and thread id are captured by the producer before enqueueing;
// the background writer never invents time. The payload is the compact binary
// wire form: tags plus raw scalar bytes plus copied strings, never formatted on
// the hot path. The fixed header comes first so a ring slot only copies the
// bytes actually used instead of the whole 512-byte payload capacity.
struct PackedLine {
    static constexpr uint16_t Cap = 512;
    uint16_t used{0};
    uint8_t nargs{0};
    uint8_t level{2};
    uint8_t ok{1};
    uint8_t pad{0};
    uint16_t pad2{0};
    int64_t ts_ns{0};
    uint64_t seq{0};
    uint32_t tid{0};
    uint32_t checksum{0};
    uint8_t b[Cap];  // deliberately not zero-initialized: only [0, used) is ever read
    static constexpr uint16_t kHeader = 32;

    template <class T>
    void put(T v) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            append_lit(v);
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

    void put(LogLit s) noexcept { append_lit(s); }

    void put(const char* s) noexcept {
        if (!s) s = "";
        append_str(6, s, static_cast<uint32_t>(std::strlen(s)));
    }

    void put(char* s) noexcept { put(static_cast<const char*>(s)); }

private:
    void append(uint8_t tag, const void* src, std::size_t n) noexcept {
        if (!ok || src == nullptr || used + 1 + n > Cap || nargs == 255) {
            ok = 0;
            return;
        }
        b[used++] = tag;
        std::memcpy(b + used, src, n);
        used = static_cast<uint16_t>(used + n);
        ++nargs;
    }

    void append_lit(LogLit s) noexcept {
        if (!s.p) s.len = 0;
        append_str(5, s.p, s.len);
    }

    void append_str(uint8_t tag, const char* s, uint32_t len) noexcept {
        if (!ok) return;
        if (!s) len = 0;
        if (len > 65535u || used + 3u + len > Cap || nargs == 255) {
            ok = 0;
            return;
        }
        b[used++] = tag;
        const uint16_t l = static_cast<uint16_t>(len);
        std::memcpy(b + used, &l, sizeof l);
        used = static_cast<uint16_t>(used + sizeof l);
        if (l) std::memcpy(b + used, s, l);
        used = static_cast<uint16_t>(used + l);
        ++nargs;
    }
};

static_assert(offsetof(PackedLine, b) == PackedLine::kHeader, "PackedLine header layout");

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
    uint64_t recovered{0};     // records replayed from the crash recovery file
    uint64_t recovery_skipped{0};  // corrupt/incomplete recovery records skipped
    uint64_t reopens{0};       // successful file reopen after a write error
    uint64_t fsyncs{0};        // fdatasync calls when PITLANE_LOG_FSYNC is enabled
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

struct WireLogImpl;

// Async logger. log() never formats and never takes the heap. A full normal
// lane drops the line; errors/warnings use a reserved high-priority lane so
// normal traffic cannot starve failure evidence. A background writer formats
// batches, appends with write(2), rotates, tracks backpressure, wakes on an
// eventfd instead of polling, and mirrors the ring in an mmap recovery file so
// records survive a process crash. Fatal signals flush committed records with
// async-signal-safe code before the process dies.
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
    friend struct WireLogImpl;

    template <class... Ts>
    PITLANE_HOT bool log_at_ns(int64_t ts_ns, int level, Ts... xs) noexcept {
        PackedLine rec;
        rec.level = static_cast<uint8_t>(level < 0 ? 0 : (level > 255 ? 255 : level));
        rec.ts_ns = ts_ns;
        rec.tid = wire_thread_tid();
        (rec.put(xs), ...);
        if (unlikely(!rec.ok)) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            if (rec.level <= 1) high_dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const bool high = rec.level <= 1;
        if (likely(enqueue(rec, high))) return true;
        dropped_.fetch_add(1, std::memory_order_relaxed);
        if (high) high_dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    bool enqueue(PackedLine& rec, bool high) noexcept;

    std::atomic<int> min_{3};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> high_dropped_{0};
    std::atomic<uint64_t> filtered_{0};
    WireLogImpl* impl_{nullptr};
};

} // namespace pitlane
