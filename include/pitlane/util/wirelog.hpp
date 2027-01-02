#pragma once

#include "pitlane/util/hint.hpp"
#include "pitlane/util/numeric.hpp"

#include <atomic>
#include <tuple>
#include <new>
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
    return LogLit{s, lit_hash(s, len)};
}
PITLANE_INLINE LogLit lit_cstr(const char* p) noexcept {
    return LogLit{p, 0ull};
}

// The staged call boundary passes literal pointers as plain pointers and all
// scalar arguments by value, so the hot callee reads scalars directly from the
// calling convention and never pays a TLS staging round trip. The slow path
// restores LogLit wrappers and their compile-time hashes.
struct StageEmptyArg {};

template <class T>
struct StageArgType {
    using D = std::remove_cv_t<std::remove_reference_t<T>>;
    using type = D;
};
template <>
struct StageArgType<LogLit> {
    using type = StageEmptyArg;
};
template <class T>
using StageArgT = typename StageArgType<std::remove_cv_t<std::remove_reference_t<T>>>::type;

template <class T>
PITLANE_INLINE StageArgT<T> stage_arg(T v) noexcept {
    using D = std::remove_cv_t<std::remove_reference_t<T>>;
    if constexpr (std::is_same<D, LogLit>::value) {
        (void)v;
        return StageEmptyArg{};
    } else {
        return v;
    }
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

    PITLANE_INLINE void append_lit(LogLit s) noexcept { append_str(s.p, s.p ? static_cast<uint32_t>(std::strlen(s.p)) : 0u); }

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

// Compact call-site descriptor. Every call site owns one persistent descriptor
// that records its argument kinds and interned literal references, so a record
// only carries the raw scalar bytes and the descriptor id. Normal shard entries
// are then one cache line (64 bytes) for a typical trading event instead of
// two, and the hot path writes neither literal references nor per-argument tags.
inline constexpr uint32_t kWireCompactHeader = 24;
inline constexpr uint32_t kWireCompactCap = 512;
inline constexpr uint32_t kWireDescSlots = 4096;
inline constexpr uint32_t kWireDescMagic = 0x57445343u;  // WDSC
inline constexpr uint32_t kWireDescMaxArgs = 16;
inline constexpr uint32_t kWireDescMaxLits = 12;

enum : uint8_t {
    kWireKindLit = 0,
    kWireKindI32 = 1,
    kWireKindU32 = 2,
    kWireKindI64 = 3,
    kWireKindU64 = 4,
    kWireKindF64 = 5,
    kWireKindStr = 6,
};

struct alignas(kCacheLine) WireDescHeader {
    uint32_t magic;
    uint32_t count;
    uint64_t pad[7];
};
static_assert(sizeof(WireDescHeader) == kCacheLine, "descriptor header layout");

struct WireDescEntry {
    uint64_t hash;
    uint8_t nargs;
    uint8_t kinds[kWireDescMaxArgs];
    uint16_t lits[kWireDescMaxLits];
    uint8_t pad[6];
};
static_assert(sizeof(WireDescEntry) == 56, "descriptor entry layout");

struct CompactLine {
    int64_t ts_ns;
    uint64_t seq;
    uint16_t used;
    uint16_t desc;
    // flags: bits 0-1 level, bit 2 ok, bit 3 raw TSC timestamp, bit 4 legacy tag payload
    uint8_t flags;
    uint8_t pad[3];
    uint8_t b[kWireCompactCap];

    PITLANE_INLINE bool is_ok() const noexcept { return (flags & 4u) != 0; }
    PITLANE_INLINE uint8_t level_val() const noexcept { return static_cast<uint8_t>(flags & 3u); }
    PITLANE_INLINE bool raw_tsc() const noexcept { return (flags & 8u) != 0; }
    PITLANE_INLINE bool legacy_payload() const noexcept { return (flags & 16u) != 0; }
};
static_assert(offsetof(CompactLine, used) == 16 && offsetof(CompactLine, desc) == 18 &&
                  offsetof(CompactLine, flags) == 20 && offsetof(CompactLine, b) == kWireCompactHeader,
              "CompactLine header layout");
static_assert(sizeof(CompactLine) == kWireCompactHeader + kWireCompactCap, "CompactLine size");

PITLANE_INLINE constexpr uint32_t wire_compact_entry_size(uint32_t used) noexcept {
    return (kWireCompactHeader + used + 7u) & ~7u;
}
static_assert(wire_compact_entry_size(kWireCompactCap) == 536, "compact max record size");

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("no-tree-loop-distribute-patterns")))
#endif
PITLANE_INLINE uint32_t wire_cstr_len(const char* s) noexcept {
    if (unlikely(!s)) return 0;
#if defined(__SANITIZE_ADDRESS__)
    uint32_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
#else
    const uintptr_t addr = reinterpret_cast<uintptr_t>(s);
    const uint32_t mis = static_cast<uint32_t>(addr & 7u);
    uint64_t w = 0;
    std::memcpy(&w, reinterpret_cast<const void*>(addr & ~uintptr_t{7}), sizeof w);
    const uint64_t keep = ~0ull << (mis * 8u);
    w = (w & keep) | ~keep;
    uint64_t z = ~w & (w - 0x0101010101010101ull) & 0x8080808080808080ull;
    if (z) return static_cast<uint32_t>(__builtin_ctzll(z) >> 3) - mis;
    uint32_t n = 8u - mis;
    for (;;) {
        std::memcpy(&w, reinterpret_cast<const void*>(addr + n), sizeof w);
        z = ~w & (w - 0x0101010101010101ull) & 0x8080808080808080ull;
        if (z) return n + static_cast<uint32_t>(__builtin_ctzll(z) >> 3);
        n += 8u;
    }
#endif
}

PITLANE_INLINE uint32_t wire_short_str(const char* s, uint64_t& bytes) noexcept {
    if (unlikely(!s)) {
        bytes = 0;
        return 0u;
    }
#if defined(__SANITIZE_ADDRESS__)
    uint32_t n = 0;
    uint64_t b = 0;
    while (s[n] != '\0') {
        if (n >= 8u) return 0xFFFFFFFFu;
        b |= static_cast<uint64_t>(static_cast<uint8_t>(s[n])) << (n * 8u);
        ++n;
    }
    bytes = b;
    return n;
#else
    const uintptr_t addr = reinterpret_cast<uintptr_t>(s);
    const uint32_t mis = static_cast<uint32_t>(addr & 7u);
    const uint8_t* base = reinterpret_cast<const uint8_t*>(addr & ~uintptr_t{7});
    uint64_t w = 0;
    std::memcpy(&w, base, sizeof w);
    uint64_t keep = ~0ull << (mis * 8u);
    uint64_t v = (w & keep) | ~keep;
    uint64_t z = ~v & (v - 0x0101010101010101ull) & 0x8080808080808080ull;
    if (likely(z != 0)) {
        bytes = mis ? (w >> (mis * 8u)) : w;
        return static_cast<uint32_t>(__builtin_ctzll(z) >> 3) - mis;
    }
    uint64_t w1 = 0;
    std::memcpy(&w1, base + 8u, sizeof w1);
    z = ~w1 & (w1 - 0x0101010101010101ull) & 0x8080808080808080ull;
    if (likely(z != 0)) {
        const uint32_t len = (8u - mis) + static_cast<uint32_t>(__builtin_ctzll(z) >> 3);
        if (len < 8u) {
            bytes = mis ? ((w >> (mis * 8u)) | (w1 << (64u - mis * 8u))) : w1;
            return len;
        }
    }
    return 0xFFFFFFFFu;
#endif
}

