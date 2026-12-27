// Per-process resource telemetry for the console process inventory. Cold path:
// reads /proc on the HTTP thread (or a CLI diagnostic), never from trading or
// matching threads.

#pragma once

#include <dirent.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

namespace trading_ops {

struct ProcStats {
    bool ok{false};
    bool rss_known{false};
    bool fds_known{false};
    int64_t rss_kb{0};
    int32_t threads{0};
    int32_t fds{0};
    int64_t cpu_ticks{0};
    char state{'?'};
};

inline void proc_parse_stat(const char* text, int len, ProcStats& out) noexcept {
    if (!text || len <= 0) return;
    int close = -1;
    for (int i = len - 1; i >= 0; --i) {
        if (text[i] == ')') {
            close = i;
            break;
        }
    }
    if (close < 0 || close + 2 >= len) return;
    const char* p = text + close + 1;
    const char* end = text + len;
    char state = '?';
    int idx = 0;
    int64_t utime = 0, stime = 0;
    int threads = 0;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n')) ++p;
        if (p >= end) break;
        const char* tok = p;
        while (p < end && *p != ' ' && *p != '\t' && *p != '\n') ++p;
        if (idx == 0 && p > tok) state = *tok;
        if (idx == 11 || idx == 12 || idx == 17) {
            char buf[24]{};
            const std::size_t n = static_cast<std::size_t>(p - tok);
            if (n < sizeof buf) {
                std::memcpy(buf, tok, n);
                const long long v = std::strtoll(buf, nullptr, 10);
                if (idx == 11) utime = v;
                else if (idx == 12) stime = v;
                else threads = static_cast<int>(v);
            }
        }
        ++idx;
        if (idx > 18) break;
    }
    out.state = state;
    out.cpu_ticks = utime + stime;
    out.threads = threads;
    out.ok = true;
}

inline void proc_parse_statm(const char* text, int len, ProcStats& out) noexcept {
    if (!text || len <= 0) return;
    char buf[128]{};
    const int n = len < static_cast<int>(sizeof buf) - 1 ? len : static_cast<int>(sizeof buf) - 1;
    std::memcpy(buf, text, static_cast<std::size_t>(n));
    long long size = 0, resident = 0;
    if (std::sscanf(buf, "%lld %lld", &size, &resident) != 2) return;
    const long page = ::sysconf(_SC_PAGESIZE);
    if (page <= 0 || resident < 0) return;
    out.rss_kb = static_cast<int64_t>((static_cast<__int128>(resident) * page) / 1024);
    out.rss_known = true;
}

inline int32_t proc_count_fds(const char* pid_dir) noexcept {
    DIR* dp = ::opendir(pid_dir);
    if (!dp) return -1;
    int count = 0;
    while (const struct dirent* de = ::readdir(dp)) {
        if (de->d_name[0] == '.') continue;
        if (++count >= 100000) break;
    }
    ::closedir(dp);
    return count;
}

inline ProcStats read_proc_stats(int64_t pid) noexcept {
    ProcStats out{};
    if (pid <= 0) return out;
    char path[96]{};
    std::snprintf(path, sizeof path, "/proc/%lld/stat", static_cast<long long>(pid));
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return out;
    char buf[1024]{};
    const int n = static_cast<int>(std::fread(buf, 1, sizeof buf - 1, f));
    std::fclose(f);
    proc_parse_stat(buf, n, out);
    std::snprintf(path, sizeof path, "/proc/%lld/statm", static_cast<long long>(pid));
    f = std::fopen(path, "rb");
    if (f) {
        const int m = static_cast<int>(std::fread(buf, 1, sizeof buf - 1, f));
        std::fclose(f);
        proc_parse_statm(buf, m, out);
    }
    std::snprintf(path, sizeof path, "/proc/%lld/fd", static_cast<long long>(pid));
    const int fds = proc_count_fds(path);
    if (fds >= 0) {
        out.fds = fds;
        out.fds_known = true;
    }
    return out;
}

// CPU usage between two samples in ppm of one core (1,000,000 = one core busy).
inline int64_t proc_cpu_ppm(int64_t prev_ticks, int64_t prev_us, int64_t cur_ticks, int64_t cur_us,
                            long hz) noexcept {
    if (hz <= 0 || prev_ticks < 0 || cur_ticks < prev_ticks || prev_us <= 0 || cur_us <= prev_us) return 0;
    const __int128 dticks = static_cast<__int128>(cur_ticks - prev_ticks);
    const __int128 usec = static_cast<__int128>(cur_us - prev_us);
    __int128 v = dticks * 1000000 / hz * 1000000 / usec;
    if (v < 0) v = 0;
    if (v > 1000000000ll) v = 1000000000ll;
    return static_cast<int64_t>(v);
}

}  // namespace trading_ops
