#pragma once

// Append-only research release archive. Every applied research product is
// recorded with its validating gate verdict, tape fingerprint, artifact
// fingerprint and the previous row hash, so the file forms a verifiable
// lineage chain. The registry fails closed on tampering, truncation or a
// broken chain and never archives a candidate that did not pass the gate.
// Cold path: single-writer file I/O from the console only.

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace trading_release {

struct ReleaseRow {
    uint64_t id{0};
    uint64_t created_us{0};
    char approver[32]{};
    char tape_path[256]{};
    uint64_t tape_bytes{0};
    uint64_t tape_fnv{0};
    int64_t tape_rows{0};
    uint8_t kind{0};
    uint16_t window{0};
    int32_t horizon{0};
    int8_t sign{1};
    uint8_t gate_pass{0};
    uint8_t pad[2]{};
    uint32_t gate_reasons{0};
    int64_t threshold_ppm{0};
    int64_t oos_n{0};
    int64_t oos_rank_ic_ppm{0};
    int64_t oos_hit_ppm{0};
    int64_t oos_turnover_ppm{0};
    int64_t oos_score_ppm{0};
    int64_t gate_checksum{0};
    char artifact_path[256]{};
    uint64_t artifact_fnv{0};
    uint64_t artifact_bytes{0};
    uint64_t prev_hash{0};
    uint64_t row_hash{0};
};

namespace detail {

inline void set_err(char* err, int cap, const char* msg) noexcept {
    if (err && cap > 0) std::snprintf(err, static_cast<std::size_t>(cap), "%s", msg ? msg : "release error");
}

inline uint64_t fnv64(uint64_t h, const void* p, std::size_t n) noexcept {
    const auto* b = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}

inline uint64_t fnv_str(uint64_t h, const char* s) noexcept { return fnv64(h, s ? s : "", std::strlen(s ? s : "")); }

inline uint64_t fnv_line(const char* p, std::size_t n) noexcept { return fnv64(1469598103934665603ull, p, n); }

inline void clean_field(char* dst, std::size_t cap, const char* src) noexcept {
    if (!dst || cap == 0) return;
    std::size_t i = 0;
    for (const char* p = src ? src : ""; *p && i + 1 < cap; ++p) {
        dst[i++] = (*p == '\t' || *p == '\n' || *p == '\r') ? ' ' : *p;
    }
    dst[i] = 0;
}

inline int64_t now_us() noexcept {
    struct timespec ts {};
    if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000000ll + static_cast<int64_t>(ts.tv_nsec) / 1000;
}

inline bool split_tabs(const std::string& line, std::vector<std::string>& cols) noexcept {
    cols.clear();
    const char* s = line.c_str();
    while (true) {
        const char* tab = std::strchr(s, '\t');
        const char* end = tab ? tab : s + std::strlen(s);
        cols.emplace_back(s, static_cast<std::size_t>(end - s));
        if (!tab) break;
        s = tab + 1;
    }
    return true;
}

inline uint64_t parse_u64(const std::string& s) noexcept {
    return static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, 10));
}

inline int64_t parse_i64(const std::string& s) noexcept {
    return static_cast<int64_t>(std::strtoll(s.c_str(), nullptr, 10));
}

inline bool parse_row(const std::string& line, ReleaseRow& r, bool& has_hash) noexcept {
    std::vector<std::string> cols;
    split_tabs(line, cols);
    has_hash = false;
    if (cols.size() != 26 && cols.size() != 25) return false;
    if (cols[0] != "v1") return false;
    const std::size_t n = cols.size();
    r = ReleaseRow{};
    r.id = parse_u64(cols[1]);
    r.created_us = parse_u64(cols[2]);
    clean_field(r.approver, sizeof r.approver, cols[3].c_str());
    clean_field(r.tape_path, sizeof r.tape_path, cols[4].c_str());
    r.tape_bytes = parse_u64(cols[5]);
    r.tape_fnv = parse_u64(cols[6]);
    r.tape_rows = parse_i64(cols[7]);
    const int64_t k = parse_i64(cols[8]);
    const int64_t w = parse_i64(cols[9]);
    const int64_t h = parse_i64(cols[10]);
    const int64_t sgn = parse_i64(cols[11]);
    const int64_t gp = parse_i64(cols[12]);
    const int64_t gr = parse_i64(cols[13]);
    const bool kind_ok = (k >= 1 && k <= 8) || (k >= 10 && k <= 13);
    if (!kind_ok || w < 1 || w > 256 || h < 1 || h > 1024 || (sgn != 1 && sgn != -1) || gp != 1 || gr != 0) {
        return false;
    }
    r.kind = static_cast<uint8_t>(k);
    r.window = static_cast<uint16_t>(w);
    r.horizon = static_cast<int32_t>(h);
    r.sign = static_cast<int8_t>(sgn);
    r.gate_pass = 1;
    r.gate_reasons = 0;
    r.threshold_ppm = parse_i64(cols[14]);
    r.oos_n = parse_i64(cols[15]);
    r.oos_rank_ic_ppm = parse_i64(cols[16]);
    r.oos_hit_ppm = parse_i64(cols[17]);
    r.oos_turnover_ppm = parse_i64(cols[18]);
    r.oos_score_ppm = parse_i64(cols[19]);
    r.gate_checksum = parse_i64(cols[20]);
    clean_field(r.artifact_path, sizeof r.artifact_path, cols[21].c_str());
    r.artifact_fnv = parse_u64(cols[22]);
    r.artifact_bytes = parse_u64(cols[23]);
    r.prev_hash = parse_u64(cols[24]);
    if (r.threshold_ppm < 1 || !r.approver[0]) return false;
    if (n == 26) {
        r.row_hash = static_cast<uint64_t>(std::strtoull(cols[25].c_str(), nullptr, 16));
        has_hash = true;
    }
    (void)has_hash;
    return true;
}

