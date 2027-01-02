#include "pitlane/util/wirelog.hpp"

#include "pitlane/time/tsc.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <new>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#if defined(__linux__)
#include <sys/eventfd.h>
#endif

namespace pitlane {

WireClockState g_wire_clock{};

namespace {

int64_t sys_realtime_ns() noexcept {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

TscClock g_tsc;
std::atomic<uint8_t> g_clock_started{0};

void init_wire_clock() noexcept {
    uint8_t expected = 0;
    if (!g_clock_started.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) return;
    if (!g_tsc.calibrate(1000)) return;
    const CycleScale& sc = g_tsc.scale();
    uint64_t mult = 0;
    if (sc.on && sc.shift <= 32u) {
        const __uint128_t wide = static_cast<__uint128_t>(sc.mult) << (32u - sc.shift);
        if ((wide >> 64) == 0) mult = static_cast<uint64_t>(wide);
    } else if (sc.on) {
        mult = sc.mult >> (sc.shift - 32u);
    }
    if (mult == 0) return;
    g_wire_clock.base_tsc = g_tsc.base_tsc();
    g_wire_clock.mult = mult;
    g_wire_clock.base_ns = g_tsc.base_ns();
    uint64_t mono = 0;
    const int64_t real = sys_realtime_ns();
    if (g_tsc.now_ns(mono)) {
        g_wire_clock.base_wall_ns.store(g_tsc.base_ns() + real - static_cast<int64_t>(mono),
                                        std::memory_order_relaxed);
    } else {
        g_wire_clock.base_wall_ns.store(real, std::memory_order_relaxed);
    }
    g_wire_clock.ready.store(1, std::memory_order_release);
}

void sync_wire_clock() noexcept {
    uint64_t mono = 0;
    if (!g_tsc.now_ns(mono)) return;
    const int64_t real = sys_realtime_ns();
    g_wire_clock.base_wall_ns.store(g_wire_clock.base_ns + real - static_cast<int64_t>(mono),
                                    std::memory_order_relaxed);
}

// ---- formatting helpers (shared by backend, recovery, and crash flush) ----

struct LineOut {
    char* p;
    char* end;

    PITLANE_INLINE void ch(char c) noexcept {
        if (p < end) *p++ = c;
    }
    PITLANE_INLINE void bytes(const char* s, std::size_t n) noexcept {
        if (!s || n == 0) return;
        const std::size_t room = static_cast<std::size_t>(end - p);
        if (n > room) n = room;
        if (n == 0) return;
        char* d = p;
        if (n >= 16) {
            if (n <= 32) {
                std::memcpy(d, s, 16);
                std::memcpy(d + n - 16, s + n - 16, 16);
            } else if (n <= 64) {
                std::memcpy(d, s, 32);
                std::memcpy(d + n - 32, s + n - 32, 32);
            } else {
                std::memcpy(d, s, n);
            }
            p = d + n;
            return;
        }
        if (n >= 8) {
            std::memcpy(d, s, 8);
            std::memcpy(d + n - 8, s + n - 8, 8);
        } else if (n >= 4) {
            std::memcpy(d, s, 4);
            std::memcpy(d + n - 4, s + n - 4, 4);
        } else if (n >= 2) {
            std::memcpy(d, s, 2);
            if (n == 3) d[2] = s[2];
        } else {
            d[0] = s[0];
        }
        p = d + n;
    }
    void str(const char* s) noexcept {
        if (s) bytes(s, static_cast<std::size_t>(std::strlen(s)));
    }
};

struct DigitTable {
    char s[200];
    constexpr DigitTable() : s{} {
        for (int i = 0; i < 100; ++i) {
            s[2 * i] = static_cast<char>('0' + i / 10);
            s[2 * i + 1] = static_cast<char>('0' + i % 10);
        }
    }
};
inline constexpr DigitTable kDigits{};

PITLANE_INLINE void put_u64(LineOut& o, uint64_t v) noexcept {
    if (v < 10) {
        o.ch(static_cast<char>('0' + v));
        return;
    }
    if (v < 100) {
        o.bytes(kDigits.s + v * 2, 2);
        return;
    }
    if (v < 1000) {
        const uint32_t h = static_cast<uint32_t>(v) / 100u;
        const uint32_t r = static_cast<uint32_t>(v) - h * 100u;
        o.ch(static_cast<char>('0' + h));
        o.bytes(kDigits.s + r * 2, 2);
        return;
    }
    char tmp[20];
    char* t = tmp + 20;
    while (v >= 100) {
        const uint32_t r = static_cast<uint32_t>(v % 100);
        v /= 100;
        t -= 2;
        const char* d = kDigits.s + r * 2;
        t[0] = d[0];
        t[1] = d[1];
    }
    if (v < 10) {
        *--t = static_cast<char>('0' + v);
    } else {
        t -= 2;
        const char* d = kDigits.s + v * 2;
        t[0] = d[0];
        t[1] = d[1];
    }
    o.bytes(t, static_cast<std::size_t>((tmp + 20) - t));
}

PITLANE_INLINE void put_i64(LineOut& o, int64_t v) noexcept {
    if (v < 0) {
        o.ch('-');
        put_u64(o, static_cast<uint64_t>(-(v + 1)) + 1u);
    } else {
        put_u64(o, static_cast<uint64_t>(v));
    }
}

struct TimeFmt {
    int64_t sec{-1};
    char date[19]{};
    int64_t last_ts{-1};
    uint32_t last_frac{0};
};

// Civil date from days since 1970-01-01 (Howard Hinnant's algorithm). No libc
// time-zone or locale state, so the same code is safe inside a signal handler.
void civil_from_days(int64_t z, int& y, unsigned& m, unsigned& d) noexcept {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t yy = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3u : static_cast<unsigned>(-9));
    y = static_cast<int>(yy + (m <= 2));
}

void format_date_cached(TimeFmt& tc, int64_t sec) noexcept {
    if (sec == tc.sec) return;
    if (sec < 0) sec = 0;
    const int64_t days = sec / 86400;
    int64_t rem = sec - days * 86400;
    int y = 1970;
    unsigned m = 1, d = 1;
    civil_from_days(days, y, m, d);
    const unsigned hour = static_cast<unsigned>(rem / 3600);
    rem -= static_cast<int64_t>(hour) * 3600;
    const unsigned min = static_cast<unsigned>(rem / 60);
    const unsigned s = static_cast<unsigned>(rem - static_cast<int64_t>(min) * 60);
    char* p = tc.date;
    const int yy = y < 0 ? 0 : y;
    p[0] = static_cast<char>('0' + (yy / 1000) % 10);
    p[1] = static_cast<char>('0' + (yy / 100) % 10);
    p[2] = static_cast<char>('0' + (yy / 10) % 10);
    p[3] = static_cast<char>('0' + yy % 10);
    p[4] = '-';
    p[5] = static_cast<char>('0' + (m / 10) % 10);
    p[6] = static_cast<char>('0' + m % 10);
    p[7] = '-';
    p[8] = static_cast<char>('0' + (d / 10) % 10);
    p[9] = static_cast<char>('0' + d % 10);
    p[10] = 'T';
    p[11] = static_cast<char>('0' + (hour / 10) % 10);
    p[12] = static_cast<char>('0' + hour % 10);
    p[13] = ':';
    p[14] = static_cast<char>('0' + (min / 10) % 10);
    p[15] = static_cast<char>('0' + min % 10);
    p[16] = ':';
    p[17] = static_cast<char>('0' + (s / 10) % 10);
    p[18] = static_cast<char>('0' + s % 10);
    tc.sec = sec;
}

PITLANE_INLINE void append_ts(LineOut& o, int64_t ts_ns, TimeFmt& tc) noexcept {
    int64_t sec = 0;
    uint32_t frac = 0;
    if (likely(tc.last_ts >= 0 && ts_ns >= tc.last_ts && ts_ns - tc.last_ts < 2000000000ll)) {
        const uint64_t f = static_cast<uint64_t>(tc.last_frac) + static_cast<uint64_t>(ts_ns - tc.last_ts);
        if (likely(f < 1000000000ull)) {
            sec = tc.sec;
            frac = static_cast<uint32_t>(f);
        } else {
            const uint64_t add = f / 1000000000ull;
            sec = tc.sec + static_cast<int64_t>(add);
            frac = static_cast<uint32_t>(f - add * 1000000000ull);
        }
    } else {
        sec = ts_ns / 1000000000ll;
        int64_t ns = ts_ns - sec * 1000000000ll;
        if (ns < 0) {
            ns += 1000000000ll;
            --sec;
        }
        if (sec < 0) {
            sec = 0;
            ns = 0;
        }
        frac = static_cast<uint32_t>(ns);
    }
    if (unlikely(sec != tc.sec)) format_date_cached(tc, sec);
    tc.last_ts = ts_ns;
    tc.last_frac = frac;
    uint32_t f = frac;
    const uint32_t d0 = f / 100000000u;
    f -= d0 * 100000000u;
    const uint32_t p1 = f / 1000000u;
    f -= p1 * 1000000u;
    const uint32_t p2 = f / 10000u;
    f -= p2 * 10000u;
    const uint32_t p3 = f / 100u;
    f -= p3 * 100u;
    const uint32_t p4 = f;
    const char* t1 = kDigits.s + p1 * 2;
    const char* t2 = kDigits.s + p2 * 2;
    const char* t3 = kDigits.s + p3 * 2;
    const char* t4 = kDigits.s + p4 * 2;
    if (likely(o.end - o.p >= 30)) {
        char* d = o.p;
        std::memcpy(d, tc.date, 19);
        d[19] = '.';
        d[20] = static_cast<char>('0' + d0);
        d[21] = t1[0];
        d[22] = t1[1];
        d[23] = t2[0];
        d[24] = t2[1];
        d[25] = t3[0];
        d[26] = t3[1];
        d[27] = t4[0];
        d[28] = t4[1];
        d[29] = 'Z';
        o.p = d + 30;
        return;
    }
    o.bytes(tc.date, 19);
    o.ch('.');
    o.ch(static_cast<char>('0' + d0));
    o.ch(t1[0]);
    o.ch(t1[1]);
    o.ch(t2[0]);
    o.ch(t2[1]);
    o.ch(t3[0]);
    o.ch(t3[1]);
    o.ch(t4[0]);
    o.ch(t4[1]);
    o.ch('Z');
}

struct FormatCtx {
    const char* modpid{nullptr};
    uint32_t modpid_len{0};
    TimeFmt time;
    uint32_t last_tid{0xFFFFFFFFu};
    uint32_t tid_len{0};
    char tid_text[24]{};
    const WireLitEntry* lit_entries{nullptr};
    const uint8_t* lit_arena{nullptr};
    const WireDescEntry* desc_entries{nullptr};
};

// Fixed-point formatter used only by the async-signal-safe crash flush.
void append_double_safe(LineOut& o, double v) noexcept {
    if (!(v == v)) {
        o.str("nan");
        return;
    }
    if (v > 1.7976931348623157e308) {
        o.str("inf");
        return;
    }
    if (v < -1.7976931348623157e308) {
        o.str("-inf");
        return;
    }
    if (v < 0) {
        o.ch('-');
        v = -v;
    }
    if (v >= 1.0e15) {
        if (v < 1.8e19) {
            put_u64(o, static_cast<uint64_t>(v + 0.5));
            o.str(".000000");
        } else {
            o.str("large");
        }
        return;
    }
    const uint64_t scaled = static_cast<uint64_t>(v * 1000000.0 + 0.5);
    put_u64(o, scaled / 1000000ull);
    o.ch('.');
    uint32_t frac = static_cast<uint32_t>(scaled % 1000000ull);
    char digits[6];
    for (int i = 5; i >= 0; --i) {
        digits[i] = static_cast<char>('0' + (frac % 10u));
        frac /= 10u;
    }
    o.bytes(digits, 6);
}

PITLANE_INLINE int64_t record_ts_ns(const PackedLine& rec) noexcept {
    return rec.raw_tsc() ? wire_ticks_to_ns(static_cast<uint64_t>(rec.ts_ns)) : rec.ts_ns;
}

PITLANE_NOINLINE void append_double_out(LineOut& o, double v, bool signal_safe) noexcept {
    if (signal_safe) {
        append_double_safe(o, v);
        return;
    }
    char num[64];
    const int k = std::snprintf(num, sizeof num, "%.6f", v);
    if (k > 0) {
        const std::size_t n = k < static_cast<int>(sizeof num) ? static_cast<std::size_t>(k) : sizeof num - 1;
        o.bytes(num, n);
    }
}

std::size_t format_line(const PackedLine& rec, char* out, std::size_t cap, FormatCtx& fc,
                        bool signal_safe) noexcept {
    if (!out || cap < 2) return 0;
    LineOut o{out, out + cap - 1};
    append_ts(o, record_ts_ns(rec), fc.time);
    o.ch(' ');
    const uint8_t lv = rec.level_val();
    o.ch(lv == 0 ? 'E' : (lv == 1 ? 'W' : (lv >= 3 ? 'D' : 'I')));
    if (fc.modpid) o.bytes(fc.modpid, fc.modpid_len);
    if (rec.tid == fc.last_tid) {
        o.bytes(fc.tid_text, fc.tid_len);
    } else {
        LineOut to{fc.tid_text, fc.tid_text + sizeof(fc.tid_text)};
        to.bytes(" tid=", 5);
        put_u64(to, rec.tid);
        fc.tid_len = static_cast<uint32_t>(to.p - fc.tid_text);
        fc.last_tid = rec.tid;
        o.bytes(fc.tid_text, fc.tid_len);
    }
    o.bytes(" seq=", 5);
    put_u64(o, rec.seq);
    o.bytes(" | ", 3);
    const uint8_t* p = rec.b;
    const uint8_t* end = rec.b + (rec.used <= PackedLine::Cap ? rec.used : PackedLine::Cap);
    for (uint8_t i = 0; i < rec.nargs; ++i) {
        if (p >= end) break;
        const uint8_t tag = *p++;
        if (tag >= 0x80u) {
            if (tag > 0x83u || p >= end) { i = rec.nargs; break; }
            const uint16_t id = static_cast<uint16_t>((static_cast<uint16_t>(tag & 0x03u) << 8) | *p++);
            if (!fc.lit_entries || !fc.lit_arena || id >= kWireLitSlots) { i = rec.nargs; break; }
            const WireLitEntry& e = fc.lit_entries[id];
            const uint64_t h = __atomic_load_n(&e.hash, __ATOMIC_ACQUIRE);
            if (h == 0 || static_cast<uint32_t>(e.off) + static_cast<uint32_t>(e.len) > kWireLitArenaBytes) {
                i = rec.nargs;
                break;
            }
            o.bytes(reinterpret_cast<const char*>(fc.lit_arena + e.off), e.len);
            o.ch(' ');
            continue;
        }
        if (tag >= 0x40u) {
            const uint32_t l = tag & 0x3Fu;
            if (p + l > end) { i = rec.nargs; break; }
            o.bytes(reinterpret_cast<const char*>(p), l);
            p += l;
            o.ch(' ');
            continue;
        }
        switch (tag) {
        case 0: {
            if (p + 4 > end) { i = rec.nargs; break; }
            int32_t v = 0;
            std::memcpy(&v, p, 4);
            p += 4;
            put_i64(o, v);
            break;
        }
        case 1: {
            if (p + 4 > end) { i = rec.nargs; break; }
            uint32_t v = 0;
            std::memcpy(&v, p, 4);
            p += 4;
            put_u64(o, v);
            break;
        }
        case 2: {
            if (p + 8 > end) { i = rec.nargs; break; }
            int64_t v = 0;
            std::memcpy(&v, p, 8);
            p += 8;
            put_i64(o, v);
            break;
        }
        case 3: {
            if (p + 8 > end) { i = rec.nargs; break; }
            uint64_t v = 0;
            std::memcpy(&v, p, 8);
            p += 8;
            put_u64(o, v);
            break;
        }
        case 4: {
            if (p + 8 > end) { i = rec.nargs; break; }
            double v = 0;
            std::memcpy(&v, p, 8);
            p += 8;
            append_double_out(o, v, signal_safe);
            break;
        }
        case 5: {
            if (p + 2 > end) { i = rec.nargs; break; }
            uint16_t l = 0;
            std::memcpy(&l, p, 2);
            p += 2;
            if (p + l > end) { i = rec.nargs; break; }
            o.bytes(reinterpret_cast<const char*>(p), l);
            p += l;
            break;
        }
        default:
            i = rec.nargs;
            break;
        }
        o.ch(' ');
    }
    if (o.p < o.end) {
        *o.p++ = '\n';
    } else if (o.p > out) {
        o.p[-1] = '\n';
    }
    return static_cast<std::size_t>(o.p - out);
}
bool validate_record(const PackedLine& rec, const FormatCtx* fc) noexcept;

PITLANE_INLINE int64_t compact_ts_ns(const CompactLine& rec) noexcept {
    return rec.raw_tsc() ? wire_ticks_to_ns(static_cast<uint64_t>(rec.ts_ns)) : rec.ts_ns;
}

void compact_to_packed(const CompactLine& rec, uint32_t tid, PackedLine& out) noexcept {
    out.ts_ns = rec.ts_ns;
    out.seq = rec.seq;
    out.tid = tid;
    out.checksum = 0;
    out.used = rec.used;
    out.nargs = static_cast<uint8_t>(rec.desc);
    out.flags = rec.flags;
    const uint32_t n = rec.used <= PackedLine::Cap ? rec.used : PackedLine::Cap;
    std::memcpy(out.b, rec.b, n);
}

std::size_t format_line_compact(const CompactLine& rec, uint32_t tid, const WireDescEntry& desc, char* out,
                                std::size_t cap, FormatCtx& fc, bool signal_safe) noexcept {
    if (!out || cap < 2) return 0;
    LineOut o{out, out + cap - 1};
    append_ts(o, compact_ts_ns(rec), fc.time);
    o.ch(' ');
    const uint8_t lv = rec.level_val();
    o.ch(lv == 0 ? 'E' : (lv == 1 ? 'W' : (lv >= 3 ? 'D' : 'I')));
    if (fc.modpid) o.bytes(fc.modpid, fc.modpid_len);
    if (tid == fc.last_tid) {
        o.bytes(fc.tid_text, fc.tid_len);
    } else {
        LineOut to{fc.tid_text, fc.tid_text + sizeof(fc.tid_text)};
        to.bytes(" tid=", 5);
        put_u64(to, tid);
        fc.tid_len = static_cast<uint32_t>(to.p - fc.tid_text);
        fc.last_tid = tid;
        o.bytes(fc.tid_text, fc.tid_len);
    }
    o.bytes(" seq=", 5);
    put_u64(o, rec.seq);
    o.bytes(" | ", 3);
    const uint8_t* p = rec.b;
    const uint8_t* end = rec.b + (rec.used <= kWireCompactCap ? rec.used : kWireCompactCap);
    const uint32_t nargs = desc.nargs <= kWireDescMaxArgs ? desc.nargs : kWireDescMaxArgs;
    const uint16_t wide_mask = static_cast<uint16_t>(rec.pad[0] | (static_cast<uint16_t>(rec.pad[1]) << 8));
    uint32_t lit_idx = 0;
    for (uint32_t i = 0; i < nargs; ++i) {
        const uint8_t kind = desc.kinds[i];
        if (kind == kWireKindLit) {
            if (lit_idx >= kWireDescMaxLits) break;
            const uint16_t id = desc.lits[lit_idx++];
            if (!fc.lit_entries || !fc.lit_arena || id >= kWireLitSlots) break;
            const WireLitEntry& e = fc.lit_entries[id];
            const uint64_t h = __atomic_load_n(&e.hash, __ATOMIC_ACQUIRE);
            if (h == 0 || static_cast<uint32_t>(e.off) + static_cast<uint32_t>(e.len) > kWireLitArenaBytes) break;
            o.bytes(reinterpret_cast<const char*>(fc.lit_arena + e.off), e.len);
            o.ch(' ');
            continue;
        }
        if (kind == kWireKindStr) {
            if (p >= end) break;
            uint32_t l = *p++;
            if (l == 0xFFu) {
                if (p + 2 > end) break;
                uint16_t l16 = 0;
                std::memcpy(&l16, p, 2);
                p += 2;
                l = l16;
            }
            if (p + l > end) break;
            o.bytes(reinterpret_cast<const char*>(p), l);
            p += l;
            o.ch(' ');
            continue;
        }
        if (kind == kWireKindI32) {
            if (p + 4 > end) break;
            int32_t v = 0;
            std::memcpy(&v, p, 4);
            p += 4;
            put_i64(o, v);
        } else if (kind == kWireKindU32) {
            if (p + 4 > end) break;
            uint32_t v = 0;
            std::memcpy(&v, p, 4);
            p += 4;
            put_u64(o, v);
        } else if (kind == kWireKindI64) {
            if (wide_mask & (1u << i)) {
                if (p + 8 > end) break;
                int64_t v = 0;
                std::memcpy(&v, p, 8);
                p += 8;
                put_i64(o, v);
            } else {
                if (p + 4 > end) break;
                int32_t v = 0;
                std::memcpy(&v, p, 4);
                p += 4;
                put_i64(o, v);
            }
        } else if (kind == kWireKindU64) {
            if (wide_mask & (1u << i)) {
                if (p + 8 > end) break;
                uint64_t v = 0;
                std::memcpy(&v, p, 8);
                p += 8;
                put_u64(o, v);
            } else {
                if (p + 4 > end) break;
                uint32_t v = 0;
                std::memcpy(&v, p, 4);
                p += 4;
                put_u64(o, v);
            }
        } else if (kind == kWireKindF64) {
            if (p + 8 > end) break;
            double v = 0;
            std::memcpy(&v, p, 8);
            p += 8;
            append_double_out(o, v, signal_safe);
        } else {
            break;
        }
        o.ch(' ');
    }
    if (o.p < o.end) {
        *o.p++ = '\n';
    } else if (o.p > out) {
        o.p[-1] = '\n';
    }
    return static_cast<std::size_t>(o.p - out);
}

bool validate_compact(const CompactLine& rec, uint32_t tid, const WireDescEntry* desc, const FormatCtx* fc) noexcept {
    if (!rec.is_ok() || rec.used > kWireCompactCap) return false;
    if (rec.legacy_payload()) {
        PackedLine tmp;
        compact_to_packed(rec, tid, tmp);
        return validate_record(tmp, fc);
    }
    if (!desc || desc->hash == 0 || desc->nargs > kWireDescMaxArgs) return false;
    const uint8_t* p = rec.b;
    const uint8_t* end = rec.b + rec.used;
    const uint16_t wide_mask = static_cast<uint16_t>(rec.pad[0] | (static_cast<uint16_t>(rec.pad[1]) << 8));
    uint32_t lit_idx = 0;
    for (uint32_t i = 0; i < desc->nargs; ++i) {
        const uint8_t kind = desc->kinds[i];
        if (kind == kWireKindLit) {
            if (lit_idx >= kWireDescMaxLits) return false;
            const uint16_t id = desc->lits[lit_idx++];
            if (!fc || !fc->lit_entries || !fc->lit_arena || id >= kWireLitSlots) return false;
            const WireLitEntry& e = fc->lit_entries[id];
            const uint64_t h = __atomic_load_n(&e.hash, __ATOMIC_ACQUIRE);
            if (h == 0 || static_cast<uint32_t>(e.off) + static_cast<uint32_t>(e.len) > kWireLitArenaBytes) return false;
        } else if (kind == kWireKindStr) {
            if (p >= end) return false;
            uint32_t l = *p++;
            if (l == 0xFFu) {
                if (p + 2 > end) return false;
                uint16_t l16 = 0;
                std::memcpy(&l16, p, 2);
                p += 2;
                l = l16;
            }
            if (p + l > end) return false;
            p += l;
        } else if (kind == kWireKindI32 || kind == kWireKindU32) {
            if (p + 4 > end) return false;
            p += 4;
        } else if (kind == kWireKindI64 || kind == kWireKindU64) {
            const uint32_t n = (wide_mask & (1u << i)) ? 8u : 4u;
            if (p + n > end) return false;
            p += n;
        } else if (kind == kWireKindF64) {
            if (p + 8 > end) return false;
            p += 8;
        } else {
            return false;
        }
    }
    return p == end;
}

bool validate_record(const PackedLine& rec, const FormatCtx* fc) noexcept {
    if (!rec.is_ok() || rec.used > PackedLine::Cap) return false;
    // The background writer fills the CRC32C before the record is persisted;
    // records still pending at SIGKILL have checksum 0 and are checked only for
    // structure and literal references.
    if (rec.checksum != 0 && rec.checksum != wire_record_crc(&rec)) return false;
    const uint8_t* p = rec.b;
    const uint8_t* end = rec.b + rec.used;
    for (int i = 0; i < rec.nargs; ++i) {
        if (p >= end) return false;
        const uint8_t tag = *p++;
        if (tag >= 0x80u) {
            if (tag > 0x83u || p >= end) return false;
            const uint16_t id = static_cast<uint16_t>((static_cast<uint16_t>(tag & 0x03u) << 8) | *p++);
            if (!fc || !fc->lit_entries || !fc->lit_arena || id >= kWireLitSlots) return false;
            const WireLitEntry& e = fc->lit_entries[id];
            const uint64_t h = __atomic_load_n(&e.hash, __ATOMIC_ACQUIRE);
            if (h == 0 || static_cast<uint32_t>(e.off) + static_cast<uint32_t>(e.len) > kWireLitArenaBytes) {
                return false;
            }
            continue;
        }
        if (tag >= 0x40u) {
            const uint32_t l = tag & 0x3Fu;
            if (p + l > end) return false;
            p += l;
            continue;
        }
        uint32_t need = 0;
        switch (tag) {
        case 0:
        case 1: need = 4; break;
        case 2:
        case 3:
        case 4: need = 8; break;
        case 5: {
            if (p + 2 > end) return false;
            uint16_t l = 0;
            std::memcpy(&l, p, 2);
            p += 2;
            if (p + l > end) return false;
            p += l;
            continue;
        }
        default:
            return false;
        }
        if (p + need > end) return false;
        p += need;
    }
    return p == end;
}

uint64_t env_u64(const char* name, uint64_t def) noexcept {
    const char* v = std::getenv(name);
    if (!v || !v[0]) return def;
    char* end = nullptr;
    const unsigned long long x = std::strtoull(v, &end, 10);
    return end && end != v ? static_cast<uint64_t>(x) : def;
}

bool env_flag(const char* name, bool def) noexcept {
    const char* v = std::getenv(name);
    if (!v || !v[0]) return def;
    const char c = v[0];
    if (c == '0' || c == 'f' || c == 'F' || c == 'n' || c == 'N') return false;
    if (c == '1' || c == 't' || c == 'T' || c == 'y' || c == 'Y') return true;
    return def;
}

void copy_bounded(char* out, std::size_t cap, const char* s) noexcept {
    if (!out || cap == 0) return;
    if (!s) s = "";
    std::size_t n = std::strlen(s);
    if (n >= cap) n = cap - 1;
    std::memcpy(out, s, n);
    out[n] = 0;
}

void derive_module(const char* path, char* out, std::size_t cap, const char* explicit_name) noexcept {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (explicit_name && explicit_name[0]) {
        copy_bounded(out, cap, explicit_name);
        return;
    }
    if (!path || !path[0]) {
        copy_bounded(out, cap, "log");
        return;
    }
    const char* base = std::strrchr(path, '/');
    base = base ? base + 1 : path;
    char tmp[128];
    copy_bounded(tmp, sizeof tmp, base);
    char* dot = std::strrchr(tmp, '.');
    if (dot && dot != tmp) *dot = 0;
    const char* name = tmp;
    if (std::strncmp(name, "wire-", 5) == 0) name += 5;
    if (!name[0] || std::strcmp(name, "wire") == 0) name = "live";
    copy_bounded(out, cap, name);
}

void write_all_fd(int fd, const char* data, std::size_t n, bool& failed) noexcept {
    if (fd < 0) return;
    std::size_t off = 0;
    while (off < n) {
        const ssize_t w = ::write(fd, data + off, n - off);
        if (w > 0) {
            off += static_cast<std::size_t>(w);
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        failed = true;
        break;
    }
}

// ---- recovery file layout ----

struct alignas(kCacheLine) RecoveryHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t pid;
    uint32_t clean;
    uint64_t created_ns;
    uint64_t shard_bytes;
    uint64_t reserved[4];
};
static_assert(sizeof(RecoveryHeader) == kCacheLine, "recovery header layout");

constexpr uint32_t kRecMagic = 0x574c5235u;  // WLR5
constexpr uint32_t kRecVersion = 7u;
constexpr uint32_t kWireShardBytesCaller = kWireShardBytes;
constexpr uint32_t kWireShardBytesThread = 52u * 1024u * 1024u;
constexpr std::size_t kRecOffShards = sizeof(RecoveryHeader);
constexpr std::size_t kRecOffData = 4096;
constexpr std::size_t kRecLitBytes = sizeof(WireLitHeader) + static_cast<std::size_t>(kWireLitSlots) * sizeof(WireLitEntry) +
                                     static_cast<std::size_t>(kWireLitArenaBytes);
constexpr std::size_t kRecDescBytes = sizeof(WireDescHeader) +
                                      static_cast<std::size_t>(kWireDescSlots) * sizeof(WireDescEntry);
static_assert(kRecOffShards + static_cast<std::size_t>(kWireShards) * sizeof(WireLogShardMeta) <= kRecOffData,
              "recovery shard meta layout");

constexpr int kMaxLoggers = 32;
std::atomic<WireLogImpl*> g_loggers[kMaxLoggers];
std::atomic<uint64_t> g_logger_gen{0};

volatile sig_atomic_t g_in_crash = 0;

void prefault_range(void* p, std::size_t n) noexcept {
    if (!p || n == 0) return;
#if defined(__linux__) && defined(MADV_POPULATE_WRITE)
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~static_cast<uintptr_t>(4095);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(p) + n + 4095) & ~static_cast<uintptr_t>(4095);
    constexpr uintptr_t kChunk = 128u * 1024u;
    while (a < end) {
        const std::size_t len = static_cast<std::size_t>((end - a) < kChunk ? (end - a) : kChunk);
        (void)::madvise(reinterpret_cast<void*>(a), len, MADV_POPULATE_WRITE);
        a += len;
    }
#else
    (void)p;
    (void)n;
#endif
}

void wake_fd_signal(WireLogImpl* im) noexcept;
void crash_handler(int sig) noexcept;

}  // namespace

