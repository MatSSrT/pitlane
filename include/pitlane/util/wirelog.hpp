#pragma once

#include "pitlane/util/hint.hpp"
#include "pitlane/util/numeric.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif
#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(__i386__))
#include <nmmintrin.h>
#endif
#if defined(__SSE2__) && defined(__x86_64__)
#include <emmintrin.h>
#endif
#if defined(__AVX2__) && defined(__x86_64__)
#include <immintrin.h>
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
    uint16_t used;
    uint8_t nargs;
    uint8_t level;
    uint8_t ok;
    uint8_t pad;
    uint16_t pad2;
    int64_t ts_ns;
    uint64_t seq;
    uint32_t tid;
    uint32_t checksum;
    uint8_t b[Cap];  // deliberately not zero-initialized: only [0, used) is ever read
    static constexpr uint16_t kHeader = 32;

    PITLANE_INLINE void init(uint8_t lvl, int64_t ts, uint32_t thread_id) noexcept {
        used = 0;
        nargs = 0;
        level = lvl;
        ok = 1;
        pad = 0;
        pad2 = 0;
        ts_ns = ts;
        seq = 0;
        tid = thread_id;
        checksum = 0;
    }

    template <class T>
    PITLANE_INLINE void put(T v) noexcept {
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

    PITLANE_INLINE void put(LogLit s) noexcept { append_lit(s); }

    PITLANE_INLINE void put(const char* s) noexcept {
        if (!s) s = "";
        append_str(6, s, static_cast<uint32_t>(std::strlen(s)));
    }

    PITLANE_INLINE void put(char* s) noexcept { put(static_cast<const char*>(s)); }

private:
    PITLANE_INLINE void append(uint8_t tag, const void* src, std::size_t n) noexcept {
        if (unlikely(!ok || used + 1 + n > Cap)) {
            ok = 0;
            return;
        }
        b[used] = tag;
        std::memcpy(b + used + 1, src, n);
        used = static_cast<uint16_t>(used + 1 + n);
        ++nargs;
    }

    PITLANE_INLINE void append_lit(LogLit s) noexcept {
        append_str(5, s.p, s.len);
    }

    PITLANE_INLINE void append_str(uint8_t tag, const char* s, uint32_t len) noexcept {
        if (unlikely(!ok || used + 3u + len > Cap)) {
            ok = 0;
            return;
        }
        b[used] = tag;
        const uint16_t l = static_cast<uint16_t>(len);
        std::memcpy(b + used + 1, &l, sizeof l);
        if (l) std::memcpy(b + used + 3, s, l);
        used = static_cast<uint16_t>(used + 3u + l);
        ++nargs;
    }
};

static_assert(offsetof(PackedLine, b) == PackedLine::kHeader, "PackedLine header layout");
static_assert(sizeof(PackedLine) == 544, "PackedLine size");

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

// ---- calibrated wall clock shared with the inline hot path ----

struct WireClockState {
    std::atomic<uint8_t> ready{0};
    std::atomic<int64_t> base_wall_ns{0};
    uint64_t base_tsc{0};
    uint64_t mult{0};  // nanoseconds per cycle scaled by 2^32
    int64_t base_ns{0};
};

extern WireClockState g_wire_clock;

int64_t wire_sys_realtime_ns() noexcept;

// Hot-path wall time: one rdtsc plus a fixed 32-bit multiply-shift against the
// startup calibration; the background writer refreshes the wall base. Falls
// back to clock_gettime if TSC calibration is unavailable.
PITLANE_HOT PITLANE_INLINE uint64_t wire_tsc_ticks() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    unsigned lo = 0;
    unsigned hi = 0;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
#else
    return static_cast<uint64_t>(wire_sys_realtime_ns());
#endif
}

PITLANE_HOT PITLANE_INLINE int64_t wire_ticks_to_ns(uint64_t tsc) noexcept {
    if (likely(g_wire_clock.ready.load(std::memory_order_acquire) != 0)) {
        const uint64_t base = g_wire_clock.base_tsc;
        if (likely(tsc >= base)) {
            const uint64_t delta = tsc - base;
            const Wide prod = mul_wide(delta, g_wire_clock.mult);
            const uint64_t lo2 = prod.lo + (1ull << 31);
            const uint64_t hi2 = prod.hi + (lo2 < prod.lo ? 1ull : 0ull);
            if (likely((hi2 >> 32) == 0)) {
                const uint64_t rel = (lo2 >> 32) | (hi2 << 32);
                return g_wire_clock.base_wall_ns.load(std::memory_order_relaxed) +
                       static_cast<int64_t>(rel);
            }
        }
    }
    return wire_sys_realtime_ns();
}