inline std::string row_body(const ReleaseRow& r) noexcept {
    char buf[2048];
    std::snprintf(buf, sizeof buf,
                  "v1\t%llu\t%llu\t%s\t%s\t%llu\t%llu\t%lld\t%u\t%u\t%d\t%d\t%u\t%u\t%lld\t%lld\t%lld\t%lld\t%lld\t"
                  "%lld\t%lld\t%s\t%llu\t%llu\t%llu",
                  static_cast<unsigned long long>(r.id), static_cast<unsigned long long>(r.created_us),
                  r.approver, r.tape_path, static_cast<unsigned long long>(r.tape_bytes),
                  static_cast<unsigned long long>(r.tape_fnv), static_cast<long long>(r.tape_rows),
                  static_cast<unsigned>(r.kind), static_cast<unsigned>(r.window), r.horizon,
                  static_cast<int>(r.sign), static_cast<unsigned>(r.gate_pass),
                  static_cast<unsigned>(r.gate_reasons), static_cast<long long>(r.threshold_ppm),
                  static_cast<long long>(r.oos_n), static_cast<long long>(r.oos_rank_ic_ppm),
                  static_cast<long long>(r.oos_hit_ppm), static_cast<long long>(r.oos_turnover_ppm),
                  static_cast<long long>(r.oos_score_ppm), static_cast<long long>(r.gate_checksum),
                  r.artifact_path, static_cast<unsigned long long>(r.artifact_fnv),
                  static_cast<unsigned long long>(r.artifact_bytes),
                  static_cast<unsigned long long>(r.prev_hash));
    return std::string(buf);
}

// Verifies every complete line in `path` and reports the tail position. A
// missing file is an empty chain; any malformed, truncated or chain-broken
// line fails closed.
inline bool verify_chain(const char* path, uint64_t& last_id, uint64_t& last_hash, int& count, char* err,
                         int err_cap) noexcept {
    last_id = 0;
    last_hash = 0;
    count = 0;
    if (!path || !path[0]) {
        set_err(err, err_cap, "invalid release ledger path");
        return false;
    }
    std::FILE* f = std::fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) return true;
        set_err(err, err_cap, "cannot open release ledger");
        return false;
    }
    std::string text;
    char buf[4096];
    while (true) {
        const std::size_t got = std::fread(buf, 1, sizeof buf, f);
        text.append(buf, got);
        if (got < sizeof buf) break;
        if (text.size() > 8 * 1024 * 1024) {
            std::fclose(f);
            set_err(err, err_cap, "release ledger too large");
            return false;
        }
    }
    const bool read_err = std::ferror(f) != 0;
    std::fclose(f);
    if (read_err || (!text.empty() && text.back() != '\n')) {
        set_err(err, err_cap, "release ledger truncated");
        return false;
    }
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            set_err(err, err_cap, "release ledger truncated");
            return false;
        }
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        if (line.empty()) continue;
        const std::size_t tab = line.rfind('\t');
        if (tab == std::string::npos) {
            set_err(err, err_cap, "release ledger malformed");
            return false;
        }
        const uint64_t want = fnv_line(line.c_str(), tab);
        ReleaseRow r{};
        bool has_hash = false;
        if (!parse_row(line, r, has_hash) || !has_hash) {
            set_err(err, err_cap, "release ledger invalid row");
            return false;
        }
        if (r.row_hash != want) {
            set_err(err, err_cap, "release ledger checksum mismatch");
            return false;
        }
        if (r.id != last_id + 1 || r.prev_hash != last_hash) {
            set_err(err, err_cap, "release ledger chain broken");
            return false;
        }
        last_id = r.id;
        last_hash = want;
        ++count;
    }
    return true;
}

}  // namespace detail