int64_t wire_sys_realtime_ns() noexcept { return sys_realtime_ns(); }

struct WireLogImpl {
    WireLogHot hot;
    std::atomic<uint32_t> pf_done[kWireShards];
    WireLog* owner{nullptr};
    bool mirror_stderr{true};
    bool fsync_enabled{false};
    bool recovery_enabled{true};
    bool thr_on{false};
    bool is_mapped{false};
    char path[512]{};
    char module[40]{};
    char rec_path[600]{};
    char modpid[160]{};
    uint32_t modpid_len{0};
    uint32_t pid{0};
    uint64_t max_bytes{64ull * 1024ull * 1024ull};
    int rotate_keep{5};
    uint64_t spin_us{5000};
    uint8_t spin_wait{0};
    uint32_t poll_pauses{64};
    std::atomic<int> fd{-1};
    uint64_t file_bytes{0};
    uint64_t retry_after_us{0};
    uint64_t backoff_us{10000};
    uint64_t last_diag_us{0};
    int rec_fd{-1};
    void* region{nullptr};
    RecoveryHeader* rec_hdr{nullptr};
    uint32_t shard_bytes{0};
    uint32_t shard_mask{0};
    std::size_t rec_lit_off{0};
    std::size_t rec_desc_off{0};
    std::size_t rec_size{0};
    WireLitHeader* lit_hdr{nullptr};
    WireLitEntry* lit_entries{nullptr};
    uint8_t* lit_arena{nullptr};
    WireDescHeader* desc_hdr{nullptr};
    WireDescEntry* desc_entries{nullptr};
    std::atomic<uint32_t> lit_lock{0};
    int wake_fd{-1};
    pthread_t thr{};
    std::atomic<uint8_t> running{0};
    // Backend-written statistics live on their own cache line so producer
    // sequence refills never share a line with per-batch backend updates.
    alignas(64) std::atomic<uint64_t> drained{0};
    std::atomic<uint64_t> write_errors{0};
    std::atomic<uint64_t> bytes_written{0};
    std::atomic<uint64_t> batches{0};
    std::atomic<uint64_t> high_water{0};
    std::atomic<uint64_t> rotations{0};
    std::atomic<uint64_t> recovered{0};
    std::atomic<uint64_t> recovery_skipped{0};
    std::atomic<uint64_t> reopens{0};
    std::atomic<uint64_t> fsyncs{0};
    std::atomic<uint64_t> high_dropped_stat{0};
    alignas(64) std::atomic<uint64_t> next_seq{0};
    alignas(64) std::atomic<uint64_t> dropped_overflow{0};
    std::atomic<uint64_t> filtered_overflow{0};
    FormatCtx fmt;
    char outbuf[65536];
    uint64_t last_stats_us{0};
    uint64_t last_stats_dropped{0};
    uint64_t last_stats_errors{0};
};