PITLANE_HOT PITLANE_INLINE int64_t wire_realtime_ns() noexcept {
    if (likely(g_wire_clock.ready.load(std::memory_order_acquire) != 0)) {
        return wire_ticks_to_ns(wire_tsc_ticks());
    }
    return wire_sys_realtime_ns();
}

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

// ---- sharded packed rings ----
//
// Normal records go to a per-thread shard: one writer, plain release stores,
// no CAS and no shared counters. The high-priority lane and the overflow lane
// (more than 16 producing threads) use an MPSC reservation on the same layout.
// A ring entry is [8-byte stamp][PackedLine header + used payload][pad to 8].
// The stamp holds the absolute entry position + 1 and is published release
// after the payload; the consumer only advances head after write(2) succeeds.
// Records never straddle the shard boundary: positions whose remaining space is
// below the worst-case record size wrap to the next boundary, which both the
// producer, the consumer, and recovery derive from the position alone.

struct alignas(kCacheLine) WireLogShardMeta {
    // tail and published are both updated by the producer on every record, so
    // they share one cache line; the consumer only reads tail and writes head
    // on the next line, and the producer reads head only when the shard fills.
    uint64_t tail;
    uint64_t published;
    uint64_t pad0[6];
    uint64_t head;
    uint64_t pad1[7];
    uint64_t pad2[8];
};
static_assert(sizeof(WireLogShardMeta) == 3 * kCacheLine, "shard meta layout");

inline constexpr uint32_t kWireNormalShards = 16;
inline constexpr uint32_t kWireHighShard = 16;
inline constexpr uint32_t kWireOverflowShard = 17;
inline constexpr uint32_t kWireShards = 18;
inline constexpr uint32_t kWireShardBytes = 256u * 1024u;
inline constexpr uint32_t kWireMaxRecord = 552;  // 8 stamp + 32 header + 512 payload
inline constexpr uint32_t kWireSlots = 64;

PITLANE_INLINE uint64_t wire_load_acq(const uint64_t* p) noexcept {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
PITLANE_INLINE uint64_t wire_load_rlx(const uint64_t* p) noexcept {
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}
PITLANE_INLINE void wire_store_rel(uint64_t* p, uint64_t v) noexcept {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
PITLANE_INLINE void wire_store_rlx(uint64_t* p, uint64_t v) noexcept {
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}

PITLANE_INLINE void wire_bump(std::atomic<uint64_t>* p, uint8_t excl) noexcept {
    if (likely(excl != 0)) {
        p->store(p->load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    } else {
        p->fetch_add(1, std::memory_order_relaxed);
    }
}

// ---- CRC32C checksum of the record header (28 bytes) plus payload ----
// Hardware CRC32C when SSE4.2 is available; byte table otherwise. Same
// algorithm on the producer, the recovery scanner, and the crash flush.

struct WireCrcTable {
    uint32_t t[256];
    constexpr WireCrcTable() : t{} {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u)));
            t[i] = c;
        }
    }
};
inline constexpr WireCrcTable kWireCrcTable{};

PITLANE_INLINE uint32_t wire_crc_update(uint32_t crc, const void* data, std::size_t n) noexcept {
    const uint8_t* p = static_cast<const uint8_t*>(data);
#if defined(__SSE4_2__) && defined(__x86_64__)
    uint64_t c = crc;
    while (n >= 8) {
        uint64_t v = 0;
        std::memcpy(&v, p, 8);
        c = _mm_crc32_u64(c, v);
        p += 8;
        n -= 8;
    }
    if (n >= 4) {
        uint32_t v = 0;
        std::memcpy(&v, p, 4);
        c = _mm_crc32_u32(static_cast<uint32_t>(c), v);
        p += 4;
        n -= 4;
    }
    if (n >= 2) {
        uint16_t v = 0;
        std::memcpy(&v, p, 2);
        c = _mm_crc32_u16(static_cast<uint32_t>(c), v);
        p += 2;
        n -= 2;
    }
    if (n >= 1) c = _mm_crc32_u8(static_cast<uint32_t>(c), *p);
    return static_cast<uint32_t>(c);
#else
    while (n > 0) {
        crc = kWireCrcTable.t[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
        --n;
    }
    return crc;
#endif
}

PITLANE_INLINE uint32_t wire_record_crc(const PackedLine* rec) noexcept {
    const uint8_t* h = reinterpret_cast<const uint8_t*>(rec);
    uint32_t crc = wire_crc_update(0u, h, 28u);
    return wire_crc_update(crc, rec->b, rec->used <= PackedLine::Cap ? rec->used : PackedLine::Cap);
}

// Copies the record header and the payload rounded up to the ring's 8-byte
// entry padding. Both sides are sized for the padded length, so the copy never
// touches the next entry and avoids a libc memcpy call on the hot path.
PITLANE_INLINE void wire_copy_record(uint8_t* dst, const PackedLine& src, uint32_t used) noexcept {
    const uint32_t n = 32u + ((used + 7u) & ~7u);
    const uint8_t* s = reinterpret_cast<const uint8_t*>(&src);
#if defined(__AVX2__) && defined(__x86_64__)
    uint32_t off = 0;
    for (; off + 32u <= n; off += 32u) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + off), v);
    }
    if (off < n) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + n - 32u));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + n - 32u), v);
    }
