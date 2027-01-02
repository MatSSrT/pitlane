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
    uint32_t reserved{0};
    uint64_t hash{0};  // compile-time FNV-1a; 0 means inline-only runtime literal
};

template <std::size_t N>
constexpr uint32_t lit_len(const char (&s)[N]) noexcept {
    for (std::size_t i = 0; i < N; ++i) {
        if (s[i] == '\0') return static_cast<uint32_t>(i);
    }
    return static_cast<uint32_t>(N - 1);
}

constexpr uint64_t lit_hash(const char* p, uint32_t len) noexcept {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(p[i]);
        h *= 1099511628211ull;
    }
    return h == 0 ? 1ull : h;
}

template <std::size_t N>
PITLANE_INLINE constexpr LogLit lit(const char (&s)[N]) noexcept {
    const uint32_t len = lit_len(s);
    return LogLit{s, len, 0u, lit_hash(s, len)};
}
PITLANE_INLINE LogLit lit_cstr(const char* p) noexcept {
    return LogLit{p, p ? static_cast<uint32_t>(std::strlen(p)) : 0u, 0u, 0ull};
}

// Event timestamp and thread id are captured by the producer before enqueueing;
// the background writer never invents time. The payload is the compact binary
// wire form: tags plus raw scalar bytes plus copied strings, never formatted on
// the hot path. The fixed header comes first so a ring slot only copies the
// bytes actually used instead of the whole 512-byte payload capacity.
struct PackedLine {
    static constexpr uint16_t Cap = 512;
    static constexpr uint16_t kHeader = 28;
    int64_t ts_ns;
    uint64_t seq;
    uint32_t tid;
    uint32_t checksum;
    uint16_t used;
    uint8_t nargs;
    // flags: bits 0-1 level, bit 2 ok, bit 3 raw TSC timestamp
    uint8_t flags;
    uint8_t b[Cap];  // deliberately not zero-initialized: only [0, used) is ever read

    PITLANE_INLINE bool is_ok() const noexcept { return (flags & 4u) != 0; }
    PITLANE_INLINE void clear_ok() noexcept { flags = static_cast<uint8_t>(flags & ~4u); }
    PITLANE_INLINE uint8_t level_val() const noexcept { return static_cast<uint8_t>(flags & 3u); }
    PITLANE_INLINE bool raw_tsc() const noexcept { return (flags & 8u) != 0; }
    PITLANE_INLINE void set_raw_tsc(bool v) noexcept {
        if (v) flags = static_cast<uint8_t>(flags | 8u);
        else flags = static_cast<uint8_t>(flags & ~8u);
    }

    PITLANE_INLINE void init(uint8_t lvl, int64_t ts, uint32_t thread_id) noexcept {
        const uint32_t f = (static_cast<uint32_t>(lvl & 3u) | 4u) << 24;
        std::memcpy(&used, &f, sizeof f);
        checksum = 0;
        tid = thread_id;
        ts_ns = ts;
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
            append(8, &x, sizeof x);
        } else {
            static_assert(sizeof(D) == 0, "unsupported wire type");
        }
    }

    PITLANE_INLINE void put(LogLit s) noexcept { append_lit(s); }

    PITLANE_INLINE void append_lit_ref(uint16_t id) noexcept {
        if (unlikely(!is_ok() || used + 2u > Cap)) {
            clear_ok();
            return;
        }
        b[used] = static_cast<uint8_t>(0x80u | ((id >> 8) & 0x03u));
        b[used + 1] = static_cast<uint8_t>(id & 0xFFu);
        used = static_cast<uint16_t>(used + 2u);
        ++nargs;
    }

    PITLANE_INLINE void put(const char* s) noexcept {
        if (!s) s = "";
        append_str(s, static_cast<uint32_t>(std::strlen(s)));
    }

    PITLANE_INLINE void put(char* s) noexcept { put(static_cast<const char*>(s)); }