template <size_t I, class... Ts>
PITLANE_INLINE constexpr uint32_t stage_lit_rank() noexcept {
    const bool islit[sizeof...(Ts) ? sizeof...(Ts) : 1] = {
        std::is_same<std::remove_cv_t<std::remove_reference_t<Ts>>, LogLit>::value...};
    uint32_t n = 0;
    for (size_t j = 0; j < I && j < sizeof...(Ts); ++j) {
        if (islit[j]) ++n;
    }
    return n;
}

template <size_t I, class... Ts>
PITLANE_INLINE std::tuple_element_t<I, std::tuple<Ts...>>
stage_restore_arg(const uint8_t* litbuf, StageArgT<std::tuple_element_t<I, std::tuple<Ts...>>> v) noexcept {
    using T = std::tuple_element_t<I, std::tuple<Ts...>>;
    using D = std::remove_cv_t<std::remove_reference_t<T>>;
    if constexpr (std::is_same<D, LogLit>::value) {
        const char* p = nullptr;
        std::memcpy(&p, litbuf + stage_lit_rank<I, Ts...>() * 8u, sizeof p);
        const uint32_t len = p ? wire_cstr_len(p) : 0u;
        return LogLit{p, p ? lit_hash(p, len) : 0ull};
    } else {
        return v;
    }
}

PITLANE_INLINE void wire_copy_small(uint8_t* d, const char* s, uint32_t n) noexcept {
    if (n == 0) return;
    if (n >= 8) {
        if (n <= 16) {
            std::memcpy(d, s, 8);
            std::memcpy(d + n - 8, s + n - 8, 8);
        } else if (n <= 32) {
            std::memcpy(d, s, 16);
            std::memcpy(d + n - 16, s + n - 16, 16);
        } else {
            std::memcpy(d, s, n);
        }
        return;
    }
    if (n >= 4) {
        std::memcpy(d, s, 4);
        std::memcpy(d + n - 4, s + n - 4, 4);
    } else if (n >= 2) {
        std::memcpy(d, s, 2);
        if (n == 3) d[2] = static_cast<uint8_t>(s[2]);
    } else {
        d[0] = static_cast<uint8_t>(s[0]);
    }
}

// Compact payload writer: raw scalar bytes, a one-byte (or 0xFF + u16) length
// prefix for runtime strings, and nothing at all for interned literals.
struct WireCompactPacker {
    uint8_t* p;
    uint32_t used;
    uint8_t ok;
    uint8_t pad;

    PITLANE_INLINE void append_raw(const void* src, uint32_t n) noexcept {
        std::memcpy(p + used, src, n);
        used += n;
    }
    // 64-bit integers use 4 bytes when they fit the 32-bit range and 8 bytes
    // otherwise; the record header carries a per-argument wide mask so the
    // reader knows the width without any per-value tag or branch ladder.
    PITLANE_INLINE bool append_i64_compact(int64_t v) noexcept {
        if (likely(v >= -2147483648ll && v <= 2147483647ll)) {
            const int32_t x = static_cast<int32_t>(v);
            std::memcpy(p + used, &x, sizeof x);
            used += 4u;
            return false;
        }
        std::memcpy(p + used, &v, sizeof v);
        used += 8u;
        return true;
    }
    PITLANE_INLINE bool append_u64_compact(uint64_t v) noexcept {
        if (likely(v <= 0xFFFFFFFFull)) {
            const uint32_t x = static_cast<uint32_t>(v);
            std::memcpy(p + used, &x, sizeof x);
            used += 4u;
            return false;
        }
        std::memcpy(p + used, &v, sizeof v);
        used += 8u;
        return true;
    }
    PITLANE_INLINE void append_str_nc(const char* s, uint32_t len) noexcept {
        if (len <= 254u) {
            p[used++] = static_cast<uint8_t>(len);
        } else {
            p[used++] = 0xFFu;
            const uint16_t l = static_cast<uint16_t>(len);
            std::memcpy(p + used, &l, sizeof l);
            used += 2u;
        }
        if (len) wire_copy_small(p + used, s, len);
        used += len;
    }
    PITLANE_INLINE void append_str_fast(const char* s, uint32_t reserve) noexcept {
        const uint32_t len = wire_cstr_len(s);
        const uint64_t need = (len <= 254u ? 1ull : 3ull) + len + reserve;
        if (unlikely(len > 65535u || need > kWireCompactCap || used > kWireCompactCap - need)) {
            ok = 0;
            return;
        }
        append_str_nc(s, len);
    }
    PITLANE_INLINE void append_str_checked(const char* s, uint32_t len) noexcept {
        if (unlikely(!ok)) return;
        const uint32_t need = (len <= 254u ? 1u : 3u) + len;
        if (unlikely(len > 65535u || used > kWireCompactCap || need > kWireCompactCap - used)) {
            ok = 0;
            return;
        }
        append_str_nc(s, len);
    }
    PITLANE_INLINE void append_raw_checked(const void* src, uint32_t n) noexcept {
        if (unlikely(!ok)) return;
        if (unlikely(used > kWireCompactCap || n > kWireCompactCap - used)) {
            ok = 0;
            return;
        }
        append_raw(src, n);
    }
    PITLANE_INLINE bool append_i64_compact_checked(int64_t v) noexcept {
        if (unlikely(!ok)) return false;
        if (unlikely(used > kWireCompactCap - 8u)) {
            ok = 0;
            return false;
        }
        return append_i64_compact(v);
    }
    PITLANE_INLINE bool append_u64_compact_checked(uint64_t v) noexcept {
        if (unlikely(!ok)) return false;
        if (unlikely(used > kWireCompactCap - 8u)) {
            ok = 0;
            return false;
        }
        return append_u64_compact(v);
    }
};

template <class T>
PITLANE_INLINE constexpr uint8_t wire_compact_kind() noexcept {
    using D = std::remove_cv_t<std::remove_reference_t<T>>;
    if constexpr (std::is_same<D, LogLit>::value) {
        return kWireKindLit;
    } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
        return kWireKindStr;
    } else if constexpr (std::is_same<D, bool>::value) {
        return kWireKindI32;
    } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value && sizeof(D) <= 4) {
        return kWireKindI32;
    } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value && sizeof(D) <= 4) {
        return kWireKindU32;
    } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
        return kWireKindI64;
    } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value) {
        return kWireKindU64;
    } else if constexpr (std::is_floating_point<D>::value) {
        return kWireKindF64;
    } else {
        static_assert(sizeof(D) == 0, "unsupported wire type");
        return 0;
    }
}

template <class T>
PITLANE_INLINE constexpr uint32_t wire_compact_arg_size() noexcept {
    using D = std::remove_cv_t<std::remove_reference_t<T>>;
    if constexpr (std::is_same<D, LogLit>::value) {
        return 0u;
    } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
        return 0u;
    } else if constexpr (std::is_integral<D>::value && sizeof(D) <= 4) {
        return 4u;
    } else if constexpr (std::is_integral<D>::value) {
        return 8u;
    } else if constexpr (std::is_floating_point<D>::value) {
        return 8u;
    } else {
        return 0u;
    }
}