namespace {

uint8_t* shard_data(const WireLogImpl* im, uint32_t idx) noexcept {
    return im->hot.data + static_cast<std::size_t>(idx) * im->shard_bytes;
}

uint64_t now_us_fast() noexcept { return static_cast<uint64_t>(wire_realtime_ns() / 1000); }

uint64_t sum_published(const WireLogImpl* im) noexcept {
    uint64_t total = 0;
    for (uint32_t i = 0; i < kWireShards; ++i) total += wire_load_rlx(&im->hot.shards[i].published);
    return total;
}

uint64_t sum_slots(const std::atomic<uint64_t>* slots, const std::atomic<uint64_t>& overflow) noexcept {
    uint64_t total = overflow.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < kWireSlots; ++i) total += slots[i].load(std::memory_order_relaxed);
    return total;
}

uint64_t total_dropped(const WireLogImpl* im) noexcept {
    return sum_slots(im->hot.dropped_slots, im->dropped_overflow);
}

uint64_t total_filtered(const WireLogImpl* im) noexcept {
    return sum_slots(im->hot.filtered_slots, im->filtered_overflow);
}

int create_wake_fd(WireLogImpl* im) noexcept {
#if defined(__linux__)
    const int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return -1;
    im->wake_fd = fd;
    im->hot.wake_wr = fd;
    return 0;
#else
    int p[2];
    if (::pipe(p) != 0) return -1;
    for (int i = 0; i < 2; ++i) {
        const int fl = ::fcntl(p[i], F_GETFL, 0);
        if (fl >= 0) (void)::fcntl(p[i], F_SETFL, fl | O_NONBLOCK);
        (void)::fcntl(p[i], F_SETFD, FD_CLOEXEC);
    }
    im->wake_fd = p[0];
    im->hot.wake_wr = p[1];
    return 0;
#endif
}

void wake_fd_signal(WireLogImpl* im) noexcept {
    const int wr = im->hot.wake_wr;
    if (wr < 0) return;
#if defined(__linux__)
    uint64_t one = 1;
    const ssize_t ignored = ::write(wr, &one, sizeof one);
#else
    const char c = 1;
    const ssize_t ignored = ::write(wr, &c, 1);
#endif
    (void)ignored;
}

void set_sleep_flags(WireLogImpl* im, uint64_t v, std::memory_order order) noexcept {
    im->hot.sleeping.store(static_cast<uint8_t>(v), order);
    for (uint32_t i = 0; i < kWireShards; ++i)
        __atomic_store_n(&im->hot.shards[i].sleeping, v, order);
}

void poke_backend(WireLogImpl* im) noexcept {
    if (im->hot.mode != WireLog::kThread || im->hot.thr_active.load(std::memory_order_relaxed) == 0) return;
    if (im->hot.sleeping.exchange(0, std::memory_order_acq_rel) != 0) {
        for (uint32_t i = 0; i < kWireShards; ++i)
            __atomic_store_n(&im->hot.shards[i].sleeping, 0ull, std::memory_order_relaxed);
        wake_fd_signal(im);
    }
}

void consume_wake(WireLogImpl* im) noexcept {
    if (im->wake_fd < 0) return;
#if defined(__linux__)
    uint64_t v = 0;
    while (::read(im->wake_fd, &v, sizeof v) == static_cast<ssize_t>(sizeof v)) {
    }
#else
    char buf[64];
    while (::read(im->wake_fd, buf, sizeof buf) > 0) {
    }
#endif
}

void poll_wake(WireLogImpl* im, int timeout_ms) noexcept {
    if (im->wake_fd < 0) {
        if (timeout_ms > 0) {
            timespec ts{timeout_ms / 1000, (timeout_ms % 1000) * 1000000L};
            nanosleep(&ts, nullptr);
        }
        return;
    }
    struct pollfd pfd {};
    pfd.fd = im->wake_fd;
    pfd.events = POLLIN;
    const int r = ::poll(&pfd, 1, timeout_ms);
    if (r > 0) consume_wake(im);
}

bool open_file_impl(WireLogImpl* im) noexcept {
    if (!im->path[0]) return false;
    const int fd = ::open(im->path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    struct stat st {};
    if (::fstat(fd, &st) == 0 && st.st_size > 0) {
        im->file_bytes = static_cast<uint64_t>(st.st_size);
    } else {
        im->file_bytes = 0;
    }
    im->fd.store(fd, std::memory_order_release);
    return true;
}

void close_file_impl(WireLogImpl* im) noexcept {
    const int fd = im->fd.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) (void)::close(fd);
}

void schedule_retry(WireLogImpl* im, uint64_t now_us) noexcept {
    uint64_t wait = im->backoff_us < 10000 ? 10000 : im->backoff_us;
    if (wait > 1000000) wait = 1000000;
    im->retry_after_us = now_us + wait;
    im->backoff_us = wait * 2 > 1000000 ? 1000000 : wait * 2;
}