private:
    PITLANE_INLINE void append(uint8_t tag, const void* src, std::size_t n) noexcept {
        if (unlikely(!is_ok() || used + 1u + n > Cap)) {
            clear_ok();
            return;
        }
        b[used] = tag;
        std::memcpy(b + used + 1, src, n);
        used = static_cast<uint16_t>(used + 1u + n);
        ++nargs;
    }

    PITLANE_INLINE void append_lit(LogLit s) noexcept { append_str(s.p, s.len); }

    PITLANE_INLINE void append_str(const char* s, uint32_t len) noexcept {
        if (len <= 63u) {
            if (unlikely(!is_ok() || used + 1u + len > Cap)) {
                clear_ok();
                return;
            }
            b[used] = static_cast<uint8_t>(0x40u | len);
            if (len) std::memcpy(b + used + 1, s, len);
            used = static_cast<uint16_t>(used + 1u + len);
        } else {
            if (unlikely(!is_ok() || used + 3u + len > Cap)) {
                clear_ok();
                return;
            }
            b[used] = 9;
            const uint16_t l = static_cast<uint16_t>(len);
            std::memcpy(b + used + 1, &l, sizeof l);
            if (l) std::memcpy(b + used + 3, s, l);
            used = static_cast<uint16_t>(used + 3u + l);
        }
        ++nargs;
    }
};

// Compact payload writer for the inline hot path. It encodes the same bytes
// as PackedLine::put but keeps the cursor and argument count in registers and
// writes directly into a ring slot (or a stack record on the slow lanes), so
// the hot path never builds a stack record and copies it afterwards.
struct WirePacker {
    uint8_t* p;
    uint32_t used;
    uint16_t nargs;
    uint8_t ok;
    uint8_t pad;

    PITLANE_INLINE void fail() noexcept {
        ok = 0;
        used = PackedLine::Cap + 1u;
    }
    PITLANE_INLINE void append(uint8_t tag, const void* src, uint32_t n) noexcept {
        // A failed pack parks the cursor past Cap, so the remaining appends
        // fail on the same single comparison without checking ok again.
        if (unlikely(used > PackedLine::Cap - 1u - n)) {
            fail();
            return;
        }
        p[used] = tag;
        std::memcpy(p + used + 1, src, n);
        used += 1u + n;
        ++nargs;
    }
    PITLANE_INLINE void append_ref(uint16_t ref) noexcept {
        if (unlikely(used > PackedLine::Cap - 2u)) {
            fail();
            return;
        }
        std::memcpy(p + used, &ref, sizeof ref);
        used += 2u;
        ++nargs;
    }
    PITLANE_INLINE void append_str(const char* s, uint32_t len) noexcept {
        if (len <= 63u) {
            if (unlikely(used > PackedLine::Cap - 1u || len > PackedLine::Cap - used - 1u)) {
                fail();
                return;
            }
            p[used] = static_cast<uint8_t>(0x40u | len);
            if (len) std::memcpy(p + used + 1, s, len);
            used += 1u + len;
        } else {
            if (unlikely(used > PackedLine::Cap - 3u || len > PackedLine::Cap - used - 3u)) {
                fail();
                return;
            }
            p[used] = 9;
            const uint16_t l = static_cast<uint16_t>(len);
            std::memcpy(p + used + 1, &l, sizeof l);
            if (l) std::memcpy(p + used + 3, s, l);
            used += 3u + l;
        }
        ++nargs;
    }
    // Unchecked variants for the fast lane: the caller has already verified
    // that the summed encoded size of every argument fits in the payload, so
    // each argument is written without a per-argument bounds branch.
    PITLANE_INLINE void append_nc(uint8_t tag, const void* src, uint32_t n) noexcept {
        p[used] = tag;
        std::memcpy(p + used + 1, src, n);
        used += 1u + n;
        ++nargs;
    }
    PITLANE_INLINE void append_ref_nc(uint16_t ref) noexcept {
        std::memcpy(p + used, &ref, sizeof ref);
        used += 2u;
        ++nargs;
    }
    PITLANE_INLINE void append_str_nc(const char* s, uint32_t len) noexcept {
        if (len <= 63u) {
            p[used] = static_cast<uint8_t>(0x40u | len);
            if (len) std::memcpy(p + used + 1, s, len);
            used += 1u + len;
        } else {
            p[used] = 9;
            const uint16_t l = static_cast<uint16_t>(len);
            std::memcpy(p + used + 1, &l, sizeof l);
            if (l) std::memcpy(p + used + 3, s, l);
            used += 3u + l;
        }
        ++nargs;
    }
    // Runtime-length string for the fast lane: reserves `reserve` bytes for the
    // fixed-size arguments that follow, so a failure never lets later unchecked
    // writes pass the payload end; the whole call then falls back to log_slow.
    PITLANE_INLINE void append_str_fast(const char* s, uint32_t reserve) noexcept {
        const uint32_t len = static_cast<uint32_t>(std::strlen(s));
        const uint64_t need = (len <= 63u ? 1ull : 3ull) + len + reserve;
        if (unlikely(len > 65535u || need > PackedLine::Cap || used > PackedLine::Cap - need)) {
            ok = 0;
            return;
        }
        append_str_nc(s, len);
    }

