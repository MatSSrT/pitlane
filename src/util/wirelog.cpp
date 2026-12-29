#include "pitlane/util/wirelog.hpp"

#include "pitlane/time/tsc.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <new>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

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
        if (!s) return;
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

void append_ts(LineOut& o, int64_t ts_ns) noexcept {
    int64_t sec = ts_ns / 1000000000ll;
    int64_t ns = ts_ns % 1000000000ll;
    if (ns < 0) {
        ns += 1000000000ll;
        --sec;
    }
    if (sec < 0) sec = 0;
    const time_t t = static_cast<time_t>(sec);
    struct tm tmv {};
    gmtime_r(&t, &tmv);
    o.u64(static_cast<uint64_t>(tmv.tm_year + 1900));
    o.ch('-');
    o.two(static_cast<uint32_t>(tmv.tm_mon + 1));
    o.ch('-');
    o.two(static_cast<uint32_t>(tmv.tm_mday));
    o.ch('T');
    o.two(static_cast<uint32_t>(tmv.tm_hour));
    o.ch(':');
    o.two(static_cast<uint32_t>(tmv.tm_min));
    o.ch(':');
    o.two(static_cast<uint32_t>(tmv.tm_sec));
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

std::size_t format_line(const PackedLine& rec, char* out, std::size_t cap, uint32_t pid, const char* module) noexcept {
    if (!out || cap == 0) return 0;
    LineOut o{out, cap};
    append_ts(o, rec.ts_ns);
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
    const uint8_t* p = rec.b + 1;
    const uint8_t* end = rec.b + rec.used;
    const uint8_t n = rec.b[0];
    for (uint8_t i = 0; i < n; ++i) {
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
            char num[64];
            const int k = std::snprintf(num, sizeof num, "%.6f", v);
            if (k > 0) o.bytes(num, static_cast<std::size_t>(k));
            break;
        }
        case 5: {
            if (p + sizeof(LogLit) > end) break;
            LogLit s{};
            std::memcpy(&s, p, sizeof s);
            p += sizeof s;
            o.str(s.p ? s.p : "");
            break;
        }
        case 6: {
            const char* s = reinterpret_cast<const char*>(p);
            const uint8_t* z = p;
            while (z < end && *z) ++z;
            if (z >= end) break;
            o.bytes(s, static_cast<std::size_t>(z - p));
            p = z + 1;
            break;
        }
        default:
            i = n;
            break;
        }
        o.ch(' ');
    }
    if (o.n + 1 < o.cap) out[o.n++] = '\n';
    if (o.n < o.cap) out[o.n] = 0;
    return o.n;
}

uint64_t env_u64(const char* name, uint64_t def) noexcept {
    const char* v = std::getenv(name);
    if (!v || !v[0]) return def;
    char* end = nullptr;
    const unsigned long long x = std::strtoull(v, &end, 10);
    return end && end != v ? static_cast<uint64_t>(x) : def;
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

} // namespace

WireLog::WireLog(const char* path, int min_level, int mode, const char* module, bool mirror_stderr)
    : mode_(mode), mirror_stderr_(mirror_stderr), ring_(new (std::nothrow) SendJoinRing<PackedLine, kRingCap>()),
      high_ring_(new (std::nothrow) SendJoinRing<PackedLine, kHighRingCap>()) {
    g_wall.init();
    const int env_level = static_cast<int>(env_u64("PITLANE_LOG_LEVEL", static_cast<uint64_t>(min_level)));
    const int lv = env_level < 0 ? 0 : (env_level > 3 ? 3 : env_level);
    min_storage_ = lv;
    min_.store(lv, std::memory_order_relaxed);
    if (std::getenv("PITLANE_LOG_MAX_BYTES")) max_bytes_ = env_u64("PITLANE_LOG_MAX_BYTES", max_bytes_);
    if (std::getenv("PITLANE_LOG_ROTATE_KEEP")) {
        const uint64_t k = env_u64("PITLANE_LOG_ROTATE_KEEP", static_cast<uint64_t>(rotate_keep_));
        rotate_keep_ = k > 64u ? 64 : static_cast<int>(k);
    }
    if (const char* st = std::getenv("PITLANE_LOG_STDERR"); st && st[0]) {
        mirror_stderr_ = !(st[0] == '0' || st[0] == 'f' || st[0] == 'F' || st[0] == 'n' || st[0] == 'N');
    }
    pid_ = static_cast<uint32_t>(::getpid());
    if (path && path[0]) std::snprintf(path_, sizeof path_, "%s", path);
    derive_module(path, module_, sizeof module_, module);
    if (path_[0]) {
        (void)open_file();
    }
    if (mode_ == kThread && ring_) {
        running_.store(1, std::memory_order_release);
        auto* thr = new (std::nothrow) pthread_t;
        if (thr && pthread_create(thr, nullptr, &WireLog::thread_main, this) == 0) {
            thr_ = thr;
            thr_on_ = 1;
        } else {
            running_.store(0, std::memory_order_release);
            delete thr;
            mode_ = kCaller;
        }
    }
}