void diagnostic_fail(WireLogImpl* im, const char* what, int err, uint64_t now_us) noexcept {
    if (now_us - im->last_diag_us < 1000000 && im->last_diag_us != 0) return;
    im->last_diag_us = now_us ? now_us : 1;
    char line[320];
    const int n = std::snprintf(line, sizeof line, "[wirelog] %s mod=%s pid=%u errno=%d\n", what,
                                im->module[0] ? im->module : "log", im->pid, err);
    if (n > 0) {
        std::size_t wn = static_cast<std::size_t>(n);
        if (wn >= sizeof line) wn = sizeof line - 1;
        bool ignored = false;
        write_all_fd(2, line, wn, ignored);
    }
}

void rotate_file(WireLogImpl* im) noexcept {
    if (im->fd.load(std::memory_order_acquire) < 0 || !im->path[0]) return;
    close_file_impl(im);
    if (im->rotate_keep > 0) {
        char src[600], dst[600];
        for (int i = im->rotate_keep - 1; i >= 1; --i) {
            std::snprintf(src, sizeof src, "%s.%d", im->path, i);
            std::snprintf(dst, sizeof dst, "%s.%d", im->path, i + 1);
            (void)::rename(src, dst);
        }
        std::snprintf(dst, sizeof dst, "%s.1", im->path);
        (void)::rename(im->path, dst);
    } else {
        (void)::unlink(im->path);
    }
    im->file_bytes = 0;
    if (!open_file_impl(im)) schedule_retry(im, now_us_fast());
    im->rotations.fetch_add(1, std::memory_order_relaxed);
}

bool write_batch(WireLogImpl* im, const char* data, std::size_t n) noexcept {
    if (!data || n == 0) return true;
    if (!im->path[0]) {
        if (im->mirror_stderr) {
            bool ignored = false;
            write_all_fd(2, data, n, ignored);
        }
        return true;
    }
    const uint64_t now_us = now_us_fast();
    if (now_us < im->retry_after_us) return false;
    int fd = im->fd.load(std::memory_order_acquire);
    if (fd < 0) {
        if (!open_file_impl(im)) {
            im->write_errors.fetch_add(1, std::memory_order_relaxed);
            schedule_retry(im, now_us);
            diagnostic_fail(im, "open failed", errno, now_us);
            if (im->mirror_stderr) {
                bool ignored = false;
                write_all_fd(2, data, n, ignored);
            }
            return false;
        }
        im->reopens.fetch_add(1, std::memory_order_relaxed);
        fd = im->fd.load(std::memory_order_acquire);
    }
    std::size_t off = 0;
    int err = 0;
    while (off < n) {
        const ssize_t w = ::write(fd, data + off, n - off);
        if (w > 0) {
            off += static_cast<std::size_t>(w);
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        err = errno;
        break;
    }
    if (off > 0) {
        im->bytes_written.fetch_add(off, std::memory_order_relaxed);
        im->file_bytes += off;
    }
    if (off < n) {
        im->write_errors.fetch_add(1, std::memory_order_relaxed);
        if (err != ENOSPC && err != EDQUOT) {
            // A bad/removed descriptor is reopened; ENOSPC keeps the descriptor
            // and retries in the background without blocking producers.
            close_file_impl(im);
        }
        schedule_retry(im, now_us);
        diagnostic_fail(im, "write failed", err, now_us);
        if (im->mirror_stderr) {
            bool ignored = false;
            write_all_fd(2, data, n, ignored);
        }
        return false;
    }
    im->retry_after_us = 0;
    im->backoff_us = 10000;
    if (im->fsync_enabled && fd >= 0) {
        (void)::fdatasync(fd);
        im->fsyncs.fetch_add(1, std::memory_order_relaxed);
    }
    if (im->mirror_stderr) {
        bool ignored = false;
        write_all_fd(2, data, n, ignored);
    }
    if (im->fd.load(std::memory_order_acquire) >= 0 && im->max_bytes > 0 && im->file_bytes >= im->max_bytes) {
        rotate_file(im);
    }
    return true;
}

void emit_stats_line(WireLogImpl* im, bool final) noexcept {
    char line[1024];
    LineOut o{line, line + sizeof line - 1};
    FormatCtx fc{};
    fc.modpid = im->modpid;
    fc.modpid_len = im->modpid_len;
    fc.time = im->fmt.time;
    append_ts(o, wire_realtime_ns(), fc.time);
    o.ch(' ');
    o.ch(final ? 'I' : 'W');
    o.bytes(fc.modpid, fc.modpid_len);
    o.str(" tid=0 seq=0 | event=log_stats final=");
    put_u64(o, final ? 1u : 0u);
    o.str(" published=");
    put_u64(o, sum_published(im));
    o.str(" drained=");
    put_u64(o, im->drained.load(std::memory_order_relaxed));
    const uint64_t drp = total_dropped(im);
    const uint64_t hdrp = im->high_dropped_stat.load(std::memory_order_relaxed);
    const uint64_t flt = total_filtered(im);
    const uint64_t wer = im->write_errors.load(std::memory_order_relaxed);
    o.str(" dropped=");
    put_u64(o, drp);
    o.str(" high_dropped=");
    put_u64(o, hdrp);
    o.str(" filtered=");
    put_u64(o, flt);
    o.str(" write_errors=");
    put_u64(o, wer);
    o.str(" bytes=");
    put_u64(o, im->bytes_written.load(std::memory_order_relaxed));
    o.str(" high_water=");
    put_u64(o, im->high_water.load(std::memory_order_relaxed));
    o.str(" rotations=");
    put_u64(o, im->rotations.load(std::memory_order_relaxed));
    o.str(" recovered=");
    put_u64(o, im->recovered.load(std::memory_order_relaxed));
    o.str(" recovery_skipped=");
    put_u64(o, im->recovery_skipped.load(std::memory_order_relaxed));
    o.str(" reopens=");
    put_u64(o, im->reopens.load(std::memory_order_relaxed));
    o.str(" fsyncs=");
    put_u64(o, im->fsyncs.load(std::memory_order_relaxed));
    *o.p++ = '\n';
    if (o.p > line) (void)write_batch(im, line, static_cast<std::size_t>(o.p - line));
    im->last_stats_us = now_us_fast();
    im->last_stats_dropped = drp + hdrp;
    im->last_stats_errors = wer;
}

void prefault_ahead(WireLogImpl* im, uint32_t idx, uint64_t tail) noexcept {
    const uint32_t shard_bytes = im->shard_bytes;
    const uint32_t done = im->pf_done[idx].load(std::memory_order_relaxed);
    if (done >= shard_bytes) return;
    const uint32_t off = static_cast<uint32_t>(tail % shard_bytes);
    uint64_t want = static_cast<uint64_t>(off) + 4ull * 1024ull * 1024ull;
    if (want > shard_bytes) want = shard_bytes;
    if (want <= done) return;
    if (done != 0 && want < static_cast<uint64_t>(done) + (1024ull * 1024ull)) return;
    prefault_range(shard_data(im, idx) + done, static_cast<std::size_t>(want - done));
    im->pf_done[idx].store(static_cast<uint32_t>(want), std::memory_order_relaxed);
}

bool drain_shard(WireLogImpl* im, uint32_t idx, bool& failed) noexcept {
    WireLogShardMeta* meta = &im->hot.shards[idx];
    const uint8_t* data = shard_data(im, idx);
    const uint32_t shard_bytes = im->shard_bytes;
    uint64_t pos = wire_load_rlx(&meta->head);
    const uint64_t tail = wire_load_acq(&meta->tail);
    if (pos >= tail) return false;
    uint32_t off = static_cast<uint32_t>(pos % shard_bytes);
    char* buf = im->outbuf;
    const std::size_t cap = sizeof im->outbuf;
    std::size_t n = 0;
    uint32_t cnt = 0;
    const bool compact = idx < kWireNormalShards;
    while (pos < tail && n + 4096 <= cap) {
        if (off + kWireMaxRecord > shard_bytes) {
            const uint64_t nextb = pos + (shard_bytes - off);
            if (nextb > tail) break;
            pos = nextb;
            off = 0;
            continue;
        }
        const uint8_t* entry = data + off;
        if (compact) {
            const CompactLine* rec = reinterpret_cast<const CompactLine*>(entry);
            if (unlikely(rec->used > kWireCompactCap || !rec->is_ok())) break;
            std::size_t len = 0;
            if (rec->legacy_payload()) {
                PackedLine tmp;
                compact_to_packed(*rec, meta->tid, tmp);
                len = format_line(tmp, buf + n, cap - n, im->fmt, false);
            } else {
                if (unlikely(rec->desc >= kWireDescSlots || !im->desc_entries)) break;
                const WireDescEntry& de = im->desc_entries[rec->desc];
                if (unlikely(de.hash == 0)) break;
                len = format_line_compact(*rec, meta->tid, de, buf + n, cap - n, im->fmt, false);
            }
            n += len;
            ++cnt;
            const uint32_t esz = wire_compact_entry_size(rec->used);
            pos += esz;
            off += esz;
            if (off >= shard_bytes) off = 0;
        } else {
            const uint64_t stamp = __atomic_load_n(reinterpret_cast<const uint64_t*>(entry), __ATOMIC_ACQUIRE);
            if (stamp != pos + 1) break;
            const PackedLine* rec = reinterpret_cast<const PackedLine*>(entry + 8);
            if (unlikely(rec->used > PackedLine::Cap)) break;
            if (rec->checksum == 0) {
                PackedLine* mut = const_cast<PackedLine*>(rec);
                mut->checksum = wire_record_crc(mut);
            }
            const std::size_t len = format_line(*rec, buf + n, cap - n, im->fmt, false);
            n += len;
            ++cnt;
            const uint32_t esz = wire_entry_size(rec->used);
            pos += esz;
            off += esz;
            if (off >= shard_bytes) off = 0;
        }
    }
    if (cnt == 0) return false;
    if (!write_batch(im, buf, n)) {
        failed = true;
        return false;
    }
    wire_store_rel(&meta->head, pos);
    im->drained.fetch_add(cnt, std::memory_order_relaxed);
    im->batches.fetch_add(1, std::memory_order_relaxed);
    if (compact && cnt <= 64u) prefault_ahead(im, idx, tail);
    return true;
}

void drain_all(WireLogImpl* im, bool force_all) noexcept {
    if (!im || !im->hot.shards) return;
    {
        const uint32_t am = im->hot.active_mask.load(std::memory_order_acquire);
        if (am && (am & (am - 1u)) == 0) {
            const uint32_t idx = static_cast<uint32_t>(__builtin_ctz(am));
            if (idx < kWireNormalShards && im->pf_done[idx].load(std::memory_order_relaxed) == 0) {
                prefault_range(shard_data(im, idx), im->shard_bytes);
                im->pf_done[idx].store(im->shard_bytes, std::memory_order_relaxed);
            }
        }
    }
    int rounds = 0;
    bool any_progress = false;
    for (;;) {
        const uint64_t now_us = now_us_fast();
        if (now_us < im->retry_after_us) break;
        bool progress = false;
        bool failed = false;
        if (drain_shard(im, kWireHighShard, failed)) progress = true;
        uint32_t mask = im->hot.active_mask.load(std::memory_order_acquire) & ~(1u << kWireHighShard);
        while (mask && !failed) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(mask));
            mask &= mask - 1u;
            if (!force_all) {
                const WireLogShardMeta* sm = &im->hot.shards[i];
                if (wire_load_rlx(&sm->notify) <= wire_load_rlx(&sm->head)) continue;
            }
            if (drain_shard(im, i, failed)) progress = true;
        }
        if (failed) break;
        if (!progress) break;
        any_progress = true;
        ++rounds;
        if (!force_all && rounds >= 64) break;
    }
    if (any_progress) {
        const uint64_t now_us = now_us_fast();
        if (now_us >= im->last_stats_us + 1000000ull) {
            const uint64_t drop_sum = total_dropped(im) + im->high_dropped_stat.load(std::memory_order_relaxed);
            const uint64_t err_sum = im->write_errors.load(std::memory_order_relaxed);
            if (drop_sum != im->last_stats_dropped || err_sum != im->last_stats_errors) {
                emit_stats_line(im, false);
            }
        }
    }
}

bool shards_have_data(const WireLogImpl* im) noexcept {
    if (!im->hot.shards) return false;
    uint32_t mask = im->hot.active_mask.load(std::memory_order_relaxed) | (1u << kWireHighShard);
    while (mask) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctz(mask));
        mask &= mask - 1u;
        const WireLogShardMeta* m = &im->hot.shards[i];
        if (wire_load_acq(&m->tail) > wire_load_rlx(&m->head)) return true;
    }
    return false;
}

bool has_pending(const WireLogImpl* im) noexcept {
    if (!im->hot.shards) return false;
    uint32_t mask = im->hot.active_mask.load(std::memory_order_relaxed) | (1u << kWireHighShard);
    while (mask) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctz(mask));
        mask &= mask - 1u;
        const WireLogShardMeta* m = &im->hot.shards[i];
        if (wire_load_rlx(&m->notify) > wire_load_rlx(&m->head)) return true;
    }
    return false;
}