    template <class T>
    PITLANE_INLINE void put(T v) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, bool>::value) {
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
            append(8, &x, sizeof x);
        } else {
            static_assert(sizeof(D) == 0, "unsupported wire type");
        }
    }
};

PITLANE_INLINE constexpr uint32_t wire_entry_size(uint32_t used) noexcept {
    return (8u + ((PackedLine::kHeader + used + 7u) & ~7u) + 63u) & ~63u;
}
static_assert(offsetof(PackedLine, used) == 24 && offsetof(PackedLine, nargs) == 26 &&
                  offsetof(PackedLine, flags) == 27,
              "PackedLine tail header layout");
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
    // Mirror of the logger sleep state on the producer's hot line, so the hot
    // path checks it without touching a separate shared cache line.
    uint64_t sleeping;
    uint64_t pad0[5];
    uint64_t head;
    uint64_t pad1[7];
    uint64_t notify;  // tail position announced to the backend every few records
    uint64_t pad2[7];
};
static_assert(sizeof(WireLogShardMeta) == 3 * kCacheLine, "shard meta layout");

inline constexpr uint32_t kWireNormalShards = 16;
inline constexpr uint32_t kWireHighShard = 16;
inline constexpr uint32_t kWireOverflowShard = 17;
inline constexpr uint32_t kWireShards = 18;
inline constexpr uint32_t kWireShardBytes = 256u * 1024u;
inline constexpr uint32_t kWireMaxRecord = 576;  // max entry rounded to a 64-byte cache line
inline constexpr uint32_t kWireSlots = 64;

// Interned literal table persisted in the recovery sidecar. Records reference
// compile-time literals by a 16-bit id instead of copying their text into
// every ring entry, which keeps the hot-path record small while recovery in a
// new process still resolves the original text.
inline constexpr uint32_t kWireLitSlots = 1024;
inline constexpr uint32_t kWireLitArenaBytes = 240u * 1024u;
inline constexpr uint32_t kWireLitMaxLen = 128;
inline constexpr uint32_t kWireLitCacheSize = 16;
inline constexpr uint16_t kWireLitInline = 0xFFFFu;
inline constexpr uint32_t kWireLitMagic = 0x574c4c54u;  // WLLT

struct WireLitEntry {
    uint64_t hash;
    uint32_t off;
    uint16_t len;
    uint16_t flags;
};
static_assert(sizeof(WireLitEntry) == 16, "literal entry layout");

struct alignas(kCacheLine) WireLitHeader {
    uint32_t magic;
    uint32_t count;
    uint32_t arena_used;
    uint32_t reserved;
    uint64_t pad[6];
};
static_assert(sizeof(WireLitHeader) == kCacheLine, "literal header layout");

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
    // Header layout: ts/seq/tid/checksum/used/nargs/flags; skip checksum bytes
    // (offset 20..23) so the checksum field itself is not part of the digest.
    uint32_t crc = wire_crc_update(0u, h, 20u);
    crc = wire_crc_update(crc, h + 24, 4u);
    return wire_crc_update(crc, rec->b, rec->used <= PackedLine::Cap ? rec->used : PackedLine::Cap);
}