struct WireLogStats {
    uint64_t published{0};
    uint64_t drained{0};
    uint64_t dropped{0};       // queue full or oversized record, normal lane
    uint64_t high_dropped{0};  // queue full or oversized record, high-priority lane
    uint64_t filtered{0};      // suppressed by runtime level checks on explicit log_at paths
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
    uint32_t tid;
    uint32_t shard_bytes;
    uint8_t* data;
    uint64_t pad0[3];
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

struct WireLitCallEntry {
    uint64_t sig;
    uint16_t desc;
    uint16_t pad0;
    uint32_t pad1;
};

struct WireLogThreadCtx {
    // First cache line: every field read or written by the log() hot path.
    WireLogShardMeta* meta;
    uint8_t* data;
    uint64_t tail;
    uint64_t head_cache;
    uint64_t seq_next;
    uint64_t seq_end;
    uint32_t tid;
    uint32_t shard_bytes;
    uint32_t off;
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
    // Cache line 0: the active context's hot fields. The hot log path reads
    // and writes this line directly, so it does not chase a ctx pointer.
    uint64_t gen;
    WireLogShardMeta* meta;
    uint64_t tail;
    uint64_t seq_next;
    uint8_t* data;
    uint64_t desc_sig;
    uint32_t used;
    uint32_t seq_left;
    uint32_t off;
    uint8_t use_tsc;
    uint8_t shared_shard;
    uint16_t desc_id;
    // Literal pointers for the current call, staged on the line right after
    // the hot line. The fast path never reads this area; only the slow path
    // restores LogLit wrappers from it, and the tuple staging for explicit
    // log_at() calls shares the same buffer.
    alignas(64) unsigned char slow_args[512];
    // Two-way set-associative per-thread cache for call-site descriptors keyed
    // by the compile-time signature. Each set is 32 bytes, so a lookup touches
    // one cache line and skips all literal lookups and descriptor scans.
    alignas(32) WireLitCallEntry lit_call[16];
    // Cold line: active ctx pointer and per-logger slots.
    alignas(64) WireLogThreadCtx* ctx;
    uint32_t cursor;
    uint32_t pad1;
    WireLogThreadCtx slots[4];
};

inline thread_local WireLogTls g_wire_tls;

WireLogThreadCtx* wire_attach_ctx(WireLog* log) noexcept;
void wire_sync_tls_to_ctx(WireLogThreadCtx* ctx) noexcept;
void wire_sync_ctx_to_tls(WireLogThreadCtx* ctx) noexcept;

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
bool wire_enqueue_compact_slow(WireLog* log, WireLogThreadCtx* ctx, const CompactLine& rec, uint32_t used) noexcept;
void wire_notify(WireLog* log) noexcept;

inline constexpr uint64_t kWireCallSigSeed = 0x9E3779B97F4A7C15ull;

template <class T>
PITLANE_INLINE uint64_t wire_sig_mix(uint64_t s, const T& v) noexcept {
    using D = std::remove_cv_t<std::remove_reference_t<T>>;
    if constexpr (std::is_same<D, LogLit>::value) {
        return (s ^ v.hash) * 1099511628211ull;
    } else {
        (void)v;
        return (s ^ (static_cast<uint64_t>(wire_compact_kind<D>()) + 1ull) * 0x9E3779B97F4A7C15ull) *
               1099511628211ull;
    }
}

PITLANE_INLINE uint32_t wire_call_slot(uint64_t sig) noexcept {
    return static_cast<uint32_t>((sig >> 32) & 7u);
}

template <class T>
PITLANE_INLINE constexpr bool wire_is_loglit() noexcept {
    using D = std::remove_cv_t<std::remove_reference_t<T>>;
    return std::is_same<D, LogLit>::value;
}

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

