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
namespace {

int64_t sys_realtime_ns() noexcept {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

struct FastWallClock {
    TscClock tsc{};
    std::atomic<int64_t> offset_ns{0};
    std::atomic<uint8_t> ready{0};
    std::atomic<uint8_t> started{0};

    void init() noexcept {
        uint8_t expected = 0;
        if (!started.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) return;
        if (!tsc.calibrate(1000)) return;
        sync_offset();
        ready.store(1, std::memory_order_release);
    }

    void sync_offset() noexcept {
        uint64_t mono = 0;
        if (!tsc.now_ns(mono)) return;
        const int64_t real = sys_realtime_ns();
        offset_ns.store(real - static_cast<int64_t>(mono), std::memory_order_relaxed);
    }
};

FastWallClock g_wall;

} // namespace

int64_t wire_realtime_ns() noexcept {
    if (likely(g_wall.ready.load(std::memory_order_acquire) != 0)) {
        uint64_t mono = 0;
        if (likely(g_wall.tsc.now_ns(mono))) {
            return static_cast<int64_t>(mono) + g_wall.offset_ns.load(std::memory_order_relaxed);
        }
    }
    return sys_realtime_ns();
}

namespace {

// ---- formatting helpers (shared by backend and async-signal-safe crash flush) ----

struct LineOut {
    char* p;
    std::size_t cap;
    std::size_t n{0};