// Copies the record header and the payload rounded up to the ring's 8-byte
// entry padding. Both sides are sized for the padded length, so the copy never
// touches the next entry and avoids a libc memcpy call on the hot path.
PITLANE_INLINE void wire_copy_record(uint8_t* dst, const PackedLine& src, uint32_t used) noexcept {
    const uint32_t n = (PackedLine::kHeader + used + 7u) & ~7u;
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

class WireLog;
struct WireLogImpl;

// Direct-mapped literal cache entry packed into 8 bytes: high 48 bits hold the
// literal hash fingerprint (top bit forced set so zero means empty), low 16
// bits hold the packed 2-byte wire reference. A slot also contributes its own
// index bits, so a hit matches 51 hash bits.
PITLANE_INLINE uint32_t wire_lit_slot8(uint64_t hash) noexcept {
    return static_cast<uint32_t>(hash >> 12) & 7u;
}
PITLANE_INLINE uint32_t wire_lit_slot16(uint64_t hash) noexcept {
    return static_cast<uint32_t>(hash >> 12) & (kWireLitCacheSize - 1u);
}
PITLANE_INLINE uint64_t wire_lit_key(uint64_t hash) noexcept {
    return (hash >> 16) | (1ull << 47);
}

struct WireLogThreadCtx {
    // First cache line: every field read or written by the log() hot path.
    WireLogShardMeta* meta;
    uint8_t* data;
    uint64_t tail;
    uint64_t head_cache;
    uint64_t seq_next;
    uint64_t seq_end;
    uint32_t tid;
    uint8_t use_tsc;
    uint8_t shared_shard;
    uint8_t exclusive;
    uint8_t pad0;
    // Cold fields (attach, refill, drops, literal cache) follow.
    WireLog* owner;
    uint64_t gen;
    uint32_t shard;
    uint32_t notify_count;
    std::atomic<uint64_t>* filtered;
    std::atomic<uint64_t>* dropped;
    std::atomic<uint64_t>* high_dropped;
    std::atomic<uint64_t>* next_seq;
    uint32_t notify_pad;
    // One-line primary cache for the hottest literals; a wider secondary cache
    // absorbs misses before they reach the locked literal table.
    alignas(64) uint64_t lit_primary[8];
    uint64_t lit_secondary[kWireLitCacheSize];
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
        if (likely(level <= min_.load(std::memory_order_relaxed))) {
            if (unlikely(!hot_)) return false;
            WireLogThreadCtx* ctx = tls_ctx();
            if (unlikely(!ctx)) return false;
            if (likely(ctx->use_tsc != 0)) return log_at_impl(ctx, wire_tsc_ticks(), level, 1, xs...);
            return log_at_impl(ctx, wire_sys_realtime_ns(), level, 0, xs...);
        }
        note_filtered();
        return false;
    }

    // Same as log() but with a caller-supplied event timestamp in nanoseconds,
    // for paths that already read the clock for trading/audit logic.
    template <class... Ts>
    PITLANE_HOT PITLANE_INLINE bool log_at(int64_t ts_ns, int level, Ts... xs) noexcept {
        if (unlikely(level > min_.load(std::memory_order_relaxed))) {
            note_filtered();
            return false;
        }
        if (unlikely(!hot_)) return false;
        WireLogThreadCtx* ctx = tls_ctx();
        if (unlikely(!ctx)) return false;
        return log_at_impl(ctx, ts_ns, level, 0, xs...);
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
        if (likely(g_wire_tls.gen == gen_)) {
            wire_bump(g_wire_tls.filtered, g_wire_tls.exclusive);
            return;
        }
        WireLogThreadCtx* ctx = wire_attach_ctx(this);
        if (ctx) wire_bump(ctx->filtered, ctx->exclusive);
    }

    template <class... Ts>
    PITLANE_HOT PITLANE_INLINE bool log_at_impl(WireLogThreadCtx* ctx, int64_t ts, int level, uint8_t raw_tsc,
                                                Ts... xs) noexcept {
        if (unlikely(level <= 1 || ctx->shared_shard != 0)) {
            return log_slow(ctx, ts, level, raw_tsc, xs...);
        }
        // Normal lane: reserve the slot first and encode the payload straight
        // into the ring entry. Nothing becomes visible until the entry stamp
        // and the shard tail are released below.
        WireLogShardMeta* meta = ctx->meta;
        uint64_t tail = ctx->tail;
        uint64_t head = ctx->head_cache;
        if (unlikely(tail - head + kWireMaxRecord > kWireShardBytes)) {
            head = wire_load_acq(&meta->head);
            ctx->head_cache = head;
            if (unlikely(tail - head + kWireMaxRecord > kWireShardBytes)) {
                note_drop(ctx, false);
                return false;
            }
        }
        uint32_t off = static_cast<uint32_t>(tail & (kWireShardBytes - 1u));
        if (unlikely(off + kWireMaxRecord > kWireShardBytes)) {
            tail += kWireShardBytes - off;
            off = 0;
            if (unlikely(tail - head + kWireMaxRecord > kWireShardBytes)) {
                head = wire_load_acq(&meta->head);
                ctx->head_cache = head;
                if (unlikely(tail - head + kWireMaxRecord > kWireShardBytes)) {
                    note_drop(ctx, false);
                    return false;
                }
            }
        }
        uint8_t* entry = ctx->data + off;
        PackedLine* rec = reinterpret_cast<PackedLine*>(entry + 8);
        // One capacity decision for the whole argument list; the fast packer
        // then writes each argument at its running offset without per-argument
        // bounds branches.
        uint32_t fixed_total = 0;
        ((fixed_total += wire_arg_size(xs)), ...);
        if (unlikely(fixed_total > PackedLine::Cap)) return log_slow(ctx, ts, level, raw_tsc, xs...);
        WirePacker pk{rec->b, 0, 0, 1, 0};
        (pack_arg<false>(pk, ctx, xs, fixed_total), ...);
        if (unlikely(!pk.ok)) {
            // An unregistered literal (or an oversized payload) aborts the
            // direct write and retries through the out-of-line lane, keeping
            // the hot function free of calls inside the packing sequence.
            return log_slow(ctx, ts, level, raw_tsc, xs...);
        }
        if (unlikely(ctx->seq_next >= ctx->seq_end)) refill_seq(ctx);
        const uint64_t seq = ctx->seq_next++;
        const uint32_t lvl = static_cast<uint32_t>(level < 0 ? 0 : (level > 3 ? 3 : level));
        const uint32_t word = pk.used | (static_cast<uint32_t>(pk.nargs) << 16) |
                              ((lvl | 4u | (raw_tsc != 0 ? 8u : 0u)) << 24);
#if defined(__SSE2__) && defined(__x86_64__)
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&rec->ts_ns), _mm_set_epi64x(
            static_cast<long long>(seq), static_cast<long long>(ts)));
        const uint64_t tid_ck = static_cast<uint64_t>(ctx->tid);
        std::memcpy(&rec->tid, &tid_ck, sizeof tid_ck);
        std::memcpy(&rec->used, &word, sizeof word);