    template <class T>
    PITLANE_INLINE static constexpr uint32_t stage_scalar_size() noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            return 0u;
        } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
            return 8u;
        } else if constexpr (std::is_integral<D>::value && sizeof(D) <= 4) {
            return 4u;
        } else if constexpr (std::is_integral<D>::value) {
            return 8u;
        } else if constexpr (std::is_floating_point<D>::value) {
            return 8u;
        } else {
            return 0u;
        }
    }

    template <class... Ts>
    PITLANE_INLINE static constexpr uint32_t stage_scalar_total() noexcept {
        return (0u + ... + stage_scalar_size<Ts>());
    }

    template <class... Ts>
    PITLANE_INLINE static constexpr uint32_t stage_scalar_offset(std::size_t idx) noexcept {
        const bool islit[sizeof...(Ts) ? sizeof...(Ts) : 1] = {wire_is_loglit<Ts>()...};
        const uint32_t sizes[sizeof...(Ts) ? sizeof...(Ts) : 1] = {stage_scalar_size<Ts>()...};
        uint32_t off = 0;
        for (std::size_t j = 0; j < idx && j < sizeof...(Ts); ++j) {
            if (!islit[j]) off += sizes[j];
        }
        return off;
    }

    template <class... Ts>
    PITLANE_INLINE static constexpr uint32_t stage_lit_offset(std::size_t idx) noexcept {
        const bool islit[sizeof...(Ts) ? sizeof...(Ts) : 1] = {wire_is_loglit<Ts>()...};
        uint32_t n = 0;
        for (std::size_t j = 0; j < idx && j < sizeof...(Ts); ++j) {
            if (islit[j]) ++n;
        }
        return n * 8u;
    }

    template <std::size_t I, class T, class... Ts>
    PITLANE_INLINE static void stage_store_one(uint8_t* buf, const T& v) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            const char* p = v.p;
            std::memcpy(buf + stage_lit_offset<Ts...>(I), &p, sizeof p);
        } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
            const char* p = v;
            std::memcpy(buf + stage_scalar_offset<Ts...>(I), &p, sizeof p);
        } else if constexpr (std::is_same<D, bool>::value) {
            const int32_t x = v ? 1 : 0;
            std::memcpy(buf + stage_scalar_offset<Ts...>(I), &x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value && sizeof(D) <= 4) {
            const int32_t x = static_cast<int32_t>(v);
            std::memcpy(buf + stage_scalar_offset<Ts...>(I), &x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value && sizeof(D) <= 4) {
            const uint32_t x = static_cast<uint32_t>(v);
            std::memcpy(buf + stage_scalar_offset<Ts...>(I), &x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
            const int64_t x = static_cast<int64_t>(v);
            std::memcpy(buf + stage_scalar_offset<Ts...>(I), &x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value) {
            const uint64_t x = static_cast<uint64_t>(v);
            std::memcpy(buf + stage_scalar_offset<Ts...>(I), &x, sizeof x);
        } else if constexpr (std::is_floating_point<D>::value) {
            const double x = static_cast<double>(v);
            std::memcpy(buf + stage_scalar_offset<Ts...>(I), &x, sizeof x);
        }
    }

    template <class... Ts, std::size_t... I>
    PITLANE_INLINE static void stage_store_all(uint8_t* buf, const Ts&... xs,
                                               std::index_sequence<I...>) noexcept {
        (stage_store_one<I, std::tuple_element_t<I, std::tuple<Ts...>>, Ts...>(buf, xs), ...);
    }

    template <std::size_t I, class T, class... Ts>
    PITLANE_INLINE static void stage_store_lit_one(uint8_t* buf, const T& v) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            const char* p = v.p;
            std::memcpy(buf + stage_lit_offset<Ts...>(I), &p, sizeof p);
        } else {
            (void)buf;
            (void)v;
        }
    }

    template <class... Ts, std::size_t... I>
    PITLANE_INLINE static void stage_store_lits(uint8_t* buf, const Ts&... xs,
                                                std::index_sequence<I...>) noexcept {
        (stage_store_lit_one<I, std::tuple_element_t<I, std::tuple<Ts...>>, Ts...>(buf, xs), ...);
    }

    template <class T, bool Slow>
    PITLANE_INLINE static T stage_load_scalar(const uint8_t* buf, uint32_t off) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
            const char* p = nullptr;
            std::memcpy(&p, buf + off, sizeof p);
            return const_cast<char*>(p);
        } else if constexpr (std::is_same<D, bool>::value) {
            int32_t x = 0;
            std::memcpy(&x, buf + off, sizeof x);
            return x != 0;
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value && sizeof(D) <= 4) {
            int32_t x = 0;
            std::memcpy(&x, buf + off, sizeof x);
            return static_cast<T>(x);
        } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value && sizeof(D) <= 4) {
            uint32_t x = 0;
            std::memcpy(&x, buf + off, sizeof x);
            return static_cast<T>(x);
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
            int64_t x = 0;
            std::memcpy(&x, buf + off, sizeof x);
            return static_cast<T>(x);
        } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value) {
            uint64_t x = 0;
            std::memcpy(&x, buf + off, sizeof x);
            return static_cast<T>(x);
        } else if constexpr (std::is_floating_point<D>::value) {
            double x = 0;
            std::memcpy(&x, buf + off, sizeof x);
            return static_cast<T>(x);
        } else {
            return T{};
        }
    }

    template <std::size_t I, class T, class... Ts>
    PITLANE_INLINE static T stage_load_one_fast(const uint8_t* buf) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            (void)buf;
            return LogLit{nullptr, 0ull};
        } else {
            return stage_load_scalar<T, false>(buf, stage_scalar_offset<Ts...>(I));
        }
    }

    template <std::size_t I, class T, class... Ts>
    PITLANE_INLINE static T stage_load_one_slow(const uint8_t* buf) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            const char* p = nullptr;
            std::memcpy(&p, buf + stage_lit_offset<Ts...>(I), sizeof p);
            const uint32_t len = p ? static_cast<uint32_t>(std::strlen(p)) : 0u;
            return LogLit{p, p ? lit_hash(p, len) : 0ull};
        } else {
            return stage_load_scalar<T, true>(buf, stage_scalar_offset<Ts...>(I));
        }
    }

    template <class... Ts, std::size_t... I>
    PITLANE_INLINE bool call_stage_fast(const uint8_t* buf, int64_t ts, int level, uint8_t raw, uint16_t desc,
                                        std::index_sequence<I...>) noexcept {
        return log_at_impl(ts, level, raw, desc,
                           stage_load_one_fast<I, std::tuple_element_t<I, std::tuple<Ts...>>, Ts...>(buf)...);
    }

    template <class... Ts>
    PITLANE_INLINE bool log(int level, Ts... xs) noexcept {
        if (likely(level <= min_.load(std::memory_order_relaxed))) {
            uint64_t sig = 0;
            constexpr int kLits = static_cast<int>((0 + ... + (wire_is_loglit<Ts>() ? 1 : 0)));
            constexpr int kArgs = static_cast<int>(sizeof...(Ts));
            if constexpr (kLits <= 12 && kArgs <= 16) {
                sig = kWireCallSigSeed;
                ((sig = wire_sig_mix(sig, xs)), ...);
                if (unlikely(sig == 0)) sig = 1;
                const uint8_t lvl = static_cast<uint8_t>(level < 0 ? 0 : (level > 3 ? 3 : level));
                const bool fast_ok = (level > 1) & (g_wire_tls.gen == gen_) &
                                     (g_wire_tls.desc_sig == sig);
                if (likely(fast_ok)) {
                    if (likely(log_known_leaf<Ts...>(
                                static_cast<uint32_t>(lvl) |
                                    (static_cast<uint32_t>(g_wire_tls.desc_id) << 8u),
                                stage_arg(xs)...))) {
                        return true;
                    }
                }
                stage_store_lits<Ts...>(g_wire_tls.slow_args, xs..., std::index_sequence_for<Ts...>{});
            }
            return log_enabled_stage<Ts...>(level, sig, stage_arg(xs)...);
        }
        return false;
    }

    // Same as log() but with a caller-supplied event timestamp in nanoseconds,
    // for paths that already read the clock for trading/audit logic.
    template <class... Ts>
    PITLANE_INLINE bool log_at(int64_t ts_ns, int level, Ts... xs) noexcept {
        if (unlikely(level > min_.load(std::memory_order_relaxed))) {
            if (unlikely(count_filtered_)) note_filtered();
            return false;
        }
        if (unlikely(!hot_)) return false;
        if (unlikely(g_wire_tls.gen != gen_)) {
            if (!wire_attach_ctx(this)) return false;
        }
        bool slow = level <= 1 || g_wire_tls.shared_shard != 0;
        constexpr int kLits = static_cast<int>((0 + ... + (wire_is_loglit<Ts>() ? 1 : 0)));
        constexpr int kArgs = static_cast<int>(sizeof...(Ts));
        uint16_t desc = 0;
        if constexpr (kLits <= 12 && kArgs <= 16) {
            uint64_t sig = kWireCallSigSeed;
            ((sig = wire_sig_mix(sig, xs)), ...);
            if (unlikely(sig == 0)) sig = 1;
            const bool cache_ok = (g_wire_tls.shared_shard == 0) & (g_wire_tls.use_tsc != 0);
            if (likely(cache_ok && g_wire_tls.desc_sig == sig)) {
                desc = g_wire_tls.desc_id;
            } else {
                const WireLitCallEntry* base = &g_wire_tls.lit_call[wire_call_slot(sig) * 2u];
                if (likely(base[0].sig == sig)) {
                    desc = base[0].desc;
                    if (cache_ok) {
                        g_wire_tls.desc_sig = sig;
                        g_wire_tls.desc_id = desc;
                    }
                } else if (likely(base[1].sig == sig)) {
                    desc = base[1].desc;
                    if (cache_ok) {
                        g_wire_tls.desc_sig = sig;
                        g_wire_tls.desc_id = desc;
                    }
                } else {
                    slow = true;
                }
            }
        } else {
            slow = true;
        }
        if (unlikely(slow)) {
            return log_slow_dispatch(g_wire_tls.ctx, ts_ns, level, 0, xs...);
        }
        return log_at_impl(ts_ns, level, 0, desc, xs...);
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
    friend bool wire_enqueue_compact_slow(WireLog* log, WireLogThreadCtx* ctx, const CompactLine& rec,
                                          uint32_t used) noexcept;
    friend void wire_notify(WireLog* log) noexcept;

    PITLANE_INLINE void note_filtered() noexcept {
        if (likely(g_wire_tls.gen == gen_)) {
            WireLogThreadCtx* c = g_wire_tls.ctx;
            if (c && c->filtered) wire_bump(c->filtered, c->exclusive);
            return;
        }
        if (wire_attach_ctx(this)) {
            WireLogThreadCtx* c = g_wire_tls.ctx;
            if (c && c->filtered) wire_bump(c->filtered, c->exclusive);
        }
    }

    template <class T>
    PITLANE_INLINE void pack_compact_fast(WireCompactPacker& pk, T v, uint32_t fixed_total, uint32_t bit,
                                          uint16_t& wide_mask) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            (void)v;
            (void)fixed_total;
            (void)bit;
            (void)wide_mask;
        } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
            const char* s = v ? v : "";
            if (pk.ok) pk.append_str_fast(s, fixed_total);
        } else if constexpr (std::is_same<D, bool>::value) {
            const int32_t x = v ? 1 : 0;
            pk.append_raw(&x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value && sizeof(D) <= 4) {
            const int32_t x = static_cast<int32_t>(v);
            pk.append_raw(&x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value && sizeof(D) <= 4) {
            const uint32_t x = static_cast<uint32_t>(v);
            pk.append_raw(&x, sizeof x);
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
            const int64_t x = static_cast<int64_t>(v);
            if (pk.append_i64_compact(x)) wide_mask |= static_cast<uint16_t>(1u << bit);
        } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value) {
            const uint64_t x = static_cast<uint64_t>(v);
            if (pk.append_u64_compact(x)) wide_mask |= static_cast<uint16_t>(1u << bit);
        } else if constexpr (std::is_floating_point<D>::value) {
            const double x = static_cast<double>(v);
            pk.append_raw(&x, sizeof x);
        } else {
            static_assert(sizeof(D) == 0, "unsupported wire type");
        }
    }

    template <class... Ts>
    PITLANE_INLINE bool log_at_impl(int64_t ts, int level, uint8_t raw_tsc, uint16_t desc,
                                                Ts... xs) noexcept {
        // Normal lane: the exclusive producer writes one compact entry directly
        // into the ring; tail release publishes it, so no per-entry stamp is
        // needed. Interned literals live in the call-site descriptor and are
        // not copied into the record at all.
        WireLogShardMeta* meta = g_wire_tls.meta;
        uint64_t tail = g_wire_tls.tail;
        uint32_t used = g_wire_tls.used;
        const uint32_t shard_bytes = meta->shard_bytes;
        uint32_t off = g_wire_tls.off;
        if (unlikely(used + kWireMaxRecord > shard_bytes)) {
            const uint64_t head = wire_load_acq(&meta->head);
            used = static_cast<uint32_t>(tail - head);
            g_wire_tls.used = used;
            if (unlikely(used + kWireMaxRecord > shard_bytes)) {
                note_drop(g_wire_tls.ctx, false);
                return false;
            }
        }
        if (unlikely(off + kWireMaxRecord > shard_bytes)) {
            const uint32_t skip = shard_bytes - off;
            tail += skip;
            used += skip;
            off = 0;
            if (unlikely(used + kWireMaxRecord > shard_bytes)) {
                const uint64_t head = wire_load_acq(&meta->head);
                used = static_cast<uint32_t>(tail - head);
                g_wire_tls.used = used;
                if (unlikely(used + kWireMaxRecord > shard_bytes)) {
                    note_drop(g_wire_tls.ctx, false);
                    return false;
                }
            }
        }
        uint8_t* data = meta->data;
        uint8_t* entry = data + off;
        CompactLine* rec = reinterpret_cast<CompactLine*>(entry);
        uint32_t fixed_total = 0;
        ((fixed_total += wire_compact_arg_size<Ts>()), ...);
        if (unlikely(fixed_total > kWireCompactCap)) {
            note_drop(g_wire_tls.ctx, false);
            return false;
        }
        WireCompactPacker pk{rec->b, 0, 1, 0};
        uint16_t wide_mask = 0;
        uint32_t bit_idx = 0;
        (pack_compact_fast(pk, xs, fixed_total, bit_idx++, wide_mask), ...);
        if (unlikely(!pk.ok)) {
            note_drop(g_wire_tls.ctx, false);
            return false;
        }
        if (unlikely(g_wire_tls.seq_left == 0)) refill_seq(g_wire_tls.ctx);
        const uint64_t seq = g_wire_tls.seq_next++;
        --g_wire_tls.seq_left;
        const uint32_t lvl = static_cast<uint32_t>(level < 0 ? 0 : (level > 3 ? 3 : level));
        const uint32_t flags = lvl | 4u | (raw_tsc != 0 ? 8u : 0u);
#if defined(__SSE2__) && defined(__x86_64__)
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&rec->ts_ns), _mm_set_epi64x(
            static_cast<long long>(seq), static_cast<long long>(ts)));
