// Optional point-in-time reference mask (suspension / limit state / industry /
// size bucket). Read-only cold-path CSV loader and pure lookup used by the
// portfolio backtest and cross-section study.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace trading_study {

enum RefFlags : uint8_t {
    kRefNone = 0,
    kRefSuspended = 1,
    kRefLimitUp = 2,
    kRefLimitDown = 4,
    kRefNoBuy = 8,   // eligibility / margin rule forbids opening buys
    kRefNoSell = 16, // eligibility / hold rule forbids sells
};

struct RefWindow {
    int64_t start_us{0};
    int64_t end_us{0};  // exclusive
    uint32_t name{0};
    uint8_t flags{0};
    int16_t industry{-1};
    int16_t size_bucket{-1};
};

inline bool ref_blocked(const RefWindow* ref, int ref_n, uint32_t name, int64_t ts_us, bool buy) noexcept {
    if (!ref || ref_n <= 0) return false;
    for (int i = 0; i < ref_n; ++i) {
        const RefWindow& r = ref[i];
        if (r.name != 0 && name != 0 && r.name != name) continue;
        if (ts_us < r.start_us || ts_us >= r.end_us) continue;
        if (r.flags & kRefSuspended) return true;
        if (buy && (r.flags & (kRefLimitUp | kRefNoBuy))) return true;
        if (!buy && (r.flags & (kRefLimitDown | kRefNoSell))) return true;
    }
    return false;
}

inline int64_t ref_split_i64(const std::string& s, bool& ok) noexcept {
    ok = false;
    const char* p = s.c_str();
    while (*p == ' ' || *p == '\t') ++p;
    if (!*p) return 0;
    char* end = nullptr;
    const long long v = std::strtoll(p, &end, 10);
    while (end && (*end == ' ' || *end == '\t')) ++end;
    if (!end || *end != 0) return 0;
    ok = true;
    return static_cast<int64_t>(v);
}

// CSV header:
//   start_us,end_us,name,flags[,industry,size_bucket]
// `flags` is a bitmask; a row with name=0 is a wildcard for the symbol. Windows
// are half-open. Lines starting with '#' and blank lines are ignored.
inline bool load_reference_csv(const char* path, std::vector<RefWindow>& out, char* err, int err_cap) noexcept {
    out.clear();
    if (!path || !path[0]) return false;
    std::FILE* f = std::fopen(path, "r");
    if (!f) {
        if (err && err_cap > 0) std::snprintf(err, static_cast<std::size_t>(err_cap), "reference file open failed");
        return false;
    }
    char line[512];
    bool header_seen = false;
    while (std::fgets(line, sizeof line, f)) {
        const char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == 0 || *p == '\n' || *p == '\r' || *p == '#') continue;
        if (!header_seen) {
            header_seen = true;
            if (std::strstr(line, "start_us") != nullptr) continue;
        }
        std::string cols[6];
        int nc = 0;
        const char* s = line;
        while (nc < 6) {
            const char* comma = std::strchr(s, ',');
            const char* e = comma ? comma : s + std::strlen(s);
            while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) --e;
            cols[nc++].assign(s, static_cast<std::size_t>(e > s ? e - s : 0));
            if (!comma) break;
            s = comma + 1;
        }
        if (nc < 4) continue;
        bool ok = false;
        RefWindow r{};
        r.start_us = ref_split_i64(cols[0], ok);
        if (!ok) continue;
        r.end_us = ref_split_i64(cols[1], ok);
        if (!ok) continue;
        r.name = static_cast<uint32_t>(ref_split_i64(cols[2], ok));
        if (!ok) continue;
        r.flags = static_cast<uint8_t>(ref_split_i64(cols[3], ok));
        if (!ok) continue;
        if (nc > 4 && !cols[4].empty()) {
            const int64_t v = ref_split_i64(cols[4], ok);
            if (ok) r.industry = static_cast<int16_t>(v);
        }
        if (nc > 5 && !cols[5].empty()) {
            const int64_t v = ref_split_i64(cols[5], ok);
            if (ok) r.size_bucket = static_cast<int16_t>(v);
        }
        out.push_back(r);
    }
    std::fclose(f);
    return true;
}

}  // namespace trading_study