    void ch(char c) noexcept {
        if (n + 1 < cap) p[n++] = c;
    }
    void str(const char* s) noexcept {
        if (!s) return;
        while (*s && n + 1 < cap) p[n++] = *s++;
    }
    void bytes(const char* s, std::size_t k) noexcept {
        if (!s || k == 0) return;
        if (n + k >= cap) k = cap > n + 1 ? cap - n - 1 : 0;
        if (k) std::memcpy(p + n, s, k);
        n += k;
    }
    void u64(uint64_t v) noexcept {
        char tmp[24];
        int k = 0;
        do {
            tmp[k++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        } while (v != 0 && k < 23);
        while (k > 0) ch(tmp[--k]);
    }
    void i64(int64_t v) noexcept {
        if (v < 0) {
            ch('-');
            u64(static_cast<uint64_t>(-(v + 1)) + 1u);
        } else {
            u64(static_cast<uint64_t>(v));
        }
    }
    void two(uint32_t v) noexcept {
        ch(static_cast<char>('0' + (v / 10u) % 10u));
        ch(static_cast<char>('0' + v % 10u));
    }
};

struct TimeFmt {
    int64_t sec{-1};
    char text[20]{};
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
    int64_t rem = sec % 86400;
    int y = 1970;
    unsigned m = 1, d = 1;
    civil_from_days(days, y, m, d);
    const unsigned hour = static_cast<unsigned>(rem / 3600);
    rem %= 3600;
    const unsigned min = static_cast<unsigned>(rem / 60);
    const unsigned s = static_cast<unsigned>(rem % 60);
    char* p = tc.text;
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

void append_ts(LineOut& o, int64_t ts_ns, TimeFmt& tc) noexcept {
    int64_t sec = ts_ns / 1000000000ll;
    int64_t ns = ts_ns % 1000000000ll;
    if (ns < 0) {
        ns += 1000000000ll;
        --sec;
    }
    if (sec < 0) {
        sec = 0;
        ns = 0;
    }
    format_date_cached(tc, sec);
    o.bytes(tc.text, 19);
    o.ch('.');
    char frac[9];
    uint32_t f = static_cast<uint32_t>(ns);
    for (int i = 8; i >= 0; --i) {
        frac[i] = static_cast<char>('0' + (f % 10u));
        f /= 10u;
    }
    o.bytes(frac, 9);
    o.ch('Z');
}

// Fixed-point formatter used only by the async-signal-safe crash flush. The
// normal backend keeps snprintf for exact rounding.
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
            o.u64(static_cast<uint64_t>(v + 0.5));
            o.str(".000000");
        } else {
            o.str("large");
        }
        return;
    }
    const uint64_t scaled = static_cast<uint64_t>(v * 1000000.0 + 0.5);
    o.u64(scaled / 1000000ull);
    o.ch('.');
    uint32_t frac = static_cast<uint32_t>(scaled % 1000000ull);
    char digits[6];
    for (int i = 5; i >= 0; --i) {
        digits[i] = static_cast<char>('0' + (frac % 10u));
        frac /= 10u;
    }
    o.bytes(digits, 6);
}

std::size_t format_line(const PackedLine& rec, char* out, std::size_t cap, uint32_t pid, const char* module,
                        TimeFmt& tc, bool signal_safe) noexcept {
    if (!out || cap == 0) return 0;
    LineOut o{out, cap};
    append_ts(o, rec.ts_ns, tc);
    o.ch(' ');
    o.ch(rec.level == 0 ? 'E' : (rec.level == 1 ? 'W' : (rec.level >= 3 ? 'D' : 'I')));
    o.str(" mod=");
    o.str(module && module[0] ? module : "log");
    o.str(" pid=");
    o.u64(pid);
    o.str(" tid=");
    o.u64(rec.tid);
    o.str(" seq=");
    o.u64(rec.seq);
    o.str(" | ");
    const uint8_t* p = rec.b;
    const uint8_t* end = rec.b + (rec.used <= PackedLine::Cap ? rec.used : PackedLine::Cap);
    for (uint8_t i = 0; i < rec.nargs; ++i) {
        if (p >= end) break;
        const uint8_t tag = *p++;
        switch (tag) {
        case 0: {
            if (p + 4 > end) break;
            int32_t v = 0;
            std::memcpy(&v, p, 4);
            p += 4;
            o.i64(v);
            break;
        }
        case 1: {
            if (p + 4 > end) break;
            uint32_t v = 0;
            std::memcpy(&v, p, 4);
            p += 4;
            o.u64(v);
            break;
        }
        case 2: {
            if (p + 8 > end) break;
            int64_t v = 0;
            std::memcpy(&v, p, 8);
            p += 8;
            o.i64(v);
            break;
        }
        case 3: {
            if (p + 8 > end) break;
            uint64_t v = 0;
            std::memcpy(&v, p, 8);
            p += 8;
            o.u64(v);
            break;
        }
        case 4: {
            if (p + 8 > end) break;
            double v = 0;
            std::memcpy(&v, p, 8);
            p += 8;
            if (signal_safe) {
                append_double_safe(o, v);
            } else {
                char num[64];
                const int k = std::snprintf(num, sizeof num, "%.6f", v);
                if (k > 0) o.bytes(num, static_cast<std::size_t>(k));
            }
            break;
        }
        case 5:
        case 6: {
            if (p + 2 > end) break;
            uint16_t l = 0;
            std::memcpy(&l, p, 2);
            p += 2;
            if (p + l > end) break;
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
    if (o.n + 1 < o.cap) out[o.n++] = '\n';
    if (o.n < o.cap) out[o.n] = 0;
    return o.n;
}

uint32_t wire_checksum(const PackedLine& r) noexcept {
    uint32_t h = 2166136261u;
    auto mix = [&h](const void* data, std::size_t n) noexcept {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (std::size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 16777619u;
        }
    };
    mix(&r.used, sizeof r.used);
    mix(&r.nargs, sizeof r.nargs);
    mix(&r.level, sizeof r.level);
    mix(&r.ts_ns, sizeof r.ts_ns);
    mix(&r.seq, sizeof r.seq);
    mix(&r.tid, sizeof r.tid);
    mix(r.b, r.used <= PackedLine::Cap ? r.used : PackedLine::Cap);
    return h;
}

bool validate_record(const PackedLine& rec) noexcept {
    if (!rec.ok || rec.used > PackedLine::Cap) return false;
    if (rec.checksum != wire_checksum(rec)) return false;
    const uint8_t* p = rec.b;
    const uint8_t* end = rec.b + rec.used;
    for (int i = 0; i < rec.nargs; ++i) {
        if (p >= end) return false;
        const uint8_t tag = *p++;
        switch (tag) {
        case 0:
        case 1:
            if (p + 4 > end) return false;
            p += 4;
            break;
        case 2:
        case 3:
        case 4:
            if (p + 8 > end) return false;
            p += 8;
            break;
        case 5:
        case 6: {
            if (p + 2 > end) return false;
            uint16_t l = 0;
            std::memcpy(&l, p, 2);
            p += 2;
            if (p + l > end) return false;
            p += l;
            break;
        }
        default:
            return false;
        }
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

// ---- lock-free ring mirrored in the recovery file ----
//
// A cell is published by store(stamp = pos + 1, release) after its bytes are
// copied. The consumer peeks a whole batch without advancing head and only
// acknowledges the range after write(2) succeeds, so an acknowledged cell is
// durable and a crash between write and ack replay can duplicate a line but
// never drop evidence. Resetting a recovered ring advances head/tail to zero
// after clearing stamps; no 512-byte payload is ever copied wholesale.

template <uint32_t Cap>
struct WireRing {
    static_assert((Cap & (Cap - 1u)) == 0u, "power of two");
    struct alignas(kCacheLine) Cell {
        std::atomic<uint64_t> stamp;
        PackedLine body;
    };
    alignas(kCacheLine) std::atomic<uint64_t> head;
    alignas(kCacheLine) std::atomic<uint64_t> tail;
    Cell cells[Cap];

    bool try_push(const PackedLine& rec, uint32_t bytes) noexcept {
        const uint64_t mask = Cap - 1u;
        uint64_t t = tail.load(std::memory_order_acquire);
        for (;;) {
            const uint64_t h = head.load(std::memory_order_acquire);
            if (t - h >= Cap) return false;
            if (tail.compare_exchange_weak(t, t + 1, std::memory_order_acq_rel, std::memory_order_acquire)) break;
        }
        Cell& c = cells[t & mask];
        std::memcpy(static_cast<void*>(&c.body), &rec, bytes);
        c.stamp.store(t + 1, std::memory_order_release);
        return true;
    }

    uint64_t head_pos() const noexcept { return head.load(std::memory_order_acquire); }

    bool peek_at(uint64_t pos, PackedLine& out) const noexcept {
        const uint64_t t = tail.load(std::memory_order_acquire);
        if (pos >= t) return false;
        const Cell& c = cells[pos & (Cap - 1u)];
        if (c.stamp.load(std::memory_order_acquire) != pos + 1) return false;
        uint16_t used = 0;
        std::memcpy(&used, &c.body, sizeof used);
        if (used > PackedLine::Cap) return false;
        std::memcpy(static_cast<void*>(&out), &c.body, static_cast<std::size_t>(PackedLine::kHeader) + used);
        return true;
    }

    void ack_range(uint64_t first, uint32_t cnt) noexcept {
        for (uint32_t i = 0; i < cnt; ++i) {
            cells[(first + i) & (Cap - 1u)].stamp.store(0, std::memory_order_relaxed);
        }
        head.store(first + cnt, std::memory_order_release);
    }

    bool empty() const noexcept {
        return head.load(std::memory_order_acquire) >= tail.load(std::memory_order_acquire);
    }

    uint64_t depth() const noexcept {
        const uint64_t t = tail.load(std::memory_order_acquire);
        const uint64_t h = head.load(std::memory_order_acquire);
        return t > h ? t - h : 0;
    }

    void clear_for_reset() noexcept {
        for (uint32_t i = 0; i < Cap; ++i) cells[i].stamp.store(0, std::memory_order_relaxed);
        head.store(0, std::memory_order_relaxed);
        tail.store(0, std::memory_order_relaxed);
    }
};

struct alignas(kCacheLine) RecoveryHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t pid;
    uint32_t clean;
    uint64_t created_ns;
    uint64_t reserved[5];
};

constexpr uint32_t kRecMagic = 0x574c5231u; // WLR1
constexpr uint32_t kRecVersion = 2u;
constexpr std::size_t kRecOffRing = sizeof(RecoveryHeader);
constexpr std::size_t kRecOffHigh = kRecOffRing + sizeof(WireRing<WireLog::kRingCap>);
constexpr std::size_t kRecSize = kRecOffHigh + sizeof(WireRing<WireLog::kHighRingCap>);
static_assert(kRecOffHigh % kCacheLine == 0, "recovery layout alignment");
static_assert(kRecSize % kCacheLine == 0, "recovery layout alignment");

struct RecoveredRec {
    PackedLine rec{};
    uint64_t stamp{0};
    uint32_t lane{0};
};

constexpr int kMaxLoggers = 32;
std::atomic<WireLogImpl*> g_loggers[kMaxLoggers];
std::atomic<uint64_t> g_logger_gen{0};

volatile sig_atomic_t g_in_crash = 0;

void wake_fd_signal(WireLogImpl* im) noexcept;
void crash_handler(int sig) noexcept;

} // namespace

struct WireLogImpl {
    WireLog* owner{nullptr};
    std::atomic<uint64_t>* dropped_stat{nullptr};
    std::atomic<uint64_t>* high_dropped_stat{nullptr};
    std::atomic<uint64_t>* filtered_stat{nullptr};
    int mode{WireLog::kThread};
    bool mirror_stderr{true};
    bool thr_on{false};
    bool thr_active{false};
    bool fsync_enabled{false};
    bool recovery_enabled{true};
    char path[512]{};
    char module[40]{};
    char rec_path[600]{};
    uint32_t pid{0};
    uint64_t max_bytes{64ull * 1024ull * 1024ull};
    int rotate_keep{5};
    uint64_t gen{0};

    std::atomic<int> fd{-1};
    uint64_t file_bytes{0};
    uint64_t retry_after_us{0};
    uint64_t backoff_us{10000};
    uint64_t last_diag_us{0};

    WireRing<WireLog::kRingCap>* ring{nullptr};
    WireRing<WireLog::kHighRingCap>* high_ring{nullptr};
    void* heap_ring{nullptr};
    void* heap_high{nullptr};

    bool mapped{false};
    int rec_fd{-1};
    void* rec_map{nullptr};
    RecoveryHeader* rec_hdr{nullptr};

    int wake_fd{-1};
    int wake_wr{-1};
    std::atomic<uint8_t> sleeping{0};

    pthread_t thr{};
    std::atomic<uint8_t> running{0};

    static constexpr int kShards = 16;
    struct alignas(kCacheLine) PubShard {
        std::atomic<uint64_t> n{0};
    };
    PubShard pub[kShards];
    std::atomic<uint64_t> drained{0};
    std::atomic<uint64_t> write_errors{0};
    std::atomic<uint64_t> bytes_written{0};
    std::atomic<uint64_t> batches{0};
    std::atomic<uint64_t> high_water{0};
    std::atomic<uint64_t> rotations{0};
    std::atomic<uint64_t> recovered{0};
    std::atomic<uint64_t> recovery_skipped{0};
    std::atomic<uint64_t> reopens{0};
    std::atomic<uint64_t> fsyncs{0};
    std::atomic<uint64_t> next_seq{0};

    TimeFmt tcache{};
    uint64_t last_stats_us{0};
    uint64_t last_stats_dropped{0};
    uint64_t last_stats_errors{0};
};

namespace {

uint64_t now_us_fast() noexcept { return static_cast<uint64_t>(wire_realtime_ns() / 1000); }

struct SeqCache {
    const WireLogImpl* owner{nullptr};
    uint64_t gen{0};
    uint64_t next{0};
    uint64_t end{0};
};

uint64_t next_seq_for(WireLogImpl* im) noexcept {
    constexpr uint64_t kBlock = 64;
    static thread_local SeqCache cache[4] = {};
    for (auto& c : cache) {
        if (c.owner == im && c.gen == im->gen) {
            if (c.next < c.end) return c.next++;
            const uint64_t base = im->next_seq.fetch_add(kBlock, std::memory_order_relaxed);
            c.next = base + 2;
            c.end = base + kBlock;
            return base + 1;
        }
    }
    SeqCache* slot = &cache[0];
    for (auto& c : cache) {
        if (c.owner == nullptr) {
            slot = &c;
            break;
        }
    }
    const uint64_t base = im->next_seq.fetch_add(kBlock, std::memory_order_relaxed);
    slot->owner = im;
    slot->gen = im->gen;
    slot->next = base + 2;
    slot->end = base + kBlock;
    return base + 1;
}

void note_published(WireLogImpl* im) noexcept {
    im->pub[wire_thread_tid() & (WireLogImpl::kShards - 1)].n.fetch_add(1, std::memory_order_relaxed);
}

uint64_t sum_published(const WireLogImpl* im) noexcept {
    uint64_t total = 0;
    for (int i = 0; i < WireLogImpl::kShards; ++i) total += im->pub[i].n.load(std::memory_order_relaxed);
    return total;
}

int create_wake_fd(WireLogImpl* im) noexcept {
#if defined(__linux__)
    const int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return -1;
    im->wake_fd = fd;
    im->wake_wr = fd;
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
    im->wake_wr = p[1];
    return 0;
#endif
}

void wake_fd_signal(WireLogImpl* im) noexcept {
    if (im->wake_wr < 0) return;
#if defined(__linux__)
    uint64_t one = 1;
    ssize_t ignored = ::write(im->wake_wr, &one, sizeof one);
#else
    char c = 1;
    ssize_t ignored = ::write(im->wake_wr, &c, 1);
#endif
    (void)ignored;
}

void notify_backend(WireLogImpl* im) noexcept {
    if (im->mode != WireLog::kThread || !im->thr_active) return;
    if (im->sleeping.load(std::memory_order_relaxed) == 0) return;
    if (im->sleeping.exchange(0, std::memory_order_acq_rel) != 0) wake_fd_signal(im);
}

void poke_backend(WireLogImpl* im) noexcept {
    if (im->mode != WireLog::kThread || !im->thr_active) return;
    if (im->sleeping.exchange(0, std::memory_order_acq_rel) != 0) wake_fd_signal(im);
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
    if (!open_file_impl(im)) {
        schedule_retry(im, now_us_fast());
    }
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
    char line[768];
    LineOut o{line, sizeof line};
    append_ts(o, wire_realtime_ns(), im->tcache);
    o.ch(' ');
    o.ch(final ? 'I' : 'W');
    o.str(" mod=");
    o.str(im->module[0] ? im->module : "log");
    o.str(" pid=");
    o.u64(im->pid);
    o.str(" tid=0 seq=0 | event=log_stats final=");
    o.u64(final ? 1 : 0);
    o.str(" published=");
    o.u64(sum_published(im));
    o.str(" drained=");
    o.u64(im->drained.load(std::memory_order_relaxed));
    const uint64_t drp = im->owner ? im->dropped_stat->load(std::memory_order_relaxed) : 0;
    const uint64_t hdrp = im->owner ? im->high_dropped_stat->load(std::memory_order_relaxed) : 0;
    const uint64_t flt = im->owner ? im->filtered_stat->load(std::memory_order_relaxed) : 0;
    const uint64_t wer = im->write_errors.load(std::memory_order_relaxed);
    o.str(" dropped=");
    o.u64(drp);
    o.str(" high_dropped=");
    o.u64(hdrp);
    o.str(" filtered=");
    o.u64(flt);
    o.str(" write_errors=");
    o.u64(wer);
    o.str(" bytes=");
    o.u64(im->bytes_written.load(std::memory_order_relaxed));
    o.str(" high_water=");
    o.u64(im->high_water.load(std::memory_order_relaxed));
    o.str(" rotations=");
    o.u64(im->rotations.load(std::memory_order_relaxed));
    o.str(" recovered=");
    o.u64(im->recovered.load(std::memory_order_relaxed));
    o.str(" recovery_skipped=");
    o.u64(im->recovery_skipped.load(std::memory_order_relaxed));
    o.str(" reopens=");
    o.u64(im->reopens.load(std::memory_order_relaxed));
    o.str(" fsyncs=");
    o.u64(im->fsyncs.load(std::memory_order_relaxed));
    o.ch('\n');
    if (o.n > 0) (void)write_batch(im, line, o.n);
    im->last_stats_us = now_us_fast();
    im->last_stats_dropped = drp + hdrp;
    im->last_stats_errors = wer;
}

template <uint32_t Cap>
bool drain_one_ring(WireLogImpl* im, WireRing<Cap>* ring, bool& failed) noexcept {
    if (!ring) return false;
    char buf[65536];
    std::size_t n = 0;
    uint32_t cnt = 0;
    const uint64_t first = ring->head_pos();
    while (cnt < 512) {
        if (n + 4096 > sizeof buf) break;
        PackedLine rec;
        if (!ring->peek_at(first + cnt, rec)) break;
        const std::size_t len =
            format_line(rec, buf + n, sizeof buf - n, im->pid, im->module, im->tcache, false);
        n += len;
        ++cnt;
    }
    if (n == 0 || cnt == 0) return false;
    if (!write_batch(im, buf, n)) {
        failed = true;
        return false;
    }
    ring->ack_range(first, cnt);
    im->drained.fetch_add(cnt, std::memory_order_relaxed);
    im->batches.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void drain_impl(WireLogImpl* im, bool force_all) noexcept {
    if (!im || (!im->ring && !im->high_ring)) return;
    int rounds = 0;
    for (;;) {
        if (!force_all && rounds >= 8) break;
        const uint64_t now_us = now_us_fast();
        if (now_us < im->retry_after_us) break;
        const uint64_t depth = (im->ring ? im->ring->depth() : 0) + (im->high_ring ? im->high_ring->depth() : 0);
        uint64_t old = im->high_water.load(std::memory_order_relaxed);
        while (depth > old && !im->high_water.compare_exchange_weak(old, depth, std::memory_order_relaxed)) {
        }
        bool progress = false;
        bool failed = false;
        if (im->high_ring) {
            if (drain_one_ring(im, im->high_ring, failed)) progress = true;
            if (failed) break;
        }
        if (im->ring && !failed) {
            if (drain_one_ring(im, im->ring, failed)) progress = true;
            if (failed) break;
        }
        if (!progress) break;
        const uint64_t drop_sum = (im->owner ? im->dropped_stat->load(std::memory_order_relaxed) : 0) +
                                  (im->owner ? im->high_dropped_stat->load(std::memory_order_relaxed) : 0);
        const uint64_t err_sum = im->write_errors.load(std::memory_order_relaxed);
        if ((drop_sum != im->last_stats_dropped || err_sum != im->last_stats_errors) &&
            now_us >= im->last_stats_us + 1000000ull) {
            emit_stats_line(im, false);
        }
        ++rounds;
    }
}

bool has_pending(const WireLogImpl* im) noexcept {
    if (im->high_ring && !im->high_ring->empty()) return true;
    if (im->ring && !im->ring->empty()) return true;
    return false;
}

bool queues_empty(const WireLogImpl* im) noexcept {
    if (im->high_ring && !im->high_ring->empty()) return false;
    if (im->ring && !im->ring->empty()) return false;
    return true;
}

void* thread_entry(void* arg) {
    auto* im = static_cast<WireLogImpl*>(arg);
#if defined(__linux__)
    (void)::pthread_setname_np(::pthread_self(), "wirelog");
#endif
    int64_t last_sync_ns = wire_realtime_ns();
    for (;;) {
        drain_impl(im, false);
        if (!im->running.load(std::memory_order_acquire)) {
            drain_impl(im, true);
            break;
        }
        const uint64_t now_us = now_us_fast();
        const bool pending = has_pending(im);
        if (pending && now_us < im->retry_after_us) {
            uint64_t wait_us = im->retry_after_us - now_us;
            int ms = wait_us > 100000 ? 100 : static_cast<int>((wait_us + 999) / 1000);
            if (ms < 1) ms = 1;
            poll_wake(im, ms);
            continue;
        }
        if (pending) {
            // The head slot was claimed but not published yet, or a failed
            // write is being retried. Yield briefly instead of busy-spinning.
            poll_wake(im, 1);
            continue;
        }
        im->sleeping.store(1, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!has_pending(im) && im->running.load(std::memory_order_acquire)) {
            int timeout_ms = 1000;
            if (im->retry_after_us > now_us) {
                const uint64_t wait_us = im->retry_after_us - now_us;
                const int ms = wait_us > 100000 ? 100 : static_cast<int>((wait_us + 999) / 1000);
                timeout_ms = ms > 0 ? ms : 1;
            }
            poll_wake(im, timeout_ms);
        }
        im->sleeping.store(0, std::memory_order_release);
        const int64_t now = wire_realtime_ns();
        if (now - last_sync_ns >= 1000000000ll) {
            g_wall.sync_offset();
            last_sync_ns = now;
        }
    }
    drain_impl(im, true);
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

template <uint32_t Cap>
void crash_scan_ring(WireLogImpl* im, WireRing<Cap>* ring, int fd, TimeFmt& tc) noexcept {
    if (!ring || fd < 0) return;
    for (uint32_t i = 0; i < Cap; ++i) {
        auto& cell = ring->cells[i];
        const uint64_t st = cell.stamp.load(std::memory_order_acquire);
        if (st == 0) continue;
        PackedLine rec;
        std::memcpy(static_cast<void*>(&rec), &cell.body, PackedLine::kHeader);
        if (rec.used > PackedLine::Cap) continue;
        std::memcpy(rec.b, cell.body.b, rec.used);
        if (cell.stamp.load(std::memory_order_acquire) != st) continue;
        if (!validate_record(rec)) continue;
        char line[2048];
        const std::size_t n = format_line(rec, line, sizeof line, im->pid, im->module, tc, true);
        if (n == 0) continue;
        std::size_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(fd, line + off, n - off);
            if (w > 0) {
                off += static_cast<std::size_t>(w);
                continue;
            }
            if (w < 0 && errno == EINTR) continue;
            break;
        }
    }
}

void crash_flush_impl(WireLogImpl* im) noexcept {
    if (!im) return;
    int fd = im->fd.load(std::memory_order_acquire);
    if (fd < 0) fd = 2;
    TimeFmt tc{};
    crash_scan_ring(im, im->high_ring, fd, tc);
    crash_scan_ring(im, im->ring, fd, tc);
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
    int mode = 1; // auto: install only where the process left SIG_DFL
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

void close_recovery_map(RecoveryOpen& ro) noexcept {
    if (ro.map && ro.map != MAP_FAILED) (void)::munmap(ro.map, kRecSize);
    if (ro.fd >= 0) (void)::close(ro.fd);
    ro.map = nullptr;
    ro.fd = -1;
    ro.hdr = nullptr;
}

bool reset_recovery_file(int fd) noexcept {
    if (::ftruncate(fd, 0) != 0) return false;
    const int rc = ::posix_fallocate(fd, 0, static_cast<off_t>(kRecSize));
    if (rc != 0 && rc != EOPNOTSUPP && rc != ENOSYS) return false;
    if (::ftruncate(fd, static_cast<off_t>(kRecSize)) != 0) return false;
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
    bool fresh = st.st_size != static_cast<off_t>(kRecSize);
    if (fresh && !reset_recovery_file(fd)) {
        (void)::close(fd);
        return false;
    }
    void* raw = ::mmap(nullptr, kRecSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (raw == MAP_FAILED) {
        (void)::close(fd);
        return false;
    }
    auto* hdr = reinterpret_cast<RecoveryHeader*>(raw);
    if (!fresh && (hdr->magic != kRecMagic || hdr->version != kRecVersion)) {
        (void)::munmap(raw, kRecSize);
        if (!reset_recovery_file(fd)) {
            (void)::close(fd);
            return false;
        }
        raw = ::mmap(nullptr, kRecSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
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

template <uint32_t Cap>
void collect_recovered(WireRing<Cap>* ring, uint32_t lane, std::vector<RecoveredRec>& out, uint64_t& skipped) noexcept {
    if (!ring) return;
    for (uint32_t i = 0; i < Cap; ++i) {
        auto& cell = ring->cells[i];
        const uint64_t st = cell.stamp.load(std::memory_order_acquire);
        if (st == 0) continue;
        PackedLine rec;
        std::memcpy(static_cast<void*>(&rec), &cell.body, PackedLine::kHeader);
        if (rec.used > PackedLine::Cap) {
            ++skipped;
            continue;
        }
        std::memcpy(rec.b, cell.body.b, rec.used);
        if (!validate_record(rec)) {
            ++skipped;
            continue;
        }
        RecoveredRec rr;
        rr.rec = rec;
        rr.stamp = st;
        rr.lane = lane;
        out.push_back(rr);
    }
}

bool replay_recovery(WireLogImpl* im, RecoveryOpen& ro, uint64_t& skipped, uint32_t& prior_pid) noexcept {
    const uint32_t old_pid = ro.hdr->pid;
    prior_pid = old_pid;
    std::vector<RecoveredRec> recs;
    if (ro.need_scan) {
        auto* ring = reinterpret_cast<WireRing<WireLog::kRingCap>*>(static_cast<char*>(ro.map) + kRecOffRing);
        auto* high = reinterpret_cast<WireRing<WireLog::kHighRingCap>*>(static_cast<char*>(ro.map) + kRecOffHigh);
        collect_recovered(ring, 0, recs, skipped);
        collect_recovered(high, 1, recs, skipped);
        std::stable_sort(recs.begin(), recs.end(), [](const RecoveredRec& a, const RecoveredRec& b) noexcept {
            if (a.rec.ts_ns != b.rec.ts_ns) return a.rec.ts_ns < b.rec.ts_ns;
            if (a.rec.seq != b.rec.seq) return a.rec.seq < b.rec.seq;
            return a.stamp < b.stamp;
        });
    }
    // Replay lines in file order before resetting the recovery rings.
    char buf[65536];
    std::size_t n = 0;
    uint32_t pending = 0;
    uint64_t max_seq = 0;
    TimeFmt tc{};
    for (const auto& rr : recs) {
        if (n + 4096 > sizeof buf) {
            if (!write_batch(im, buf, n)) return false;
            im->recovered.fetch_add(pending, std::memory_order_relaxed);
            n = 0;
            pending = 0;
        }
        const std::size_t len = format_line(rr.rec, buf + n, sizeof buf - n, im->pid, im->module, tc, false);
        n += len;
        ++pending;
        if (rr.rec.seq > max_seq) max_seq = rr.rec.seq;
    }
    if (n > 0) {
        if (!write_batch(im, buf, n)) return false;
        im->recovered.fetch_add(pending, std::memory_order_relaxed);
    }
    if (!recs.empty() || skipped > 0) {
        char line[320];
        LineOut o{line, sizeof line};
        append_ts(o, wire_realtime_ns(), tc);
        o.ch(' ');
        o.ch(skipped > 0 ? 'W' : 'I');
        o.str(" mod=");
        o.str(im->module[0] ? im->module : "log");
        o.str(" pid=");
        o.u64(im->pid);
        o.str(" tid=0 seq=0 | event=log_recovery recovered=");
        o.u64(recs.size());
        o.str(" skipped=");
        o.u64(skipped);
        o.str(" prior_pid=");
        o.u64(old_pid);
        o.ch('\n');
        if (o.n > 0 && !write_batch(im, line, o.n)) return false;
    }
    // Reset both rings after every record is safely in the log file. Fresh
    // files are already zero and clean files only contain cleared stamps, so
    // the O(ring) clear is limited to the dirty crash path.
    auto* ring = reinterpret_cast<WireRing<WireLog::kRingCap>*>(static_cast<char*>(ro.map) + kRecOffRing);
    auto* high = reinterpret_cast<WireRing<WireLog::kHighRingCap>*>(static_cast<char*>(ro.map) + kRecOffHigh);
    if (ro.need_scan) {
        ring->clear_for_reset();
        high->clear_for_reset();
    }
    ro.hdr->magic = kRecMagic;
    ro.hdr->version = kRecVersion;
    ro.hdr->pid = im->pid;
    ro.hdr->clean = 0;
    if (ro.hdr->created_ns == 0) ro.hdr->created_ns = static_cast<uint64_t>(wire_realtime_ns());
    if (skipped > 0) im->recovery_skipped.fetch_add(skipped, std::memory_order_relaxed);
    if (max_seq > 0) {
        uint64_t cur = im->next_seq.load(std::memory_order_relaxed);
        if (max_seq > cur) im->next_seq.store(max_seq, std::memory_order_relaxed);
    }
    return true;
}

void alloc_heap_rings(WireLogImpl* im) noexcept {
    if (!im->ring) {
        im->heap_ring = std::calloc(1, sizeof(WireRing<WireLog::kRingCap>));
        if (im->heap_ring) im->ring = reinterpret_cast<WireRing<WireLog::kRingCap>*>(im->heap_ring);
    }
    if (!im->high_ring) {
        im->heap_high = std::calloc(1, sizeof(WireRing<WireLog::kHighRingCap>));
        if (im->heap_high) im->high_ring = reinterpret_cast<WireRing<WireLog::kHighRingCap>*>(im->heap_high);
    }
}

} // namespace

WireLog::WireLog(const char* path, int min_level, int mode, const char* module, bool mirror_stderr) {
    g_wall.init();
    impl_ = new (std::nothrow) WireLogImpl();
    if (!impl_) return;
    WireLogImpl* im = impl_;
    im->owner = this;
    im->dropped_stat = &dropped_;
    im->high_dropped_stat = &high_dropped_;
    im->filtered_stat = &filtered_;
    im->mode = mode;
    im->mirror_stderr = mirror_stderr;
    im->pid = static_cast<uint32_t>(::getpid());
    im->gen = g_logger_gen.fetch_add(1, std::memory_order_relaxed) + 1;

    const int env_level = static_cast<int>(env_u64("PITLANE_LOG_LEVEL", static_cast<uint64_t>(min_level)));
    const int lv = env_level < 0 ? 0 : (env_level > 3 ? 3 : env_level);
    min_.store(lv, std::memory_order_relaxed);
    im->max_bytes = env_u64("PITLANE_LOG_MAX_BYTES", im->max_bytes);
    if (std::getenv("PITLANE_LOG_ROTATE_KEEP")) {
        const uint64_t k = env_u64("PITLANE_LOG_ROTATE_KEEP", static_cast<uint64_t>(im->rotate_keep));
        im->rotate_keep = k > 64u ? 64 : static_cast<int>(k);
    }
    if (const char* st = std::getenv("PITLANE_LOG_STDERR"); st && st[0]) {
        im->mirror_stderr = !(st[0] == '0' || st[0] == 'f' || st[0] == 'F' || st[0] == 'n' || st[0] == 'N');
    }
    im->fsync_enabled = env_flag("PITLANE_LOG_FSYNC", false);
    im->recovery_enabled = env_flag("PITLANE_LOG_RECOVERY", true);
    if (path && path[0]) copy_bounded(im->path, sizeof im->path, path);
    derive_module(path, im->module, sizeof im->module, module);

    if (im->path[0]) (void)open_file_impl(im);

    bool mapped_ok = false;
    if (im->recovery_enabled && im->path[0]) {
        RecoveryOpen ro;
        if (map_recovery(im, ro)) {
            uint64_t skipped = 0;
            uint32_t prior_pid = 0;
            if (replay_recovery(im, ro, skipped, prior_pid)) {
                im->rec_fd = ro.fd;
                im->rec_map = ro.map;
                im->rec_hdr = ro.hdr;
                im->mapped = true;
                im->ring = reinterpret_cast<WireRing<kRingCap>*>(static_cast<char*>(ro.map) + kRecOffRing);
                im->high_ring =
                    reinterpret_cast<WireRing<kHighRingCap>*>(static_cast<char*>(ro.map) + kRecOffHigh);
                mapped_ok = true;
            } else {
                close_recovery_map(ro);
            }
        }
    }
    if (!mapped_ok) alloc_heap_rings(im);
    if (create_wake_fd(im) != 0) {
        im->wake_fd = -1;
        im->wake_wr = -1;
    }
    if (mode == kThread && im->ring && im->high_ring) {
        im->running.store(1, std::memory_order_release);
        im->thr_active = true;
        if (pthread_create(&im->thr, nullptr, &thread_entry, im) == 0) {
            im->thr_on = true;
        } else {
            im->running.store(0, std::memory_order_release);
            im->thr_active = false;
            im->mode = kCaller;
        }
    } else if (mode == kThread) {
        im->mode = kCaller;
    }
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
    im->thr_active = false;
    drain_impl(im, true);
    if (sum_published(im) > 0) emit_stats_line(im, true);
    const bool drained = queues_empty(im);
    close_file_impl(im);
    if (im->wake_fd >= 0) (void)::close(im->wake_fd);
    if (im->wake_wr >= 0 && im->wake_wr != im->wake_fd) (void)::close(im->wake_wr);
    if (im->mapped) {
        if (im->rec_hdr) {
            im->rec_hdr->clean = drained ? 1u : 0u;
            im->rec_hdr->pid = im->pid;
        }
        if (im->rec_map) (void)::munmap(im->rec_map, kRecSize);
        if (im->rec_fd >= 0) (void)::close(im->rec_fd);
        if (drained && im->rec_path[0]) (void)::unlink(im->rec_path);
        im->rec_map = nullptr;
        im->rec_fd = -1;
        im->mapped = false;
        im->rec_hdr = nullptr;
    }
    if (im->heap_ring) std::free(im->heap_ring);
    if (im->heap_high) std::free(im->heap_high);
    delete im;
    impl_ = nullptr;
}

bool WireLog::enqueue(PackedLine& rec, bool high) noexcept {
    WireLogImpl* im = impl_;
    if (unlikely(!im || (!im->ring && !im->high_ring))) return false;
    rec.seq = next_seq_for(im);
    rec.checksum = wire_checksum(rec);
    const uint32_t bytes = static_cast<uint32_t>(PackedLine::kHeader) + rec.used;
    if (high && im->high_ring && im->high_ring->try_push(rec, bytes)) {
        note_published(im);
        notify_backend(im);
        return true;
    }
    if (im->ring && im->ring->try_push(rec, bytes)) {
        note_published(im);
        notify_backend(im);
        return true;
    }
    return false;
}

void WireLog::pump() noexcept {
    WireLogImpl* im = impl_;
    if (!im) return;
    if (im->mode == kThread && im->thr_on && im->running.load(std::memory_order_acquire)) return;
    drain_impl(im, true);
}

void WireLog::flush() noexcept {
    WireLogImpl* im = impl_;
    if (!im) return;
    if (im->mode == kCaller || !im->thr_on) {
        drain_impl(im, true);
        return;
    }
    const uint64_t target = sum_published(im);
    poke_backend(im);
    const uint64_t deadline = now_us_fast() + 2000000ull;
    while (im->drained.load(std::memory_order_acquire) < target) {
        if (queues_empty(im)) break;
        if (now_us_fast() >= deadline) break;
        timespec ts{0, 100000};
        nanosleep(&ts, nullptr);
        if (im->sleeping.load(std::memory_order_relaxed) != 0) poke_backend(im);
    }
}

WireLogStats WireLog::stats() const noexcept {
    WireLogStats s{};
    const WireLogImpl* im = impl_;
    if (!im) return s;
    s.published = sum_published(im);
    s.drained = im->drained.load(std::memory_order_relaxed);
    s.dropped = dropped_.load(std::memory_order_relaxed);
    s.high_dropped = high_dropped_.load(std::memory_order_relaxed);
    s.filtered = filtered_.load(std::memory_order_relaxed);
    s.write_errors = im->write_errors.load(std::memory_order_relaxed);
    s.bytes_written = im->bytes_written.load(std::memory_order_relaxed);
    s.batches = im->batches.load(std::memory_order_relaxed);
    s.high_water = im->high_water.load(std::memory_order_relaxed);
    s.queued = s.published > s.drained ? s.published - s.drained : 0;
    s.rotations = im->rotations.load(std::memory_order_relaxed);
    s.recovered = im->recovered.load(std::memory_order_relaxed);
    s.recovery_skipped = im->recovery_skipped.load(std::memory_order_relaxed);
    s.reopens = im->reopens.load(std::memory_order_relaxed);
    s.fsyncs = im->fsyncs.load(std::memory_order_relaxed);
    return s;
}

} // namespace pitlane