bool queues_empty(const WireLogImpl* im) noexcept { return !shards_have_data(im); }

void* thread_entry(void* arg) {
    auto* im = static_cast<WireLogImpl*>(arg);
#if defined(__linux__)
    (void)::pthread_setname_np(::pthread_self(), "wirelog");
#endif
    int64_t last_sync_ns = wire_realtime_ns();
    for (;;) {
        drain_all(im, false);
        if (im->running.load(std::memory_order_acquire) == 0) {
            drain_all(im, true);
            break;
        }
        const uint64_t now_us = now_us_fast();
        const bool pending = has_pending(im);
        if (pending && now_us < im->retry_after_us) {
            const uint64_t wait_us = im->retry_after_us - now_us;
            int ms = wait_us > 100000 ? 100 : static_cast<int>((wait_us + 999) / 1000);
            if (ms < 1) ms = 1;
            poll_wake(im, ms);
            continue;
        }
        if (pending) {
            // A reserved slot is not stamped yet; yield briefly and retry.
            for (int i = 0; i < 32; ++i) cpu_relax();
            continue;
        }
        const uint64_t spin_deadline = now_us + im->spin_us;
        const uint64_t busy_deadline = now_us + (im->spin_us < 10 ? im->spin_us : 10);
        bool sleep_now = false;
        for (;;) {
            if (im->running.load(std::memory_order_acquire) == 0) break;
            bool ready = has_pending(im);
            const uint64_t loop_us = now_us_fast();
            if (ready) break;
            if (loop_us >= spin_deadline) {
                sleep_now = true;
                break;
            }
            if (loop_us < busy_deadline || im->spin_wait != 0) {
                for (uint32_t i = 0; i < im->poll_pauses; ++i) cpu_relax();
            } else {
                // On small hosts poll in short sleeps instead of burning a core:
                // sleeping stays 0 so producers keep the syscall-free fast path,
                // while constrained hosts keep CPU for the trading roles instead
                // of one spinning thread per logger.
                struct timespec ts {};
                ts.tv_nsec = 50000;
                (void)::nanosleep(&ts, nullptr);
            }
        }
        if (im->running.load(std::memory_order_acquire) == 0) {
            drain_all(im, true);
            break;
        }
        if (has_pending(im) || shards_have_data(im)) continue;
        if (sleep_now) {
            set_sleep_flags(im, 1, std::memory_order_seq_cst);
            bool woke = false;
            for (int i = 0; i < 128; ++i) {
                if (shards_have_data(im) || im->running.load(std::memory_order_acquire) == 0) {
                    woke = true;
                    break;
                }
                cpu_relax();
            }
            if (!woke) {
                int timeout_ms = 1000;
                const uint64_t retry = im->retry_after_us;
                if (retry > now_us_fast()) {
                    const uint64_t wait_us = retry - now_us_fast();
                    const int ms = wait_us > 100000 ? 100 : static_cast<int>((wait_us + 999) / 1000);
                    timeout_ms = ms > 0 ? ms : 1;
                }
                poll_wake(im, timeout_ms);
            }
            set_sleep_flags(im, 0, std::memory_order_release);
        }
        const int64_t now = wire_realtime_ns();
        if (now - last_sync_ns >= 1000000000ll) {
            sync_wire_clock();
            last_sync_ns = now;
        }
    }
    drain_all(im, true);
    return nullptr;
}

void register_logger(WireLogImpl* im) noexcept {
    for (int i = 0; i < kMaxLoggers; ++i) {
        WireLogImpl* expected = nullptr;
        if (g_loggers[i].compare_exchange_strong(expected, im, std::memory_order_acq_rel)) return;
    }
}

void unregister_logger(WireLogImpl* im) noexcept {
    for (int i = 0; i < kMaxLoggers; ++i) {
        WireLogImpl* expected = im;
        if (g_loggers[i].compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) return;
    }
}

void crash_scan_shard(WireLogImpl* im, uint32_t idx, int fd, FormatCtx& fc) noexcept {
    WireLogShardMeta* meta = &im->hot.shards[idx];
    const uint8_t* data = shard_data(im, idx);
    const uint32_t shard_bytes = im->shard_bytes;
    const uint64_t tail = meta->tail;
    uint64_t pos = meta->head;
    uint32_t off = static_cast<uint32_t>(pos % shard_bytes);
    const bool compact = idx < kWireNormalShards;
    while (pos < tail) {
        if (off + kWireMaxRecord > shard_bytes) {
            pos += shard_bytes - off;
            off = 0;
            continue;
        }
        if (compact) {
            if (pos + kWireCompactHeader > tail) break;
            CompactLine rec;
            std::memcpy(static_cast<void*>(&rec), data + off, kWireCompactHeader);
            if (rec.used > kWireCompactCap) break;
            std::memcpy(rec.b, data + off + kWireCompactHeader, rec.used);
            const WireDescEntry* de =
                (rec.desc < kWireDescSlots && im->desc_entries) ? &im->desc_entries[rec.desc] : nullptr;
            if (!validate_compact(rec, meta->tid, de, &fc)) break;
            char line[2048];
            std::size_t n = 0;
            if (rec.legacy_payload()) {
                PackedLine tmp;
                compact_to_packed(rec, meta->tid, tmp);
                n = format_line(tmp, line, sizeof line, fc, true);
            } else if (de) {
                n = format_line_compact(rec, meta->tid, *de, line, sizeof line, fc, true);
            }
            if (n > 0) {
                std::size_t woff = 0;
                while (woff < n) {
                    const ssize_t w = ::write(fd, line + woff, n - woff);
                    if (w > 0) {
                        woff += static_cast<std::size_t>(w);
                        continue;
                    }
                    if (w < 0 && errno == EINTR) continue;
                    break;
                }
            }
            const uint32_t esz = wire_compact_entry_size(rec.used);
            pos += esz;
            off += esz;
            if (off >= shard_bytes) off = 0;
            continue;
        }
        if (pos + 8 + PackedLine::kHeader > tail) break;
        const uint64_t stamp = __atomic_load_n(reinterpret_cast<const uint64_t*>(data + off), __ATOMIC_ACQUIRE);
        if (stamp != pos + 1) {
            pos += 8;
            continue;
        }
        PackedLine rec;
        std::memcpy(static_cast<void*>(&rec), data + off + 8, PackedLine::kHeader);
        if (rec.used > PackedLine::Cap) {
            pos += 8;
            continue;
        }
        std::memcpy(rec.b, data + off + 8 + PackedLine::kHeader, rec.used);
        if (!validate_record(rec, &fc)) {
            pos += 8;
            continue;
        }
        char line[2048];
        const std::size_t n = format_line(rec, line, sizeof line, fc, true);
        if (n > 0) {
            std::size_t woff = 0;
            while (woff < n) {
                const ssize_t w = ::write(fd, line + woff, n - woff);
                if (w > 0) {
                    woff += static_cast<std::size_t>(w);
                    continue;
                }
                if (w < 0 && errno == EINTR) continue;
                break;
            }
        }
        const uint32_t esz = wire_entry_size(rec.used);
        pos += esz;
        off += esz;
        if (off >= shard_bytes) off = 0;
    }
}

void crash_flush_impl(WireLogImpl* im) noexcept {
    if (!im || !im->hot.shards) return;
    int fd = im->fd.load(std::memory_order_acquire);
    if (fd < 0) fd = 2;
    FormatCtx fc{};
    fc.modpid = im->modpid;
    fc.modpid_len = im->modpid_len;
    fc.lit_entries = im->lit_entries;
    fc.lit_arena = im->lit_arena;
    fc.desc_entries = im->desc_entries;
    crash_scan_shard(im, kWireHighShard, fd, fc);
    for (uint32_t i = 0; i < kWireNormalShards; ++i) crash_scan_shard(im, i, fd, fc);
    crash_scan_shard(im, kWireOverflowShard, fd, fc);
}

void crash_handler(int sig) noexcept {
    if (g_in_crash) {
        signal(sig, SIG_DFL);
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, sig);
        sigprocmask(SIG_UNBLOCK, &set, nullptr);
        raise(sig);
        _exit(128 + sig);
    }
    g_in_crash = 1;
    for (int i = 0; i < kMaxLoggers; ++i) {
        WireLogImpl* im = g_loggers[i].load(std::memory_order_acquire);
        if (im) crash_flush_impl(im);
    }
    signal(sig, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    raise(sig);
    _exit(128 + sig);
}

void install_crash_handlers() noexcept {
    const char* v = std::getenv("PITLANE_LOG_CRASH_FLUSH");
    int mode = 1;  // auto: install only where the process left SIG_DFL
    if (v && v[0]) {
        if (std::strcmp(v, "0") == 0 || std::strcmp(v, "off") == 0 || std::strcmp(v, "false") == 0 ||
            std::strcmp(v, "no") == 0) {
            return;
        }
        if (std::strcmp(v, "1") == 0 || std::strcmp(v, "force") == 0 || std::strcmp(v, "true") == 0 ||
            std::strcmp(v, "yes") == 0) {
            mode = 2;
        }
    }
    static const int sigs[] = {SIGABRT, SIGSEGV, SIGBUS, SIGFPE, SIGILL};
    for (int sig : sigs) {
        struct sigaction old {};
        if (::sigaction(sig, nullptr, &old) != 0) continue;
        if (old.sa_handler == &crash_handler) continue;
        const bool is_default = old.sa_handler == SIG_DFL;
        if (mode == 1 && !is_default) continue;
        struct sigaction act {};
        act.sa_handler = &crash_handler;
        sigemptyset(&act.sa_mask);
        act.sa_flags = 0;
        (void)::sigaction(sig, &act, nullptr);
    }
}

// ---- recovery mapping ----

struct RecoveryOpen {
    int fd{-1};
    void* map{nullptr};
    RecoveryHeader* hdr{nullptr};
    bool need_scan{false};
    uint32_t prior_pid{0};
};

void close_recovery_map(RecoveryOpen& ro, std::size_t rec_size) noexcept {
    if (ro.map && ro.map != MAP_FAILED) (void)::munmap(ro.map, rec_size);
    if (ro.fd >= 0) (void)::close(ro.fd);
    ro.map = nullptr;
    ro.fd = -1;
    ro.hdr = nullptr;
}

bool reset_recovery_file(int fd, std::size_t rec_size) noexcept {
    if (::ftruncate(fd, 0) != 0) return false;
    // Keep the sidecar sparse: only the pages actually touched by producers
    // and metadata are backed, so a large thread-mode ring costs no disk until
    // it is used.
    if (::ftruncate(fd, static_cast<off_t>(rec_size)) != 0) return false;
    return true;
}