#else
        rec->ts_ns = ts;
        rec->seq = seq;
        rec->tid = ctx->tid;
        rec->checksum = 0;
        std::memcpy(&rec->used, &word, sizeof word);
#endif
        const uint32_t size = wire_entry_size(pk.used);
        const uint64_t next_tail = tail + size;
        __atomic_store_n(reinterpret_cast<uint64_t*>(entry), tail + 1, __ATOMIC_RELEASE);
        wire_store_rel(&meta->tail, next_tail);
        ctx->tail = next_tail;
        wire_store_rlx(&meta->published, wire_load_rlx(&meta->published) + 1);
        if (unlikely((seq & 31u) == 0)) wire_store_rel(&meta->notify, next_tail);
        if (unlikely(__atomic_load_n(&meta->sleeping, __ATOMIC_SEQ_CST) != 0)) {
            __atomic_store_n(&meta->sleeping, 0, __ATOMIC_RELAXED);
            wire_notify(this);
        }
        // Pull the next entry's lines into this core with write intent before
        // returning; a sparse caller's sleep between log calls then starts
        // from a warm line instead of a cold read-for-ownership miss.
        uint32_t next_off = static_cast<uint32_t>(next_tail & (kWireShardBytes - 1u));
        if (unlikely(next_off + kWireMaxRecord > kWireShardBytes)) next_off = 0;
        __builtin_prefetch(ctx->data + next_off, 1, 3);
        __builtin_prefetch(ctx->data + next_off + 64u, 1, 3);
        __builtin_prefetch(ctx->data + next_off + 128u, 1, 3);
        return true;
    }

    // Slow/priority lanes are rare: build a stack record, pay CRC32C here so
    // warning/error records stay checksummed across a crash, and route through
    // the multi-producer or reserved-lane path. Kept out of line so the normal
    // hot path has no stack record, canary, or slow-path register pressure.
    template <class... Ts>
    PITLANE_NOINLINE bool log_slow(WireLogThreadCtx* ctx, int64_t ts, int level, uint8_t raw_tsc, Ts... xs) noexcept {
        const uint8_t lvl = static_cast<uint8_t>(level < 0 ? 0 : (level > 255 ? 255 : level));
        PackedLine rec;
        WirePacker pk{rec.b, 0, 0, 1, 0};
        (pack_arg<true>(pk, ctx, xs), ...);
        if (unlikely(!pk.ok)) {
            note_drop(ctx, level <= 1);
            return false;
        }
        rec.ts_ns = ts;
        rec.tid = ctx->tid;
        const uint32_t word = pk.used | (static_cast<uint32_t>(pk.nargs) << 16) |
                              (static_cast<uint32_t>((lvl & 3u) | 4u | (raw_tsc != 0 ? 8u : 0u)) << 24);
        std::memcpy(&rec.used, &word, sizeof word);
        if (unlikely(ctx->seq_next >= ctx->seq_end)) refill_seq(ctx);
        rec.seq = ctx->seq_next++;
        rec.checksum = wire_record_crc(&rec);
        return wire_enqueue_slow(this, ctx, rec, level <= 1);
    }

    template <class T>
    static PITLANE_INLINE uint32_t wire_arg_size(const T& v) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            (void)v;
            return 2u;
        } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
            // Runtime length: checked individually by append_str_fast, which
            // reserves the fixed-size tail already accounted for here.
            (void)v;
            return 0u;
        } else if constexpr (std::is_same<D, bool>::value) {
            (void)v;
            return 5u;
        } else if constexpr (std::is_integral<D>::value && sizeof(D) <= 4) {
            (void)v;
            return 5u;
        } else if constexpr (std::is_integral<D>::value) {
            (void)v;
            return 9u;
        } else if constexpr (std::is_floating_point<D>::value) {
            (void)v;
            return 9u;
        } else {
            (void)v;
            return 0u;
        }
    }

    template <bool Slow, class T>
    PITLANE_INLINE void pack_arg(WirePacker& pk, WireLogThreadCtx* ctx, T v, uint32_t fixed_total = 0) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            if (likely(v.hash != 0)) {
                const uint64_t key = wire_lit_key(v.hash);
                const uint32_t s8 = wire_lit_slot8(v.hash);
                const uint64_t w = ctx->lit_primary[s8];
                if (likely((w >> 16) == key)) {
                    const uint16_t ref = static_cast<uint16_t>(w);
                    if constexpr (Slow) pk.append_ref(ref);
                    else pk.append_ref_nc(ref);
                    return;
                }
                if constexpr (!Slow) {
                    const uint64_t w2 = ctx->lit_secondary[wire_lit_slot16(v.hash)];
                    if ((w2 >> 16) == key) {
                        ctx->lit_primary[s8] = w2;
                        pk.append_ref_nc(static_cast<uint16_t>(w2));
                        return;
                    }
                }
            }
            if constexpr (!Slow) {
                pk.ok = 0;
            } else {
                const uint16_t ref = resolve_lit_ref_slow(ctx, v.p, v.len, v.hash);
                if (ref != kWireLitInline) pk.append_ref(ref);
                else pk.append_str(v.p ? v.p : "", v.len);
            }
        } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
            const char* s = v ? v : "";
            if constexpr (Slow) pk.append_str(s, static_cast<uint32_t>(std::strlen(s)));
            else if (pk.ok) pk.append_str_fast(s, fixed_total);
        } else {
            if constexpr (Slow) {
                pk.put(v);
            } else if constexpr (std::is_same<D, bool>::value) {
                const int32_t x = v ? 1 : 0;
                pk.append_nc(0, &x, sizeof x);
            } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value && sizeof(D) <= 4) {
                const int32_t x = static_cast<int32_t>(v);
                pk.append_nc(0, &x, sizeof x);
            } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value && sizeof(D) <= 4) {
                const uint32_t x = static_cast<uint32_t>(v);
                pk.append_nc(1, &x, sizeof x);
            } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
                const int64_t x = static_cast<int64_t>(v);
                pk.append_nc(2, &x, sizeof x);
            } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value) {
                const uint64_t x = static_cast<uint64_t>(v);
                pk.append_nc(3, &x, sizeof x);
            } else if constexpr (std::is_floating_point<D>::value) {
                const double x = static_cast<double>(v);
                pk.append_nc(8, &x, sizeof x);
            } else {
                static_assert(sizeof(D) == 0, "unsupported wire type");
            }
        }
    }

    static PITLANE_NOINLINE uint16_t resolve_lit_ref_slow(WireLogThreadCtx* ctx, const char* p, uint32_t len,
                                                          uint64_t hash) noexcept;
    static uint16_t register_lit_ref(WireLogThreadCtx* ctx, LogLit s) noexcept;
    static PITLANE_NOINLINE void note_drop(WireLogThreadCtx* ctx, bool high) noexcept;
    static PITLANE_NOINLINE void refill_seq(WireLogThreadCtx* ctx) noexcept;

    std::atomic<int> min_{3};
    uint64_t gen_{0};
    WireLogImpl* impl_{nullptr};
    WireLogHot* hot_{nullptr};
};

}  // namespace pitlane