#else
        rec->ts_ns = ts;
        rec->seq = seq;
#endif
        const uint64_t hw = static_cast<uint64_t>(pk.used) | (static_cast<uint64_t>(desc) << 16) |
                            (static_cast<uint64_t>(flags) << 32) |
                            (static_cast<uint64_t>(wide_mask) << 40);
        std::memcpy(&rec->used, &hw, sizeof hw);
        const uint32_t size = wire_compact_entry_size(pk.used);
        const uint64_t next_tail = tail + size;
        wire_store_rel(&meta->tail, next_tail);
        g_wire_tls.tail = next_tail;
        g_wire_tls.used = used + size;
        uint32_t next_off = off + size;
        if (next_off == shard_bytes) next_off = 0;
        g_wire_tls.off = next_off;
        wire_store_rlx(&meta->published, wire_load_rlx(&meta->published) + 1);
        if (unlikely((seq & 31u) == 0)) wire_store_rel(&meta->notify, next_tail);
        if (unlikely(__atomic_load_n(&meta->sleeping, __ATOMIC_SEQ_CST) != 0)) {
            __atomic_store_n(&meta->sleeping, 0, __ATOMIC_RELAXED);
            wire_notify(this);
        }
        // Pull the next entry's line into this core with write intent; a
        // compact record is one cache line for the common event shape.
        uint32_t pf_off = next_off;
        if (unlikely(pf_off + kWireMaxRecord > shard_bytes)) pf_off = 0;
        __builtin_prefetch(data + pf_off, 1, 3);
        return true;
    }

    struct StagePackResult {
        uint32_t used;
        bool ok;
    };

    template <size_t I, class T, class... Ts>
    PITLANE_INLINE static StagePackResult pack_stage_fast(uint8_t* p, uint32_t used, uint16_t& wide_mask,
                                                   uint32_t fixed_total, StageArgT<T> v) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (std::is_same<D, LogLit>::value) {
            (void)p; (void)used; (void)wide_mask; (void)fixed_total; (void)v;
            return {used, true};
        } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
            const char* s = v ? v : "";
            const uint32_t len = wire_cstr_len(s);
            const uint64_t need = (len <= 254u ? 1ull : 3ull) + len + fixed_total;
            if (unlikely(len > 65535u || need > kWireCompactCap || used > kWireCompactCap - need)) {
                return {used, false};
            }
            if (len <= 254u) {
                p[used++] = static_cast<uint8_t>(len);
            } else {
                p[used++] = 0xFFu;
                const uint16_t l = static_cast<uint16_t>(len);
                std::memcpy(p + used, &l, sizeof l);
                used += 2u;
            }
            if (len) wire_copy_small(p + used, s, len);
            return {used + len, true};
        } else if constexpr (std::is_same<D, bool>::value) {
            const int32_t x = v ? 1 : 0;
            std::memcpy(p + used, &x, sizeof x);
            return {used + 4u, true};
        } else if constexpr (std::is_integral<D>::value && sizeof(D) <= 4) {
            const uint32_t x = static_cast<uint32_t>(v);
            std::memcpy(p + used, &x, sizeof x);
            return {used + 4u, true};
        } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
            const int64_t x = static_cast<int64_t>(v);
            if (likely(x >= -2147483648ll && x <= 2147483647ll)) {
                const int32_t y = static_cast<int32_t>(x);
                std::memcpy(p + used, &y, sizeof y);
                return {used + 4u, true};
            }
            std::memcpy(p + used, &x, sizeof x);
            wide_mask |= static_cast<uint16_t>(1u << I);
            return {used + 8u, true};
        } else if constexpr (std::is_integral<D>::value) {
            const uint64_t x = static_cast<uint64_t>(v);
            if (likely(x <= 0xFFFFFFFFull)) {
                const uint32_t y = static_cast<uint32_t>(x);
                std::memcpy(p + used, &y, sizeof y);
                return {used + 4u, true};
            }
            std::memcpy(p + used, &x, sizeof x);
            wide_mask |= static_cast<uint16_t>(1u << I);
            return {used + 8u, true};
        } else if constexpr (std::is_floating_point<D>::value) {
            const double x = static_cast<double>(v);
            std::memcpy(p + used, &x, sizeof x);
            return {used + 8u, true};
        } else {
            static_assert(sizeof(D) == 0, "unsupported wire type");
            return {used, false};
        }
    }

    template <class... Ts, std::size_t... I>
    PITLANE_INLINE bool log_at_stage_fast_impl(int64_t ts, int level, uint8_t raw_tsc, uint16_t desc,
                                               StageArgT<Ts>... xs, std::index_sequence<I...>) noexcept {
        WireLogShardMeta* meta = g_wire_tls.meta;
        uint64_t tail = g_wire_tls.tail;
        uint32_t used = g_wire_tls.used;
        const uint32_t shard_bytes = meta->shard_bytes;
        uint32_t off = g_wire_tls.off;
        uint8_t* data = g_wire_tls.data;
        CompactLine* rec = reinterpret_cast<CompactLine*>(data + off);
        const uint64_t seq = g_wire_tls.seq_next;
        uint32_t lvl = static_cast<uint32_t>(level);
        if (unlikely(level < 0)) lvl = 0u;
        else if (unlikely(level > 3)) lvl = 3u;
        const uint8_t flags = static_cast<uint8_t>(lvl | 4u | (raw_tsc != 0 ? 8u : 0u));
#if defined(__SSE2__) && defined(__x86_64__)
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&rec->ts_ns), _mm_set_epi64x(
            static_cast<long long>(seq), static_cast<long long>(ts)));