WireLog::~WireLog() {
    running_.store(0, std::memory_order_release);
    if (thr_on_ && thr_) {
        pthread_join(*static_cast<pthread_t*>(thr_), nullptr);
        thr_on_ = 0;
    }
    delete static_cast<pthread_t*>(thr_);
    thr_ = nullptr;
    drain(true);
    if (published_.load(std::memory_order_relaxed) > 0) emit_stats_line(true);
    close_file();
    delete ring_;
    ring_ = nullptr;
    delete high_ring_;
    high_ring_ = nullptr;
}

bool WireLog::open_file() noexcept {
    if (!path_[0]) return false;
    const int fd = ::open(path_, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    fd_ = fd;
    struct stat st {};
    if (::fstat(fd_, &st) == 0 && st.st_size > 0) file_bytes_ = static_cast<uint64_t>(st.st_size);
    else file_bytes_ = 0;
    return true;
}

void WireLog::close_file() noexcept {
    if (fd_ >= 0) {
        (void)::close(fd_);
        fd_ = -1;
    }
}

void WireLog::rotate() noexcept {
    if (fd_ < 0 || !path_[0]) return;
    close_file();
    if (rotate_keep_ > 0) {
        char src[600], dst[600];
        for (int i = rotate_keep_ - 1; i >= 1; --i) {
            std::snprintf(src, sizeof src, "%s.%d", path_, i);
            std::snprintf(dst, sizeof dst, "%s.%d", path_, i + 1);
            (void)::rename(src, dst);
        }
        std::snprintf(dst, sizeof dst, "%s.1", path_);
        (void)::rename(path_, dst);
    } else {
        (void)::unlink(path_);
    }
    file_bytes_ = 0;
    (void)open_file();
    rotations_.fetch_add(1, std::memory_order_relaxed);
}

void WireLog::write_bytes(const char* data, std::size_t n) noexcept {
    if (!data || n == 0) return;
    bool failed = false;
    if (fd_ >= 0) {
        std::size_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(fd_, data + off, n - off);
            if (w > 0) {
                off += static_cast<std::size_t>(w);
                continue;
            }
            if (w < 0 && errno == EINTR) continue;
            failed = true;
            break;
        }
        if (off > 0) {
            bytes_written_.fetch_add(off, std::memory_order_relaxed);
            file_bytes_ += off;
        }
    } else if (path_[0] && !mirror_stderr_) {
        failed = true;
    }
    if (failed) write_errors_.fetch_add(1, std::memory_order_relaxed);
    if (mirror_stderr_) {
        bool ignored = false;
        write_all_fd(2, data, n, ignored);
    }
    if (fd_ >= 0 && max_bytes_ > 0 && file_bytes_ >= max_bytes_) rotate();
}

void WireLog::emit_stats_line(bool final) noexcept {
    char line[512];
    char ts[48];
    LineOut to{ts, sizeof ts};
    append_ts(to, wire_realtime_ns());
    ts[to.n < sizeof ts ? to.n : sizeof ts - 1] = 0;
    const uint64_t pub = published_.load(std::memory_order_relaxed);
    const uint64_t dr = drained_.load(std::memory_order_relaxed);
    const uint64_t drp = dropped_.load(std::memory_order_relaxed);
    const uint64_t hdr = high_dropped_.load(std::memory_order_relaxed);
    const uint64_t flt = filtered_.load(std::memory_order_relaxed);
    const uint64_t wer = write_errors_.load(std::memory_order_relaxed);
    const uint64_t bw = bytes_written_.load(std::memory_order_relaxed);
    const uint64_t hw = high_water_.load(std::memory_order_relaxed);
    const int n = std::snprintf(line, sizeof line,
                                "%s %c mod=%s pid=%u tid=0 seq=0 | event=log_stats final=%d published=%llu "
                                "drained=%llu dropped=%llu high_dropped=%llu filtered=%llu write_errors=%llu "
                                "bytes=%llu high_water=%llu rotations=%llu\n",
                                ts, final ? 'I' : 'W', module_, pid_, final ? 1 : 0,
                                static_cast<unsigned long long>(pub), static_cast<unsigned long long>(dr),
                                static_cast<unsigned long long>(drp), static_cast<unsigned long long>(hdr),
                                static_cast<unsigned long long>(flt), static_cast<unsigned long long>(wer),
                                static_cast<unsigned long long>(bw), static_cast<unsigned long long>(hw),
                                static_cast<unsigned long long>(rotations_.load(std::memory_order_relaxed)));
    if (n > 0) {
        const std::size_t wn = static_cast<std::size_t>(n) < sizeof line ? static_cast<std::size_t>(n)
                                                                          : sizeof line - 1;
        write_bytes(line, wn);
    }
    last_stats_us_ = static_cast<uint64_t>(wire_realtime_ns() / 1000);
    last_stats_dropped_ = drp + hdr;
    last_stats_errors_ = wer;
}