// Streaming FNV-64 over a file; returns false when the file cannot be read.
inline bool file_fingerprint64(const char* path, uint64_t& bytes, uint64_t& fnv) noexcept {
    bytes = 0;
    fnv = 0;
    if (!path || !path[0]) return false;
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    uint64_t h = 1469598103934665603ull;
    unsigned char buf[65536];
    while (true) {
        const std::size_t n = std::fread(buf, 1, sizeof buf, f);
        h = detail::fnv64(h, buf, n);
        bytes += n;
        if (n < sizeof buf) break;
    }
    const bool ok = std::ferror(f) == 0;
    std::fclose(f);
    fnv = h;
    return ok;
}

// Appends one approved release. `row.created_us` is filled with the wall clock
// when zero. The caller supplies approver, lineage and artifact fingerprints;
// gate_pass must be 1 and gate_reasons must be 0.
inline bool release_append(const char* path, ReleaseRow& row, char* err, int err_cap) noexcept {
    using namespace detail;
    if (!path || !path[0] || row.gate_pass != 1 || row.gate_reasons != 0 || !row.approver[0] ||
        row.threshold_ppm < 1 || (row.sign != 1 && row.sign != -1)) {
        set_err(err, err_cap, "invalid release row");
        return false;
    }
    uint64_t last_id = 0;
    uint64_t last_hash = 0;
    int count = 0;
    if (!verify_chain(path, last_id, last_hash, count, err, err_cap)) return false;
    clean_field(row.approver, sizeof row.approver, row.approver);
    clean_field(row.tape_path, sizeof row.tape_path, row.tape_path);
    clean_field(row.artifact_path, sizeof row.artifact_path, row.artifact_path);
    row.id = last_id + 1;
    row.prev_hash = last_hash;
    if (row.created_us == 0) row.created_us = static_cast<uint64_t>(now_us());
    const std::string body = row_body(row);
    const uint64_t h = fnv_line(body.c_str(), body.size());
    row.row_hash = h;
    char line[2300];
    const int n = std::snprintf(line, sizeof line, "%s\t%016llx\n", body.c_str(),
                                static_cast<unsigned long long>(h));
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof line) {
        set_err(err, err_cap, "release row overflow");
        return false;
    }
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        set_err(err, err_cap, "cannot open release ledger for append");
        return false;
    }
    std::size_t off = 0;
    bool ok = true;
    while (off < static_cast<std::size_t>(n)) {
        const ssize_t w = ::write(fd, line + off, static_cast<std::size_t>(n) - off);
        if (w <= 0) {
            ok = false;
            break;
        }
        off += static_cast<std::size_t>(w);
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok) {
        set_err(err, err_cap, "release ledger write failed");
        return false;
    }
    return true;
}

// Loads the newest `cap` rows after verifying the full chain. `total` receives
// the verified record count. A missing file is an empty archive.
inline bool release_load_recent(const char* path, ReleaseRow* out, int cap, int& total, char* err,
                                int err_cap) noexcept {
    using namespace detail;
    total = 0;
    uint64_t last_id = 0;
    uint64_t last_hash = 0;
    int count = 0;
    if (!verify_chain(path, last_id, last_hash, count, err, err_cap)) return false;
    total = count;
    if (!out || cap <= 0) return true;
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return true;
    std::vector<ReleaseRow> keep;
    keep.reserve(static_cast<std::size_t>(cap));
    char buf[2300];
    while (std::fgets(buf, sizeof buf, f)) {
        std::size_t len = std::strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = 0;
        if (len == 0) continue;
        const std::string line(buf, len);
        ReleaseRow r{};
        bool has_hash = false;
        if (!parse_row(line, r, has_hash) || !has_hash) continue;
        if (static_cast<int>(keep.size()) >= cap) keep.erase(keep.begin());
        keep.push_back(r);
    }
    std::fclose(f);
    const int m = static_cast<int>(keep.size());
    for (int i = 0; i < m; ++i) out[i] = keep[static_cast<std::size_t>(m - 1 - i)];
    return true;
}

}  // namespace trading_release