#else
        rec->ts_ns = ts;
        rec->seq = seq;
#endif
        rec->desc = desc;
        rec->flags = flags;
        rec->pad[2] = 0;
        uint32_t fixed_total = 0;
        ((fixed_total += wire_compact_arg_size<Ts>()), ...);
        if (unlikely(fixed_total > kWireCompactCap)) {
            note_drop(g_wire_tls.ctx, false);
            return false;
        }
        uint16_t wide_mask = 0;
        StagePackResult pr{0u, true};
        ((pr = pack_stage_fast<I, std::tuple_element_t<I, std::tuple<Ts...>>, Ts...>(
              rec->b, pr.used, wide_mask, fixed_total, xs)), ...);
        if (unlikely(!pr.ok)) {
            note_drop(g_wire_tls.ctx, false);
            return false;
        }
        g_wire_tls.seq_next = seq + 1;
        --g_wire_tls.seq_left;
        rec->used = static_cast<uint16_t>(pr.used);
        rec->pad[0] = static_cast<uint8_t>(wide_mask & 0xFFu);
        rec->pad[1] = static_cast<uint8_t>((wide_mask >> 8) & 0xFFu);
        const uint32_t size = wire_compact_entry_size(pr.used);
        const uint64_t next_tail = tail + size;
        wire_store_rel(&meta->tail, next_tail);
        g_wire_tls.tail = next_tail;
        g_wire_tls.used = used + size;
        uint32_t next_off = off + size;
        if (next_off == shard_bytes) next_off = 0;
        g_wire_tls.off = next_off;
        wire_store_rlx(&meta->published, wire_load_rlx(&meta->published) + 1);
        if (unlikely((seq & 31u) == 0)) wire_store_rel(&meta->notify, next_tail);
        uint32_t pf_off = next_off;
        if (unlikely(pf_off + kWireMaxRecord > shard_bytes)) pf_off = 0;
        __builtin_prefetch(data + pf_off, 1, 3);
        return true;
    }

    template <class... Ts>
    PITLANE_INLINE bool log_at_stage_fast(int64_t ts, int level, uint8_t raw_tsc, uint16_t desc,
                                          StageArgT<Ts>... xs) noexcept {
        return log_at_stage_fast_impl<Ts...>(ts, level, raw_tsc, desc, xs...,
                                             std::index_sequence_for<Ts...>{});
    }

    template <class... Ts, std::size_t... I>
    PITLANE_NOINLINE bool log_slow_stage_impl(WireLogThreadCtx* ctx, int64_t ts, int level, uint8_t raw,
                                              const uint8_t* litbuf, std::index_sequence<I...>,
                                              StageArgT<Ts>... xs) noexcept {
        return log_slow(ctx, ts, level, raw, stage_restore_arg<I, Ts...>(litbuf, xs)...);
    }

    template <class... Ts>
    PITLANE_NOINLINE bool log_slow_stage(WireLogThreadCtx* ctx, int64_t ts, int level, uint8_t raw,
                                         StageArgT<Ts>... xs) noexcept {
        return log_slow_stage_impl<Ts...>(ctx, ts, level, raw, g_wire_tls.slow_args,
                                          std::index_sequence_for<Ts...>{}, xs...);
    }

    template <class... Ts>
    PITLANE_NOINLINE bool log_attach_stage(int level, StageArgT<Ts>... xs) noexcept {
        if (!wire_attach_ctx(this)) return false;
        const uint8_t raw = g_wire_tls.use_tsc;
        const int64_t ts = likely(raw != 0) ? wire_tsc_ticks() : wire_sys_realtime_ns();
        return log_slow_stage<Ts...>(g_wire_tls.ctx, ts, level, raw, xs...);
    }

    struct FastPackState {
        uint8_t* p;
        uint32_t used;
        bool ok;
    };

    template <std::size_t I>
    PITLANE_INLINE static void pack_fast_rec(FastPackState&, uint32_t) noexcept {}

    template <std::size_t I, class T, class... Ts>
    PITLANE_INLINE static void pack_fast_rec(FastPackState& st, uint32_t fixed_total,
                                             StageArgT<T> v, StageArgT<Ts>... rest) noexcept {
        using D = std::remove_cv_t<std::remove_reference_t<T>>;
        if constexpr (!std::is_same<D, LogLit>::value) {
            if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
                const char* s = v ? v : "";
                uint64_t sbytes = 0;
                const uint32_t len = wire_short_str(s, sbytes);
                const uint64_t need = 1ull + len + fixed_total;
                if (unlikely(len > 254u || need > kWireCompactCap ||
                             st.used > kWireCompactCap - need ||
                             st.used + 9u > kWireCompactCap)) {
                    st.ok = false;
                } else {
                    uint8_t* d = st.p + st.used;
                    d[0] = static_cast<uint8_t>(len);
                    std::memcpy(d + 1u, &sbytes, sizeof sbytes);
                    st.used += 1u + len;
                }
            } else if constexpr (std::is_same<D, bool>::value) {
                const int32_t x = v ? 1 : 0;
                std::memcpy(st.p + st.used, &x, sizeof x);
                st.used += 4u;
            } else if constexpr (std::is_integral<D>::value && sizeof(D) <= 4) {
                const uint32_t x = static_cast<uint32_t>(v);
                std::memcpy(st.p + st.used, &x, sizeof x);
                st.used += 4u;
            } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
                const int64_t x = static_cast<int64_t>(v);
                if (unlikely(x < -2147483648ll || x > 2147483647ll)) {
                    st.ok = false;
                } else {
                    const int32_t y = static_cast<int32_t>(x);
                    std::memcpy(st.p + st.used, &y, sizeof y);
                    st.used += 4u;
                }
            } else if constexpr (std::is_integral<D>::value) {
                const uint64_t x = static_cast<uint64_t>(v);
                if (unlikely(x > 0xFFFFFFFFull)) {
                    st.ok = false;
                } else {
                    const uint32_t y = static_cast<uint32_t>(x);
                    std::memcpy(st.p + st.used, &y, sizeof y);
                    st.used += 4u;
                }
            } else if constexpr (std::is_floating_point<D>::value) {
                const double x = static_cast<double>(v);
                std::memcpy(st.p + st.used, &x, sizeof x);
                st.used += 8u;
            } else {
                static_assert(sizeof(D) == 0, "unsupported wire type");
                st.ok = false;
            }
        }
        if constexpr (sizeof...(Ts) > 0) {
            pack_fast_rec<I + 1, Ts...>(st, fixed_total, rest...);
        }
    }

    template <class... Ts, std::size_t... I>
    PITLANE_HOT PITLANE_NOINLINE static bool log_known_leaf_impl(uint32_t lvl_desc,
                                                               std::index_sequence<I...>,
                                                               StageArgT<Ts>... xs) noexcept {
        const uint8_t lvl = static_cast<uint8_t>(lvl_desc);
        const uint16_t desc = static_cast<uint16_t>(lvl_desc >> 8u);
        uint8_t* data = g_wire_tls.data;
        const uint32_t off = g_wire_tls.off;
        __builtin_prefetch(data + off, 1, 3);
        __builtin_prefetch(data + off + 64u, 1, 3);
        const int64_t ts = static_cast<int64_t>(wire_tsc_ticks());
        WireLogShardMeta* meta = g_wire_tls.meta;
        const uint32_t shard_bytes = meta->shard_bytes;
        const uint32_t seq_left = g_wire_tls.seq_left;
        const uint32_t used = g_wire_tls.used;
        if (unlikely((seq_left == 0) |
                     (used + kWireMaxRecord > shard_bytes) |
                     (off + kWireMaxRecord > shard_bytes))) {
            return false;
        }
        const uint64_t tail = g_wire_tls.tail;
        CompactLine* rec = reinterpret_cast<CompactLine*>(data + off);
        const uint64_t seq = g_wire_tls.seq_next;
        const uint8_t flags = static_cast<uint8_t>(lvl | 12u);
#if defined(__SSE2__) && defined(__x86_64__)
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&rec->ts_ns), _mm_set_epi64x(
            static_cast<long long>(seq), static_cast<long long>(ts)));