void WireLog::drain(bool force_all) noexcept {
    if (!ring_ && !high_ring_) return;
    char buf[65536];
    constexpr std::size_t kMaxLine = 4096;
    int rounds = 0;
    for (;;) {
        if (!force_all && rounds >= 8) break;
        const uint64_t pub = published_.load(std::memory_order_acquire);
        const uint64_t dr = drained_.load(std::memory_order_acquire);
        if (pub > dr) {
            const uint64_t q = pub - dr;
            uint64_t old = high_water_.load(std::memory_order_relaxed);
            while (q > old && !high_water_.compare_exchange_weak(old, q, std::memory_order_relaxed)) {
            }
        }
        std::size_t n = 0;
        int cnt = 0;
        for (;;) {
            if (n + kMaxLine > sizeof buf) break;
            PackedLine rec;
            bool got = false;
            if (high_ring_ && high_ring_->try_pop(rec)) {
                got = true;
            } else if (ring_ && ring_->try_pop(rec)) {
                got = true;
            }
            if (!got) break;
            n += format_line(rec, buf + n, sizeof buf - n, pid_, module_);
            drained_.fetch_add(1, std::memory_order_release);
            ++cnt;
            if (cnt >= 512) break;
        }
        if (n == 0) break;
        write_bytes(buf, n);
        batches_.fetch_add(1, std::memory_order_relaxed);
        ++rounds;
        const uint64_t now_us = static_cast<uint64_t>(wire_realtime_ns() / 1000);
        const uint64_t drop_sum = dropped_.load(std::memory_order_relaxed) +
                                  high_dropped_.load(std::memory_order_relaxed);
        const uint64_t err_sum = write_errors_.load(std::memory_order_relaxed);
        if ((drop_sum != last_stats_dropped_ || err_sum != last_stats_errors_) &&
            now_us >= last_stats_us_ + 1000000ull) {
            emit_stats_line(false);
        }
        if (!force_all && cnt < 512) break;
    }
}

void WireLog::pump() noexcept {
    if (mode_ == kThread && thr_on_ && running_.load(std::memory_order_acquire)) return;
    drain(true);
}

void WireLog::flush() noexcept {
    if (mode_ == kCaller || !thr_on_) {
        drain(true);
        return;
    }
    const uint64_t n = published_.load(std::memory_order_acquire);
    for (int i = 0; i < 20000 && drained_.load(std::memory_order_acquire) < n; ++i) {
        timespec ts{0, 100000};
        nanosleep(&ts, nullptr);
    }
}

WireLogStats WireLog::stats() const noexcept {
    WireLogStats s{};
    s.published = published_.load(std::memory_order_relaxed);
    s.drained = drained_.load(std::memory_order_relaxed);
    s.dropped = dropped_.load(std::memory_order_relaxed);
    s.high_dropped = high_dropped_.load(std::memory_order_relaxed);
    s.filtered = filtered_.load(std::memory_order_relaxed);
    s.write_errors = write_errors_.load(std::memory_order_relaxed);
    s.bytes_written = bytes_written_.load(std::memory_order_relaxed);
    s.batches = batches_.load(std::memory_order_relaxed);
    s.high_water = high_water_.load(std::memory_order_relaxed);
    s.queued = s.published > s.drained ? s.published - s.drained : 0;
    s.rotations = rotations_.load(std::memory_order_relaxed);
    return s;
}

void* WireLog::thread_main(void* self) {
    auto* log = static_cast<WireLog*>(self);
    int64_t last_sync_ns = wire_realtime_ns();
    for (;;) {
        const uint64_t before = log->drained_.load(std::memory_order_relaxed);
        log->drain(false);
        const uint64_t after = log->drained_.load(std::memory_order_relaxed);
        if (!log->running_.load(std::memory_order_acquire)) {
            log->drain(true);
            break;
        }
        if (after == before) {
            const int64_t now = wire_realtime_ns();
            if (now - last_sync_ns >= 1000000000ll) {
                g_wall.sync_offset();
                last_sync_ns = now;
            }
            timespec ts{0, 100000};
            nanosleep(&ts, nullptr);
        }
    }
    log->drain(true);
    return nullptr;
}

} // namespace pitlane