#elif defined(__SSE2__) && defined(__x86_64__)
    uint32_t off = 0;
    for (; off + 16u <= n; off += 16u) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + off));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off), v);
    }
    if (off < n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + n - 16u));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + n - 16u), v);
    }
#else
    std::memcpy(dst, s, n);
#endif
}

// ---- per-thread context cached in thread-local storage ----

struct WireLog;
struct WireLogImpl;

struct WireLogThreadCtx {
    WireLog* owner;
    uint64_t gen;
    WireLogShardMeta* meta;
    uint8_t* data;
    uint64_t tail;
    uint64_t head_cache;
    uint64_t seq_next;
    uint64_t seq_end;
    uint32_t tid;
    uint32_t shard;
    uint8_t exclusive;
    uint8_t shared_shard;
    std::atomic<uint64_t>* filtered;
    std::atomic<uint64_t>* dropped;
    std::atomic<uint64_t>* high_dropped;
    std::atomic<uint64_t>* next_seq;
    std::atomic<uint8_t>* sleeping;
};

struct WireLogTls {
    uint64_t gen;
    WireLogThreadCtx* ctx;
    std::atomic<uint64_t>* filtered;
    uint8_t exclusive;
    uint32_t cursor;
    WireLogThreadCtx slots[4];
};

inline thread_local WireLogTls g_wire_tls;

WireLogThreadCtx* wire_attach_ctx(WireLog* log) noexcept;

struct WireLogHot {
    alignas(kCacheLine) std::atomic<uint8_t> sleeping{0};
    std::atomic<uint8_t> thr_active{0};
    uint8_t mode{0};
    int wake_wr{-1};
    uint64_t gen{0};
    std::atomic<uint64_t>* next_seq{nullptr};
    std::atomic<uint64_t>* dropped_overflow{nullptr};
    std::atomic<uint64_t>* filtered_overflow{nullptr};
    std::atomic<uint64_t>* high_dropped{nullptr};
    std::atomic<uint64_t> dropped_slots[kWireSlots]{};
    std::atomic<uint64_t> filtered_slots[kWireSlots]{};
    std::atomic<uint32_t> next_slot{0};
    std::atomic<uint32_t> active_mask{0};
    WireLogShardMeta* shards{nullptr};
    uint8_t* data{nullptr};
};

bool wire_enqueue_slow(WireLog* log, WireLogThreadCtx* ctx, PackedLine& rec, bool high) noexcept;
void wire_notify(WireLog* log) noexcept;

// Async logger. log() packs binary arguments into a per-thread shard ring and
// never formats, allocates, or takes a lock. A full lane drops the line;
// errors/warnings use a reserved high-priority lane so normal traffic cannot
// starve failure evidence. A background writer formats batches, appends with
// write(2), rotates, tracks backpressure, spins briefly before sleeping on an
// eventfd, and mirrors the rings in an mmap recovery file so records survive a
// process crash. Fatal signals flush committed records with async-signal-safe
// code before the process dies.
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
    PITLANE_HOT PITLANE_INLINE bool log(int level, Ts... xs) noexcept {
        if (unlikely(level > min_.load(std::memory_order_relaxed))) {
            note_filtered();
            return false;
        }
        if (likely(g_wire_clock.ready.load(std::memory_order_acquire) != 0)) {
            return log_at_impl(wire_tsc_ticks(), level, 1, xs...);
        }
        return log_at_impl(wire_sys_realtime_ns(), level, 0, xs...);
    }

    // Same as log() but with a caller-supplied event timestamp in nanoseconds,
    // for paths that already read the clock for trading/audit logic.
    template <class... Ts>
    PITLANE_HOT PITLANE_INLINE bool log_at(int64_t ts_ns, int level, Ts... xs) noexcept {
        if (unlikely(level > min_.load(std::memory_order_relaxed))) {
            note_filtered();
            return false;
        }
        return log_at_impl(ts_ns, level, 0, xs...);
    }

    void pump() noexcept;
    void flush() noexcept;
    uint64_t dropped() const noexcept;
    uint64_t high_dropped() const noexcept;
    uint64_t filtered() const noexcept;
    WireLogStats stats() const noexcept;