#else
        rec->ts_ns = ts;
        rec->seq = seq;
#endif
        uint32_t fixed_total = 0;
        ((fixed_total += wire_compact_arg_size<Ts>()), ...);
        if (unlikely(fixed_total > kWireCompactCap)) return false;
        FastPackState st{rec->b, 0u, true};
        pack_fast_rec<0, Ts...>(st, fixed_total, xs...);
        if (unlikely(!st.ok)) return false;
        const uint64_t hdr = static_cast<uint64_t>(st.used) |
                             (static_cast<uint64_t>(desc) << 16) |
                             (static_cast<uint64_t>(flags) << 32);
        std::memcpy(reinterpret_cast<uint8_t*>(rec) + 16, &hdr, sizeof hdr);
        g_wire_tls.seq_next = seq + 1;
        --g_wire_tls.seq_left;
        const uint32_t size = wire_compact_entry_size(st.used);
        const uint64_t next_tail = tail + size;
        wire_store_rel(&meta->tail, next_tail);
        g_wire_tls.tail = next_tail;
        g_wire_tls.used = used + size;
        uint32_t next_off = off + size;
        if (next_off == shard_bytes) next_off = 0;
        g_wire_tls.off = next_off;
        wire_store_rlx(&meta->published, wire_load_rlx(&meta->published) + 1);
        if (unlikely((seq & 31u) == 0)) wire_store_rel(&meta->notify, next_tail);
        uint32_t pf_off = next_off;
        if (unlikely(pf_off + kWireMaxRecord > shard_bytes)) pf_off = 0;
        __builtin_prefetch(data + pf_off, 1, 3);
        if (unlikely(__atomic_load_n(&meta->sleeping, __ATOMIC_SEQ_CST) != 0)) {
            __atomic_store_n(&meta->sleeping, 0, __ATOMIC_RELAXED);
            wire_notify(g_wire_tls.ctx->owner);
        }
        return true;
    }

    template <class... Ts>
    PITLANE_INLINE static bool log_known_leaf(uint32_t lvl_desc, StageArgT<Ts>... xs) noexcept {
        return log_known_leaf_impl<Ts...>(lvl_desc, std::index_sequence_for<Ts...>{}, xs...);
    }

    template <class... Ts>
    PITLANE_HOT PITLANE_NOINLINE bool log_enabled_stage(int level, uint64_t sig, StageArgT<Ts>... xs) noexcept {
        if (unlikely(!hot_)) return false;
        if (unlikely(g_wire_tls.gen != gen_)) {
            return log_attach_stage<Ts...>(level, xs...);
        }
        bool slow = level <= 1 || g_wire_tls.shared_shard != 0;
        uint16_t desc = 0;
        if (likely(sig != 0)) {
            const bool cache_ok = (g_wire_tls.shared_shard == 0) & (g_wire_tls.use_tsc != 0);
            if (likely(cache_ok && g_wire_tls.desc_sig == sig)) {
                desc = g_wire_tls.desc_id;
            } else {
                const WireLitCallEntry* base = &g_wire_tls.lit_call[wire_call_slot(sig) * 2u];
                if (likely(base[0].sig == sig)) {
                    desc = base[0].desc;
                    if (cache_ok) {
                        g_wire_tls.desc_sig = sig;
                        g_wire_tls.desc_id = desc;
                    }
                } else if (likely(base[1].sig == sig)) {
                    desc = base[1].desc;
                    if (cache_ok) {
                        g_wire_tls.desc_sig = sig;
                        g_wire_tls.desc_id = desc;
                    }
                } else {
                    slow = true;
                }
            }
        } else {
            slow = true;
        }
        const uint8_t raw = g_wire_tls.use_tsc;
        const int64_t ts = likely(raw != 0) ? wire_tsc_ticks() : wire_sys_realtime_ns();
        if (unlikely(slow)) {
            return log_slow_stage<Ts...>(g_wire_tls.ctx, ts, level, raw, xs...);
        }
        WireLogShardMeta* meta = g_wire_tls.meta;
        const uint32_t shard_bytes = meta->shard_bytes;
        if (unlikely(g_wire_tls.seq_left == 0 ||
                     __atomic_load_n(&meta->sleeping, __ATOMIC_SEQ_CST) != 0 ||
                     g_wire_tls.used + kWireMaxRecord > shard_bytes ||
                     g_wire_tls.off + kWireMaxRecord > shard_bytes)) {
            return log_slow_stage<Ts...>(g_wire_tls.ctx, ts, level, raw, xs...);
        }
        return log_at_stage_fast<Ts...>(ts, level, raw, desc, xs...);
    }

    // Slow/priority lanes are rare: build a stack record, pay CRC32C here so
    // warning/error records stay checksummed across a crash, and route through
    // the multi-producer or reserved-lane path. Kept out of line so the normal
    // hot path has no stack record, canary, or slow-path register pressure.
    template <class... Ts>
    PITLANE_NOINLINE bool log_slow_t(WireLogThreadCtx* ctx, int64_t ts, int level, uint8_t raw_tsc,
                                     const std::tuple<Ts...>* args) noexcept {
        return std::apply([&](const Ts&... xs) { return log_slow(ctx, ts, level, raw_tsc, xs...); }, *args);
    }

    template <class... Ts>
    PITLANE_NOINLINE bool log_slow_dispatch(WireLogThreadCtx* ctx, int64_t ts, int level, uint8_t raw_tsc,
                                            Ts... xs) noexcept {
        using Tup = std::tuple<Ts...>;
        static_assert(sizeof(Tup) <= sizeof(g_wire_tls.slow_args), "slow log arguments exceed TLS staging area");
        Tup* tup = ::new (static_cast<void*>(g_wire_tls.slow_args)) Tup(xs...);
        return log_slow_t(ctx, ts, level, raw_tsc, tup);
    }

    template <class... Ts>
    PITLANE_NOINLINE bool log_slow(WireLogThreadCtx* ctx, int64_t ts, int level, uint8_t raw_tsc, Ts... xs) noexcept {
        wire_sync_tls_to_ctx(ctx);
        struct SyncBack {
            WireLogThreadCtx* c;
            ~SyncBack() noexcept { wire_sync_ctx_to_tls(c); }
        } sync_back{ctx};
        const uint8_t lvl = static_cast<uint8_t>(level < 0 ? 0 : (level > 255 ? 255 : level));
        if (level <= 1 || ctx->shared_shard != 0) {
            // High-priority and overflow lanes keep the tagged legacy payload,
            // because their consumers are multi-producer and need the stamp.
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
        // Normal exclusive lane: resolve call-site literals, register/reuse a
        // persistent descriptor, then write raw scalar bytes into a compact
        // record. A call site is cached in TLS so subsequent calls take the
        // inline fast path with zero literal work.
        constexpr int kLits = static_cast<int>((0 + ... + (wire_is_loglit<Ts>() ? 1 : 0)));
        constexpr int kArgs = static_cast<int>(sizeof...(Ts));
        uint8_t kinds[kWireDescMaxArgs]{};
        uint16_t lits[kWireDescMaxLits]{};
        uint32_t nargs = 0;
        uint32_t nlits = 0;
        bool cacheable = true;
        bool too_many = false;
        auto classify = [&](const auto& v) {
            using D = std::remove_cv_t<std::remove_reference_t<decltype(v)>>;
            if (nargs >= kWireDescMaxArgs) {
                too_many = true;
                return;
            }
            if constexpr (std::is_same<D, LogLit>::value) {
                const uint32_t vlen = v.p ? static_cast<uint32_t>(std::strlen(v.p)) : 0u;
                if (v.hash != 0 && vlen <= kWireLitMaxLen) {
                    const uint16_t ref = resolve_lit_ref_slow(ctx, v.p, vlen, v.hash);
                    if (ref != kWireLitInline) {
                        if (nlits >= kWireDescMaxLits) {
                            too_many = true;
                            return;
                        }
                        kinds[nargs] = kWireKindLit;
                        const uint16_t id = static_cast<uint16_t>(((ref & 0x03u) << 8) | (ref >> 8));
                        lits[nlits++] = id;
                        ++nargs;
                        return;
                    }
                }
                cacheable = false;
                kinds[nargs++] = kWireKindStr;
            } else {
                kinds[nargs++] = wire_compact_kind<D>();
            }
        };
        (classify(xs), ...);
        uint64_t sig = kWireCallSigSeed;
        ((sig = wire_sig_mix(sig, xs)), ...);
        if (sig == 0) sig = 1;
        uint16_t desc = 0xFFFFu;
        if (!too_many) desc = register_desc_slow(ctx, sig, static_cast<uint8_t>(nargs), kinds, lits);
        if (desc != 0xFFFFu) {
            if (cacheable && g_wire_tls.shared_shard == 0 && g_wire_tls.use_tsc != 0 &&
                kArgs <= static_cast<int>(kWireDescMaxArgs) &&
                kLits <= static_cast<int>(kWireDescMaxLits)) {
                WireLitCallEntry* base = &g_wire_tls.lit_call[wire_call_slot(sig) * 2u];
                WireLitCallEntry* dst = nullptr;
                if (base[0].sig == sig) dst = &base[0];
                else if (base[0].sig == 0) dst = &base[0];
                else if (base[1].sig == sig) dst = &base[1];
                else if (base[1].sig == 0) dst = &base[1];
                else dst = &base[0];
                dst->desc = desc;
                dst->sig = sig;
                g_wire_tls.desc_sig = sig;
                g_wire_tls.desc_id = desc;
            }
            CompactLine rec;
            WireCompactPacker pk{rec.b, 0, 1, 0};
            uint32_t arg_idx = 0;
            uint16_t wide_mask = 0;
            auto pack = [&](const auto& v) {
                using D = std::remove_cv_t<std::remove_reference_t<decltype(v)>>;
                if (arg_idx >= nargs) {
                    ++arg_idx;
                    return;
                }
                if constexpr (std::is_same<D, LogLit>::value) {
                    if (kinds[arg_idx] != kWireKindLit) {
                        const char* s = v.p ? v.p : "";
                        pk.append_str_checked(s, static_cast<uint32_t>(std::strlen(s)));
                    }
                } else if constexpr (std::is_same<D, const char*>::value || std::is_same<D, char*>::value) {
                    const char* s = v ? v : "";
                    pk.append_str_checked(s, static_cast<uint32_t>(std::strlen(s)));
                } else if constexpr (std::is_same<D, bool>::value) {
                    const int32_t x = v ? 1 : 0;
                    pk.append_raw_checked(&x, sizeof x);
                } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value && sizeof(D) <= 4) {
                    const int32_t x = static_cast<int32_t>(v);
                    pk.append_raw_checked(&x, sizeof x);
                } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value && sizeof(D) <= 4) {
                    const uint32_t x = static_cast<uint32_t>(v);
                    pk.append_raw_checked(&x, sizeof x);
                } else if constexpr (std::is_integral<D>::value && std::is_signed<D>::value) {
                    const int64_t x = static_cast<int64_t>(v);
                    if (pk.append_i64_compact_checked(x)) wide_mask |= static_cast<uint16_t>(1u << arg_idx);
                } else if constexpr (std::is_integral<D>::value && std::is_unsigned<D>::value) {
                    const uint64_t x = static_cast<uint64_t>(v);
                    if (pk.append_u64_compact_checked(x)) wide_mask |= static_cast<uint16_t>(1u << arg_idx);
                } else if constexpr (std::is_floating_point<D>::value) {
                    const double x = static_cast<double>(v);
                    pk.append_raw_checked(&x, sizeof x);
                }
                ++arg_idx;
            };
            (pack(xs), ...);
            if (unlikely(!pk.ok)) {
                note_drop(ctx, false);
                return false;
            }
            rec.ts_ns = ts;
            rec.used = static_cast<uint16_t>(pk.used);
            rec.desc = desc;
            rec.flags = static_cast<uint8_t>((lvl & 3u) | 4u | (raw_tsc != 0 ? 8u : 0u));
            rec.pad[0] = static_cast<uint8_t>(wide_mask & 0xFFu);
            rec.pad[1] = static_cast<uint8_t>((wide_mask >> 8) & 0xFFu);
            rec.pad[2] = 0;
            if (unlikely(ctx->seq_next >= ctx->seq_end)) refill_seq(ctx);
            rec.seq = ctx->seq_next++;
            return wire_enqueue_compact_slow(this, ctx, rec, pk.used);
        }
        // Fallback for unusual call sites (>16 args, >12 literals or a full
        // descriptor table): tagged payload in the compact record.
        PackedLine tmp;
        WirePacker lpk{tmp.b, 0, 0, 1, 0};
        (pack_arg<true>(lpk, ctx, xs), ...);
        if (unlikely(!lpk.ok)) {
            note_drop(ctx, false);
            return false;
        }
        CompactLine rec;
        std::memcpy(rec.b, tmp.b, lpk.used);
        rec.ts_ns = ts;
        rec.used = static_cast<uint16_t>(lpk.used);
        rec.desc = static_cast<uint16_t>(lpk.nargs);
        rec.flags = static_cast<uint8_t>((lvl & 3u) | 4u | 16u | (raw_tsc != 0 ? 8u : 0u));
        if (unlikely(ctx->seq_next >= ctx->seq_end)) refill_seq(ctx);
        rec.seq = ctx->seq_next++;
        return wire_enqueue_compact_slow(this, ctx, rec, lpk.used);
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
                const uint32_t vlen = v.p ? static_cast<uint32_t>(std::strlen(v.p)) : 0u;
                const uint16_t ref = resolve_lit_ref_slow(ctx, v.p, vlen, v.hash);
                if (ref != kWireLitInline) pk.append_ref(ref);
                else pk.append_str(v.p ? v.p : "", vlen);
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
    static PITLANE_NOINLINE uint16_t register_desc_slow(WireLogThreadCtx* ctx, uint64_t sig, uint8_t nargs,
                                                        const uint8_t* kinds, const uint16_t* lit_ids) noexcept;
    static PITLANE_NOINLINE void note_drop(WireLogThreadCtx* ctx, bool high) noexcept;
    static PITLANE_NOINLINE void refill_seq(WireLogThreadCtx* ctx) noexcept;

    std::atomic<int> min_{3};
    uint64_t gen_{0};
    WireLogImpl* impl_{nullptr};
    WireLogHot* hot_{nullptr};
    uint8_t count_filtered_{0};
};

}  // namespace pitlane