bool map_recovery(WireLogImpl* im, RecoveryOpen& ro) noexcept {
    if (!im->path[0]) return false;
    const int n = std::snprintf(im->rec_path, sizeof im->rec_path, "%s.rec", im->path);
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof im->rec_path) return false;
    const int fd = ::open(im->rec_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        (void)::close(fd);
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        (void)::close(fd);
        return false;
    }
    bool fresh = st.st_size != static_cast<off_t>(im->rec_size);
    if (fresh && !reset_recovery_file(fd, im->rec_size)) {
        (void)::close(fd);
        return false;
    }
    void* raw = ::mmap(nullptr, im->rec_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (raw == MAP_FAILED) {
        (void)::close(fd);
        return false;
    }
    auto* hdr = reinterpret_cast<RecoveryHeader*>(raw);
    if (!fresh && (hdr->magic != kRecMagic || hdr->version != kRecVersion ||
                   hdr->shard_bytes != static_cast<uint64_t>(im->shard_bytes))) {
        (void)::munmap(raw, im->rec_size);
        if (!reset_recovery_file(fd, im->rec_size)) {
            (void)::close(fd);
            return false;
        }
        raw = ::mmap(nullptr, im->rec_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (raw == MAP_FAILED) {
            (void)::close(fd);
            return false;
        }
        hdr = reinterpret_cast<RecoveryHeader*>(raw);
        fresh = true;
    }
    ro.fd = fd;
    ro.map = raw;
    ro.hdr = hdr;
    if (fresh) {
        hdr->magic = kRecMagic;
        hdr->version = kRecVersion;
        hdr->pid = im->pid;
        hdr->clean = 0;
        hdr->created_ns = static_cast<uint64_t>(wire_realtime_ns());
        hdr->shard_bytes = im->shard_bytes;
        ro.need_scan = false;
        ro.prior_pid = 0;
    } else {
        ro.prior_pid = hdr->pid;
        if (hdr->clean == 0) {
            ro.need_scan = true;
        } else {
            ro.need_scan = false;
            hdr->pid = im->pid;
            hdr->clean = 0;
        }
    }
    return true;
}

struct RecoveredRec {
    CompactLine crec;
    PackedLine orec;
    bool compact{false};
    uint32_t tid{0};
    uint64_t stamp{0};
    uint32_t shard{0};
};

void collect_recovered_shard(WireLogImpl* im, uint32_t idx, std::vector<RecoveredRec>& out,
                             uint64_t& skipped) noexcept {
    WireLogShardMeta* meta = &im->hot.shards[idx];
    const uint8_t* data = shard_data(im, idx);
    const uint32_t shard_bytes = im->shard_bytes;
    const uint64_t tail = wire_load_rlx(&meta->tail);
    uint64_t pos = wire_load_rlx(&meta->head);
    uint32_t off = static_cast<uint32_t>(pos % shard_bytes);
    const bool compact = idx < kWireNormalShards;
    while (pos < tail) {
        if (off + kWireMaxRecord > shard_bytes) {
            pos += shard_bytes - off;
            off = 0;
            continue;
        }
        if (compact) {
            if (pos + kWireCompactHeader > tail) {
                ++skipped;
                break;
            }
            RecoveredRec rr;
            std::memcpy(static_cast<void*>(&rr.crec), data + off, kWireCompactHeader);
            if (rr.crec.used > kWireCompactCap) {
                ++skipped;
                break;
            }
            std::memcpy(rr.crec.b, data + off + kWireCompactHeader, rr.crec.used);
            const WireDescEntry* de =
                (rr.crec.desc < kWireDescSlots && im->desc_entries) ? &im->desc_entries[rr.crec.desc] : nullptr;
            if (!validate_compact(rr.crec, meta->tid, de, &im->fmt)) {
                ++skipped;
                break;
            }
            rr.compact = true;
            rr.tid = meta->tid;
            rr.stamp = pos;
            rr.shard = idx;
            out.push_back(rr);
            const uint32_t esz = wire_compact_entry_size(rr.crec.used);
            pos += esz;
            off += esz;
            if (off >= shard_bytes) off = 0;
            continue;
        }
        if (pos + 8 + PackedLine::kHeader > tail) {
            ++skipped;
            break;
        }
        const uint64_t stamp = __atomic_load_n(reinterpret_cast<const uint64_t*>(data + off), __ATOMIC_ACQUIRE);
        if (stamp != pos + 1) {
            ++skipped;
            pos += 8;
            continue;
        }
        RecoveredRec rr;
        std::memcpy(static_cast<void*>(&rr.orec), data + off + 8, PackedLine::kHeader);
        if (rr.orec.used > PackedLine::Cap) {
            ++skipped;
            pos += 8;
            continue;
        }
        std::memcpy(rr.orec.b, data + off + 8 + PackedLine::kHeader, rr.orec.used);
        if (!validate_record(rr.orec, &im->fmt)) {
            ++skipped;
            pos += 8;
            continue;
        }
        rr.compact = false;
        rr.stamp = stamp;
        rr.shard = idx;
        out.push_back(rr);
        const uint32_t esz = wire_entry_size(rr.orec.used);
        pos += esz;
        off += esz;
        if (off >= shard_bytes) off = 0;
    }
}

bool replay_recovery(WireLogImpl* im, RecoveryOpen& ro, uint64_t& skipped, uint32_t& prior_pid) noexcept {
    const uint32_t old_pid = ro.hdr->pid;
    prior_pid = old_pid;
    std::vector<RecoveredRec> recs;
    uint64_t max_seq = 0;
    if (ro.need_scan) {
        for (uint32_t i = 0; i < kWireShards; ++i) collect_recovered_shard(im, i, recs, skipped);
        std::stable_sort(recs.begin(), recs.end(), [](const RecoveredRec& a, const RecoveredRec& b) noexcept {
            const int64_t ta = a.compact ? compact_ts_ns(a.crec) : record_ts_ns(a.orec);
            const int64_t tb = b.compact ? compact_ts_ns(b.crec) : record_ts_ns(b.orec);
            if (ta != tb) return ta < tb;
            const uint64_t sa = a.compact ? a.crec.seq : a.orec.seq;
            const uint64_t sb = b.compact ? b.crec.seq : b.orec.seq;
            if (sa != sb) return sa < sb;
            if (a.shard != b.shard) return a.shard < b.shard;
            return a.stamp < b.stamp;
        });
        char buf[65536];
        std::size_t n = 0;
        uint32_t pending = 0;
        FormatCtx fc{};
        fc.modpid = im->modpid;
        fc.modpid_len = im->modpid_len;
        fc.lit_entries = im->lit_entries;
        fc.lit_arena = im->lit_arena;
        fc.desc_entries = im->desc_entries;
        for (const auto& rr : recs) {
            if (n + 4096 > sizeof buf) {
                if (!write_batch(im, buf, n)) return false;
                im->recovered.fetch_add(pending, std::memory_order_relaxed);
                n = 0;
                pending = 0;
            }
            if (rr.compact) {
                if (rr.crec.legacy_payload()) {
                    PackedLine tmp;
                    compact_to_packed(rr.crec, rr.tid, tmp);
                    n += format_line(tmp, buf + n, sizeof buf - n, fc, false);
                } else if (rr.crec.desc < kWireDescSlots && im->desc_entries) {
                    n += format_line_compact(rr.crec, rr.tid, im->desc_entries[rr.crec.desc], buf + n,
                                             sizeof buf - n, fc, false);
                }
                if (rr.crec.seq > max_seq) max_seq = rr.crec.seq;
            } else {
                n += format_line(rr.orec, buf + n, sizeof buf - n, fc, false);
                if (rr.orec.seq > max_seq) max_seq = rr.orec.seq;
            }
            ++pending;
        }
        if (n > 0) {
            if (!write_batch(im, buf, n)) return false;
            im->recovered.fetch_add(pending, std::memory_order_relaxed);
        }
        if (!recs.empty() || skipped > 0) {
            char line[384];
            LineOut o{line, line + sizeof line - 1};
            append_ts(o, wire_realtime_ns(), fc.time);
            o.ch(' ');
            o.ch(skipped > 0 ? 'W' : 'I');
            o.bytes(fc.modpid, fc.modpid_len);
            o.str(" tid=0 seq=0 | event=log_recovery recovered=");
            put_u64(o, recs.size());
            o.str(" skipped=");
            put_u64(o, skipped);
            o.str(" prior_pid=");
            put_u64(o, old_pid);
            *o.p++ = '\n';
            if (o.p > line && !write_batch(im, line, static_cast<std::size_t>(o.p - line))) return false;
        }
    }
    for (uint32_t i = 0; i < kWireShards; ++i) {
        WireLogShardMeta* meta = &im->hot.shards[i];
        if (ro.need_scan) {
            const uint64_t tail = wire_load_rlx(&meta->tail);
            wire_store_rlx(&meta->head, tail);
        }
        wire_store_rlx(&meta->published, 0);
    }
    ro.hdr->magic = kRecMagic;
    ro.hdr->version = kRecVersion;
    ro.hdr->pid = im->pid;
    ro.hdr->clean = 0;
    if (ro.hdr->created_ns == 0) ro.hdr->created_ns = static_cast<uint64_t>(wire_realtime_ns());
    if (skipped > 0) im->recovery_skipped.fetch_add(skipped, std::memory_order_relaxed);
    if (max_seq > 0) {
        const uint64_t cur = im->next_seq.load(std::memory_order_relaxed);
        if (max_seq > cur) im->next_seq.store(max_seq, std::memory_order_relaxed);
    }
    return true;
}

bool wire_push_mpsc(WireLogShardMeta* meta, uint8_t* data, const PackedLine& rec, uint32_t size,
                    uint32_t shard_bytes, uint64_t& out_tail) noexcept {
    uint64_t t = wire_load_rlx(&meta->tail);
    for (;;) {
        const uint64_t h = wire_load_acq(&meta->head);
        const uint32_t off = static_cast<uint32_t>(t % shard_bytes);
        if (off + kWireMaxRecord > shard_bytes) {
            const uint64_t nextb = t + (shard_bytes - off);
            if (nextb - h + size > shard_bytes) return false;
            uint64_t expected = t;
            if (!__atomic_compare_exchange_n(&meta->tail, &expected, nextb, true, __ATOMIC_ACQ_REL,
                                             __ATOMIC_ACQUIRE)) {
                t = expected;
                continue;
            }
            t = nextb;
            continue;
        }
        if (t - h + size > shard_bytes) return false;
        uint64_t expected = t;
        if (!__atomic_compare_exchange_n(&meta->tail, &expected, t + size, true, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            t = expected;
            continue;
        }
        break;
    }
    const uint32_t off = static_cast<uint32_t>(t % shard_bytes);
    uint8_t* entry = data + off;
    ::new (static_cast<void*>(entry + 8)) PackedLine;
    wire_copy_record(entry + 8, rec, rec.used);
    __atomic_store_n(reinterpret_cast<uint64_t*>(entry), t + 1, __ATOMIC_RELEASE);
    out_tail = t + size;
    return true;
}

}  // namespace

void WireLog::note_drop(WireLogThreadCtx* ctx, bool high) noexcept {
    wire_bump(ctx->dropped, ctx->exclusive);
    if (high && ctx->high_dropped) ctx->high_dropped->fetch_add(1, std::memory_order_relaxed);
}

void WireLog::refill_seq(WireLogThreadCtx* ctx) noexcept {
    const uint64_t base = ctx->next_seq->fetch_add(65536, std::memory_order_relaxed);
    ctx->seq_next = base + 1;
    ctx->seq_end = base + 65536;
    if (g_wire_tls.ctx == ctx) {
        g_wire_tls.seq_next = base + 1;
        g_wire_tls.seq_left = 65535;
    }
}

void wire_sync_tls_to_ctx(WireLogThreadCtx* ctx) noexcept {
    if (!ctx || g_wire_tls.ctx != ctx) return;
    WireLogTls& t = g_wire_tls;
    ctx->meta = t.meta;
    ctx->tail = t.tail;
    ctx->head_cache = t.tail - t.used;
    ctx->seq_next = t.seq_next;
    ctx->seq_end = t.seq_next + t.seq_left;
    ctx->off = t.off;
    ctx->use_tsc = t.use_tsc;
    ctx->shared_shard = t.shared_shard;
}

void wire_sync_ctx_to_tls(WireLogThreadCtx* ctx) noexcept {
    if (!ctx || g_wire_tls.ctx != ctx) return;
    WireLogTls& t = g_wire_tls;
    t.meta = ctx->meta;
    t.data = ctx->data;
    t.tail = ctx->tail;
    t.used = static_cast<uint32_t>(ctx->tail - ctx->head_cache);
    t.seq_next = ctx->seq_next;
    t.seq_left = ctx->seq_end > ctx->seq_next ? static_cast<uint32_t>(ctx->seq_end - ctx->seq_next) : 0u;
    t.off = ctx->off;
    t.use_tsc = ctx->use_tsc;
    t.shared_shard = ctx->shared_shard;
    t.desc_sig = 0;
}

uint16_t WireLog::register_lit_ref(WireLogThreadCtx* ctx, LogLit s) noexcept {
    WireLogImpl* im = (ctx && ctx->owner) ? ctx->owner->impl_ : nullptr;
    uint16_t ref = kWireLitInline;
    const uint32_t slen = (s.p != nullptr) ? static_cast<uint32_t>(std::strlen(s.p)) : 0u;
    if (im && im->lit_entries && im->lit_arena && im->lit_hdr && s.p && s.hash != 0 &&
        slen <= kWireLitMaxLen) {
        while (im->lit_lock.exchange(1, std::memory_order_acquire) != 0) cpu_relax();
        WireLitEntry* entries = im->lit_entries;
        for (uint32_t i = 0; i < kWireLitSlots; ++i) {
            const uint32_t idx = static_cast<uint32_t>(s.hash + i) & (kWireLitSlots - 1u);
            WireLitEntry& e = entries[idx];
            const uint64_t h = __atomic_load_n(&e.hash, __ATOMIC_ACQUIRE);
            if (h == 0) {
                const uint32_t used = im->lit_hdr->arena_used;
                if (used + slen <= kWireLitArenaBytes) {
                    if (slen) std::memcpy(im->lit_arena + used, s.p, slen);
                    e.off = used;
                    e.len = static_cast<uint16_t>(slen);
                    e.flags = 0;
                    im->lit_hdr->arena_used = used + slen;
                    im->lit_hdr->count = im->lit_hdr->count + 1;
                    // Publish the entry only after its arena bytes and header
                    // accounting are in place, so a crash can waste arena space
                    // but can never expose a reference to overwritten text.
                    __atomic_store_n(&e.hash, s.hash, __ATOMIC_RELEASE);
                    ref = static_cast<uint16_t>((0x80u | ((idx >> 8) & 0x03u)) | ((idx & 0xFFu) << 8));
                }
                break;
            }
            if (h == s.hash && e.len == slen && std::memcmp(im->lit_arena + e.off, s.p, slen) == 0) {
                ref = static_cast<uint16_t>((0x80u | ((idx >> 8) & 0x03u)) | ((idx & 0xFFu) << 8));
                break;
            }
        }
        im->lit_lock.store(0, std::memory_order_release);
    }
    return ref;
}

uint16_t WireLog::register_desc_slow(WireLogThreadCtx* ctx, uint64_t sig, uint8_t nargs, const uint8_t* kinds,
                                     const uint16_t* lit_ids) noexcept {
    WireLogImpl* im = (ctx && ctx->owner) ? ctx->owner->impl_ : nullptr;
    if (!im || !im->desc_entries || !im->desc_hdr || sig == 0 || nargs > kWireDescMaxArgs) return 0xFFFFu;
    while (im->lit_lock.exchange(1, std::memory_order_acquire) != 0) cpu_relax();
    WireDescEntry* entries = im->desc_entries;
    uint16_t result = 0xFFFFu;
    for (uint32_t i = 0; i < kWireDescSlots; ++i) {
        const uint32_t idx = (static_cast<uint32_t>(sig) + i) & (kWireDescSlots - 1u);
        WireDescEntry& e = entries[idx];
        const uint64_t h = __atomic_load_n(&e.hash, __ATOMIC_ACQUIRE);
        if (h == 0) {
            e.nargs = nargs;
            std::memcpy(e.kinds, kinds, kWireDescMaxArgs);
            std::memcpy(e.lits, lit_ids, sizeof(uint16_t) * kWireDescMaxLits);
            std::memset(e.pad, 0, sizeof e.pad);
            im->desc_hdr->count = im->desc_hdr->count + 1;
            __atomic_store_n(&e.hash, sig, __ATOMIC_RELEASE);
            result = static_cast<uint16_t>(idx);
            break;
        }
        if (h == sig && e.nargs == nargs && std::memcmp(e.kinds, kinds, kWireDescMaxArgs) == 0 &&
            std::memcmp(e.lits, lit_ids, sizeof(uint16_t) * kWireDescMaxLits) == 0) {
            result = static_cast<uint16_t>(idx);
            break;
        }
    }
    im->lit_lock.store(0, std::memory_order_release);
    return result;
}

uint16_t WireLog::resolve_lit_ref_slow(WireLogThreadCtx* ctx, const char* p, uint32_t len,
                                       uint64_t hash) noexcept {
    (void)len;
    if (hash == 0 || p == nullptr) return kWireLitInline;
    const uint64_t key = wire_lit_key(hash);
    const uint32_t s8 = wire_lit_slot8(hash);
    uint64_t& ce = ctx->lit_primary[s8];
    if ((ce >> 16) == key) return static_cast<uint16_t>(ce);
    uint64_t& ce2 = ctx->lit_secondary[wire_lit_slot16(hash)];
    if ((ce2 >> 16) == key) {
        ce = ce2;
        return static_cast<uint16_t>(ce2);
    }
    const uint16_t ref = register_lit_ref(ctx, LogLit{p, hash});
    // Inline-only literals stay out of the cache so the fast-path hash match
    // alone is a valid reference; they fall through to the slow copy path.
    if (ref != kWireLitInline) {
        const uint64_t w = (key << 16) | ref;
        ce = w;
        ce2 = w;
    }
    return ref;
}

WireLogThreadCtx* wire_attach_ctx(WireLog* log) noexcept {
    WireLogImpl* im = log->impl_;
    if (unlikely(!im || !im->hot.shards)) return nullptr;
    WireLogTls& tls = g_wire_tls;
    if (tls.gen != 0 && tls.ctx != nullptr) wire_sync_tls_to_ctx(tls.ctx);
    WireLogThreadCtx* found = nullptr;
    for (auto& c : tls.slots) {
        if (c.owner == log && c.gen == log->gen_) {
            found = &c;
            break;
        }
    }
    if (!found) {
        for (auto& c : tls.slots) {
            if (c.owner == nullptr || c.owner == log) {
                found = &c;
                break;
            }
        }
        if (!found) found = &tls.slots[tls.cursor++ & 3u];
        WireLogThreadCtx& c = *found;
        c.owner = log;
        c.gen = log->gen_;
        c.tid = wire_thread_tid();
        const uint32_t slot = im->hot.next_slot.fetch_add(1, std::memory_order_relaxed);
        if (slot < kWireSlots) {
            c.exclusive = 1;
            c.filtered = &im->hot.filtered_slots[slot];
            c.dropped = &im->hot.dropped_slots[slot];
        } else {
            c.exclusive = 0;
            c.filtered = &im->filtered_overflow;
            c.dropped = &im->dropped_overflow;
        }
        c.high_dropped = &im->high_dropped_stat;
        c.next_seq = &im->next_seq;
        c.use_tsc = g_wire_clock.ready.load(std::memory_order_acquire) != 0 ? 1 : 0;
        if (slot < kWireNormalShards) {
            c.shard = slot;
            c.shared_shard = 0;
        } else {
            c.shard = kWireOverflowShard;
            c.shared_shard = 1;
        }
        c.meta = &im->hot.shards[c.shard];
        c.data = shard_data(im, c.shard);
        c.shard_bytes = im->shard_bytes;
        c.meta->tid = c.tid;
        c.meta->shard_bytes = im->shard_bytes;
        c.off = static_cast<uint32_t>(wire_load_rlx(&c.meta->tail) % im->shard_bytes);
        im->pf_done[c.shard].store(0u, std::memory_order_relaxed);
        c.tail = wire_load_rlx(&c.meta->tail);
        c.head_cache = wire_load_rlx(&c.meta->head);
        c.seq_next = 0;
        c.seq_end = 0;
        c.notify_count = 0;
        c.notify_pad = 0;
        std::memset(c.lit_primary, 0, sizeof c.lit_primary);
        std::memset(c.lit_secondary, 0, sizeof c.lit_secondary);
        im->hot.active_mask.fetch_or(1u << c.shard, std::memory_order_release);
    }
    tls.gen = log->gen_;
    tls.meta = found->meta;
    tls.data = found->data;
    tls.tail = found->tail;
    tls.used = static_cast<uint32_t>(found->tail - found->head_cache);
    tls.seq_next = found->seq_next;
    tls.seq_left = found->seq_end > found->seq_next
                       ? static_cast<uint32_t>(found->seq_end - found->seq_next)
                       : 0u;
    tls.off = found->off;
    tls.use_tsc = found->use_tsc;
    tls.shared_shard = found->shared_shard;
    tls.ctx = found;
    tls.desc_sig = 0;
    tls.desc_id = 0;
    std::memset(tls.lit_call, 0, sizeof tls.lit_call);
    return found;
}

bool wire_enqueue_slow(WireLog* log, WireLogThreadCtx* ctx, PackedLine& rec, bool high) noexcept {
    WireLogImpl* im = log->impl_;
    if (unlikely(!im || !ctx)) return false;
    const uint32_t used = rec.used;
    const uint32_t size = wire_entry_size(used);
    const uint32_t shard_bytes = im->shard_bytes;
    uint64_t new_tail = 0;
    if (high) {
        WireLogShardMeta* hm = &im->hot.shards[kWireHighShard];
        uint8_t* hd = shard_data(im, kWireHighShard);
        if (wire_push_mpsc(hm, hd, rec, size, shard_bytes, new_tail)) {
            __atomic_fetch_add(&hm->published, 1ull, __ATOMIC_RELAXED);
            wire_store_rel(&hm->notify, new_tail);
            if (__atomic_load_n(&hm->sleeping, __ATOMIC_SEQ_CST) != 0) {
                __atomic_store_n(&hm->sleeping, 0, __ATOMIC_RELAXED);
                wire_notify(log);
            }
            return true;
        }
        if (wire_push_mpsc(ctx->meta, ctx->data, rec, size, shard_bytes, new_tail)) {
            __atomic_fetch_add(&ctx->meta->published, 1ull, __ATOMIC_RELAXED);
            if (ctx->exclusive) ctx->tail = new_tail;
            wire_store_rel(&ctx->meta->notify, new_tail);
            if (__atomic_load_n(&ctx->meta->sleeping, __ATOMIC_SEQ_CST) != 0) {
                __atomic_store_n(&ctx->meta->sleeping, 0, __ATOMIC_RELAXED);
                wire_notify(log);
            }
            return true;
        }
        WireLog::note_drop(ctx, true);
        return false;
    }
    if (wire_push_mpsc(ctx->meta, ctx->data, rec, size, shard_bytes, new_tail)) {
        __atomic_fetch_add(&ctx->meta->published, 1ull, __ATOMIC_RELAXED);
        if (ctx->exclusive) ctx->tail = new_tail;
        ctx->notify_count = 0;
        wire_store_rel(&ctx->meta->notify, new_tail);
        if (__atomic_load_n(&ctx->meta->sleeping, __ATOMIC_SEQ_CST) != 0) {
            __atomic_store_n(&ctx->meta->sleeping, 0, __ATOMIC_RELAXED);
            wire_notify(log);
        }
        return true;
    }
    WireLog::note_drop(ctx, false);
    return false;
}

bool wire_enqueue_compact_slow(WireLog* log, WireLogThreadCtx* ctx, const CompactLine& rec,
                               uint32_t used) noexcept {
    WireLogImpl* im = log->impl_;
    if (unlikely(!im || !ctx)) return false;
    const uint32_t shard_bytes = im->shard_bytes;
    WireLogShardMeta* meta = ctx->meta;
    uint8_t* data = ctx->data;
    uint64_t tail = ctx->tail;
    uint32_t off = ctx->off;
    if (unlikely(off + kWireMaxRecord > shard_bytes)) {
        tail += shard_bytes - off;
        off = 0;
    }
    const uint64_t head = wire_load_acq(&meta->head);
    const uint32_t size = wire_compact_entry_size(used);
    if (unlikely(tail - head + size > shard_bytes)) {
        WireLog::note_drop(ctx, false);
        return false;
    }
    uint8_t* entry = data + off;
    std::memcpy(entry, static_cast<const void*>(&rec), kWireCompactHeader);
    if (used) std::memcpy(entry + kWireCompactHeader, rec.b, used);
    const uint64_t new_tail = tail + size;
    wire_store_rel(&meta->tail, new_tail);
    ctx->tail = new_tail;
    ctx->head_cache = head;
    uint32_t next_off = off + size;
    if (next_off == shard_bytes) next_off = 0;
    ctx->off = next_off;
    wire_store_rlx(&meta->published, wire_load_rlx(&meta->published) + 1);
    wire_store_rel(&meta->notify, new_tail);
    if (__atomic_load_n(&meta->sleeping, __ATOMIC_SEQ_CST) != 0) {
        __atomic_store_n(&meta->sleeping, 0, __ATOMIC_RELAXED);
        wire_notify(log);
    }
    return true;
}

void wire_notify(WireLog* log) noexcept {
    WireLogImpl* im = log->impl_;
    if (!im) return;
    if (im->hot.sleeping.exchange(0, std::memory_order_acq_rel) != 0) {
        for (uint32_t i = 0; i < kWireShards; ++i)
            __atomic_store_n(&im->hot.shards[i].sleeping, 0ull, std::memory_order_relaxed);
        wake_fd_signal(im);
    }
}

WireLog::WireLog(const char* path, int min_level, int mode, const char* module, bool mirror_stderr) {
    init_wire_clock();
    gen_ = g_logger_gen.fetch_add(1, std::memory_order_relaxed) + 1;
    impl_ = new (std::nothrow) WireLogImpl();
    if (!impl_) return;
    hot_ = &impl_->hot;
    WireLogImpl* im = impl_;
    for (uint32_t i = 0; i < kWireShards; ++i) im->pf_done[i].store(0u, std::memory_order_relaxed);
    im->owner = this;
    im->mirror_stderr = mirror_stderr;
    im->pid = static_cast<uint32_t>(::getpid());
    im->hot.gen = gen_;
    im->hot.mode = static_cast<uint8_t>(mode);
    im->hot.next_seq = &im->next_seq;
    im->hot.dropped_overflow = &im->dropped_overflow;
    im->hot.filtered_overflow = &im->filtered_overflow;
    im->hot.high_dropped = &im->high_dropped_stat;

    const int env_level = static_cast<int>(env_u64("PITLANE_LOG_LEVEL", static_cast<uint64_t>(min_level)));
    const int lv = env_level < 0 ? 0 : (env_level > 3 ? 3 : env_level);
    min_.store(lv, std::memory_order_relaxed);
    im->max_bytes = env_u64("PITLANE_LOG_MAX_BYTES", im->max_bytes);
    if (std::getenv("PITLANE_LOG_ROTATE_KEEP")) {
        const uint64_t k = env_u64("PITLANE_LOG_ROTATE_KEEP", static_cast<uint64_t>(im->rotate_keep));
        im->rotate_keep = k > 64u ? 64 : static_cast<int>(k);
    }
    if (const char* st = std::getenv("PITLANE_LOG_STDERR"); st && st[0]) {
        im->mirror_stderr =
            !(st[0] == '0' || st[0] == 'f' || st[0] == 'F' || st[0] == 'n' || st[0] == 'N');
    }
    im->fsync_enabled = env_flag("PITLANE_LOG_FSYNC", false);
    im->recovery_enabled = env_flag("PITLANE_LOG_RECOVERY", true);
    {
        const long ncpu = ::sysconf(_SC_NPROCESSORS_ONLN);
        const uint64_t default_spin = ncpu >= 8 ? 1u : 0u;
        im->spin_wait = static_cast<uint8_t>(env_u64("PITLANE_LOG_SPIN_WAIT", default_spin) != 0);
    }
    if (const char* sp = std::getenv("PITLANE_LOG_SPIN_US"); sp && sp[0]) {
        im->spin_us = env_u64("PITLANE_LOG_SPIN_US", im->spin_us);
        if (im->spin_us > 60000000ull) im->spin_us = 60000000ull;
    }
    if (const char* pp = std::getenv("PITLANE_LOG_POLL_PAUSES"); pp && pp[0]) {
        const uint64_t v = env_u64("PITLANE_LOG_POLL_PAUSES", im->poll_pauses);
        im->poll_pauses = v < 1 ? 1 : (v > 4096 ? 4096 : static_cast<uint32_t>(v));
    }
    if (path && path[0]) copy_bounded(im->path, sizeof im->path, path);
    derive_module(path, im->module, sizeof im->module, module);
    {
        char tmp[120];
        const int n = std::snprintf(tmp, sizeof tmp, " mod=%s pid=%u", im->module[0] ? im->module : "log", im->pid);
        const std::size_t len = n > 0 ? (static_cast<std::size_t>(n) < sizeof tmp ? static_cast<std::size_t>(n)
                                                                                  : sizeof tmp - 1)
                                      : 0;
        std::memcpy(im->modpid, tmp, len);
        im->modpid[len] = 0;
        im->modpid_len = static_cast<uint32_t>(len);
        im->fmt.modpid = im->modpid;
        im->fmt.modpid_len = im->modpid_len;
    }

    if (im->path[0]) (void)open_file_impl(im);

    im->shard_bytes = (mode == kThread) ? kWireShardBytesThread : kWireShardBytesCaller;
    im->shard_mask = im->shard_bytes - 1u;
    im->rec_lit_off = kRecOffData + static_cast<std::size_t>(kWireShards) * im->shard_bytes;
    im->rec_desc_off = im->rec_lit_off + kRecLitBytes;
    im->rec_size = im->rec_desc_off + kRecDescBytes;

    bool mapped_ok = false;
    if (im->recovery_enabled && im->path[0]) {
        RecoveryOpen ro;
        if (map_recovery(im, ro)) {
            uint8_t* base = static_cast<uint8_t*>(ro.map);
            im->hot.shards = reinterpret_cast<WireLogShardMeta*>(base + kRecOffShards);
            im->hot.data = base + kRecOffData;
            im->lit_hdr = reinterpret_cast<WireLitHeader*>(base + im->rec_lit_off);
            im->lit_entries = reinterpret_cast<WireLitEntry*>(base + im->rec_lit_off + sizeof(WireLitHeader));
            im->lit_arena = base + im->rec_lit_off + sizeof(WireLitHeader) +
                            static_cast<std::size_t>(kWireLitSlots) * sizeof(WireLitEntry);
            im->desc_hdr = reinterpret_cast<WireDescHeader*>(base + im->rec_desc_off);
            im->desc_entries = reinterpret_cast<WireDescEntry*>(base + im->rec_desc_off + sizeof(WireDescHeader));
            if (im->lit_hdr->magic != kWireLitMagic) {
                std::memset(im->lit_hdr, 0, kRecLitBytes);
                im->lit_hdr->magic = kWireLitMagic;
            }
            if (im->desc_hdr->magic != kWireDescMagic) {
                std::memset(im->desc_hdr, 0, kRecDescBytes);
                im->desc_hdr->magic = kWireDescMagic;
            }
            im->fmt.lit_entries = im->lit_entries;
            im->fmt.lit_arena = im->lit_arena;
            im->fmt.desc_entries = im->desc_entries;
            uint64_t skipped = 0;
            uint32_t prior_pid = 0;
            if (replay_recovery(im, ro, skipped, prior_pid)) {
                im->rec_fd = ro.fd;
                im->region = ro.map;
                im->rec_hdr = ro.hdr;
                im->is_mapped = true;
                mapped_ok = true;
            } else {
                close_recovery_map(ro, im->rec_size);
            }
        }
    }
    if (!mapped_ok) {
        void* raw = ::mmap(nullptr, im->rec_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw == MAP_FAILED) {
            delete im;
            impl_ = nullptr;
            hot_ = nullptr;
            return;
        }
        im->region = raw;
        im->hot.shards = reinterpret_cast<WireLogShardMeta*>(static_cast<char*>(raw) + kRecOffShards);
        im->hot.data = static_cast<uint8_t*>(raw) + kRecOffData;
    }
    {
        uint8_t* base = static_cast<uint8_t*>(im->region);
        im->lit_hdr = reinterpret_cast<WireLitHeader*>(base + im->rec_lit_off);
        im->lit_entries = reinterpret_cast<WireLitEntry*>(base + im->rec_lit_off + sizeof(WireLitHeader));
        im->lit_arena = base + im->rec_lit_off + sizeof(WireLitHeader) +
                        static_cast<std::size_t>(kWireLitSlots) * sizeof(WireLitEntry);
        im->desc_hdr = reinterpret_cast<WireDescHeader*>(base + im->rec_desc_off);
        im->desc_entries = reinterpret_cast<WireDescEntry*>(base + im->rec_desc_off + sizeof(WireDescHeader));
        if (im->lit_hdr->magic != kWireLitMagic) {
            std::memset(im->lit_hdr, 0, kRecLitBytes);
            im->lit_hdr->magic = kWireLitMagic;
            im->lit_hdr->count = 0;
            im->lit_hdr->arena_used = 0;
        }
        if (im->desc_hdr->magic != kWireDescMagic) {
            std::memset(im->desc_hdr, 0, kRecDescBytes);
            im->desc_hdr->magic = kWireDescMagic;
            im->desc_hdr->count = 0;
        }
        im->fmt.lit_entries = im->lit_entries;
        im->fmt.lit_arena = im->lit_arena;
        im->fmt.desc_entries = im->desc_entries;
        prefault_range(im->lit_hdr, kRecLitBytes);
        prefault_range(im->desc_hdr, kRecDescBytes);
        for (uint32_t i = 0; i < kWireShards; ++i) {
            im->hot.shards[i].notify = im->hot.shards[i].head;
            im->hot.shards[i].sleeping = 0;
            im->hot.shards[i].shard_bytes = im->shard_bytes;
            im->hot.shards[i].data = shard_data(im, i);
        }
        // Populate the first pages of each normal shard before producers attach:
        // the recovery file may live on a block filesystem where the first mmap
        // write fault into a sparse shard can stall for milliseconds. Using
        // pwrite warms the page cache without paying those mmap faults here;
        // four pages cover several hundred records, long enough for the backend
        // to populate the rest of the active window asynchronously.
        if (im->rec_fd >= 0) {
            static constexpr uint8_t kZeroPage[4u * 4096u] = {};
            for (uint32_t i = 0; i < kWireNormalShards; ++i) {
                if (im->hot.shards[i].head == 0 && im->hot.shards[i].tail == 0) {
                    const off_t off = static_cast<off_t>(kRecOffData) +
                                      static_cast<off_t>(i) * static_cast<off_t>(im->shard_bytes);
                    if (::pwrite(im->rec_fd, kZeroPage, sizeof kZeroPage, off) !=
                        static_cast<ssize_t>(sizeof kZeroPage)) {
                    }
                }
            }
        }
    }
    if (create_wake_fd(im) != 0) {
        im->wake_fd = -1;
        im->hot.wake_wr = -1;
    }
    if (mode == kThread && im->hot.shards && im->hot.data) {
        im->running.store(1, std::memory_order_release);
        im->hot.thr_active.store(1, std::memory_order_release);
        if (pthread_create(&im->thr, nullptr, &thread_entry, im) == 0) {
            im->thr_on = true;
        } else {
            im->running.store(0, std::memory_order_release);
            im->hot.thr_active.store(0, std::memory_order_release);
            im->hot.mode = static_cast<uint8_t>(kCaller);
        }
    } else if (mode == kThread) {
        im->hot.mode = static_cast<uint8_t>(kCaller);
    }
    count_filtered_ = (im->hot.mode == kCaller) ? 1u : 0u;
    register_logger(im);
    install_crash_handlers();
}

WireLog::~WireLog() {
    WireLogImpl* im = impl_;
    if (!im) return;
    unregister_logger(im);
    im->running.store(0, std::memory_order_release);
    poke_backend(im);
    if (im->thr_on) {
        pthread_join(im->thr, nullptr);
        im->thr_on = false;
    }
    im->hot.thr_active.store(0, std::memory_order_release);
    drain_all(im, true);
    if (sum_published(im) > 0) emit_stats_line(im, true);
    const bool drained = queues_empty(im);
    close_file_impl(im);
    if (im->wake_fd >= 0) (void)::close(im->wake_fd);
    if (im->hot.wake_wr >= 0 && im->hot.wake_wr != im->wake_fd) (void)::close(im->hot.wake_wr);
    if (im->is_mapped) {
        if (im->rec_hdr) {
            im->rec_hdr->clean = drained ? 1u : 0u;
            im->rec_hdr->pid = im->pid;
        }
        if (im->region) (void)::munmap(im->region, im->rec_size);
        if (im->rec_fd >= 0) (void)::close(im->rec_fd);
        if (drained && im->rec_path[0]) (void)::unlink(im->rec_path);
    } else if (im->region) {
        (void)::munmap(im->region, im->rec_size);
    }
    delete im;
    impl_ = nullptr;
    hot_ = nullptr;
}

void WireLog::pump() noexcept {
    WireLogImpl* im = impl_;
    if (!im) return;
    if (im->hot.mode == kThread && im->thr_on && im->running.load(std::memory_order_acquire) != 0) return;
    drain_all(im, true);
}

void WireLog::flush() noexcept {
    WireLogImpl* im = impl_;
    if (!im) return;
    if (im->hot.mode == kCaller || !im->thr_on) {
        drain_all(im, true);
        return;
    }
    const uint64_t target = sum_published(im);
    poke_backend(im);
    const uint64_t deadline = now_us_fast() + 2000000ull;
    while (im->drained.load(std::memory_order_acquire) < target) {
        if (queues_empty(im)) break;
        if (now_us_fast() >= deadline) break;
        timespec ts{0, 20000};
        nanosleep(&ts, nullptr);
        if (im->hot.sleeping.load(std::memory_order_relaxed) != 0) poke_backend(im);
    }
}

uint64_t WireLog::dropped() const noexcept {
    const WireLogImpl* im = impl_;
    return im ? total_dropped(im) : 0;
}

uint64_t WireLog::high_dropped() const noexcept {
    const WireLogImpl* im = impl_;
    return im ? im->high_dropped_stat.load(std::memory_order_relaxed) : 0;
}

uint64_t WireLog::filtered() const noexcept {
    const WireLogImpl* im = impl_;
    return im ? total_filtered(im) : 0;
}

WireLogStats WireLog::stats() const noexcept {
    WireLogStats s{};
    WireLogImpl* im = impl_;
    if (!im) return s;
    s.published = sum_published(im);
    s.drained = im->drained.load(std::memory_order_relaxed);
    s.dropped = total_dropped(im);
    s.high_dropped = im->high_dropped_stat.load(std::memory_order_relaxed);
    s.filtered = total_filtered(im);
    s.write_errors = im->write_errors.load(std::memory_order_relaxed);
    s.bytes_written = im->bytes_written.load(std::memory_order_relaxed);
    s.batches = im->batches.load(std::memory_order_relaxed);
    s.queued = s.published > s.drained ? s.published - s.drained : 0;
    s.rotations = im->rotations.load(std::memory_order_relaxed);
    s.recovered = im->recovered.load(std::memory_order_relaxed);
    s.recovery_skipped = im->recovery_skipped.load(std::memory_order_relaxed);
    s.reopens = im->reopens.load(std::memory_order_relaxed);
    s.fsyncs = im->fsyncs.load(std::memory_order_relaxed);
    uint64_t old = im->high_water.load(std::memory_order_relaxed);
    while (s.queued > old && !im->high_water.compare_exchange_weak(old, s.queued, std::memory_order_relaxed)) {
    }
    s.high_water = old > s.queued ? old : s.queued;
    return s;
}

}  // namespace pitlane