private:
    friend struct WireLogImpl;
    friend WireLogThreadCtx* wire_attach_ctx(WireLog* log) noexcept;
    friend bool wire_enqueue_slow(WireLog* log, WireLogThreadCtx* ctx, PackedLine& rec, bool high) noexcept;
    friend void wire_notify(WireLog* log) noexcept;

    PITLANE_HOT PITLANE_INLINE WireLogThreadCtx* tls_ctx() noexcept {
        if (likely(g_wire_tls.gen == gen_)) return g_wire_tls.ctx;
        return wire_attach_ctx(this);
    }

    PITLANE_HOT PITLANE_INLINE void note_filtered() noexcept {
        if (unlikely(!hot_)) return;
        if (likely(g_wire_tls.gen == gen_)) {
            wire_bump(g_wire_tls.filtered, g_wire_tls.exclusive);
            return;
        }
        WireLogThreadCtx* ctx = wire_attach_ctx(this);
        if (ctx) wire_bump(ctx->filtered, ctx->exclusive);
    }

    template <class... Ts>
    PITLANE_HOT PITLANE_INLINE bool log_at_impl(int64_t ts, int level, uint8_t raw_tsc, Ts... xs) noexcept {
        if (unlikely(!hot_)) return false;
        WireLogThreadCtx* ctx = tls_ctx();
        const uint8_t lvl = static_cast<uint8_t>(level < 0 ? 0 : (level > 255 ? 255 : level));
        PackedLine rec;
        rec.init(lvl, ts, ctx->tid);
        rec.pad = raw_tsc;
        (rec.put(xs), ...);
        if (unlikely(!rec.ok)) {
            note_drop(ctx, level <= 1);
            return false;
        }
        if (unlikely(level <= 1 || ctx->shared_shard != 0)) return wire_enqueue_slow(this, ctx, rec, level <= 1);
        if (unlikely(ctx->seq_next >= ctx->seq_end)) refill_seq(ctx);
        rec.seq = ctx->seq_next++;
        rec.checksum = wire_record_crc(&rec);
        const uint32_t used = rec.used;
        const uint32_t size = 40u + ((used + 7u) & ~7u);
        WireLogShardMeta* meta = ctx->meta;
        uint64_t tail = ctx->tail;
        uint64_t head = ctx->head_cache;
        if (unlikely(tail - head + size > kWireShardBytes)) {
            head = wire_load_acq(&meta->head);
            ctx->head_cache = head;
            if (unlikely(tail - head + size > kWireShardBytes)) {
                note_drop(ctx, false);
                return false;
            }
        }
        uint32_t off = static_cast<uint32_t>(tail & (kWireShardBytes - 1u));
        if (unlikely(off + kWireMaxRecord > kWireShardBytes)) {
            tail += kWireShardBytes - off;
            off = 0;
            if (unlikely(tail - head + size > kWireShardBytes)) {
                head = wire_load_acq(&meta->head);
                ctx->head_cache = head;
                if (unlikely(tail - head + size > kWireShardBytes)) {
                    note_drop(ctx, false);
                    return false;
                }
            }
        }
        uint8_t* entry = ctx->data + off;
        wire_copy_record(entry + 8, rec, used);
        __atomic_store_n(reinterpret_cast<uint64_t*>(entry), tail + 1, __ATOMIC_RELEASE);
        wire_store_rel(&meta->tail, tail + size);
        ctx->tail = tail + size;
        wire_store_rlx(&meta->published, wire_load_rlx(&meta->published) + 1);
        if (unlikely(ctx->sleeping->load(std::memory_order_seq_cst) != 0)) wire_notify(this);
        return true;
    }

    static PITLANE_NOINLINE void note_drop(WireLogThreadCtx* ctx, bool high) noexcept;
    static PITLANE_NOINLINE void refill_seq(WireLogThreadCtx* ctx) noexcept;

    std::atomic<int> min_{3};
    uint64_t gen_{0};
    WireLogImpl* impl_{nullptr};
    WireLogHot* hot_{nullptr};
};

}  // namespace pitlane
