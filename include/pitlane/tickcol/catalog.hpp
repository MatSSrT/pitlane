#pragma once

// Immutable dataset snapshot manifests for tickcol partitions. A manifest pins,
// for every <root>/<market>/<instrument>/<freq>.tkc partition, the committed
// version, committed prefix length, file digest and schema digest. Later
// appends leave the pinned prefix intact, so a saved snapshot remains
// verifiable and readable at its original version; manifest files carry their
// own checksum and fail closed on truncation, tampering or malformed rows.
// Cold path: directory scans and manifest I/O are never used on the trading
// hot path.

#include "pitlane/tickcol/store.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pitlane {

inline constexpr char kTickCatalogMagic[9] = "PLTKCCAT";
inline constexpr uint32_t kTickCatalogVersion = 1;
inline constexpr int kTickCatalogMaxParts = 256;

enum : uint8_t {
    kTickCatalogAdded = 1u << 0,
    kTickCatalogRemoved = 1u << 1,
    kTickCatalogRows = 1u << 2,
    kTickCatalogRange = 1u << 3,
    kTickCatalogDigest = 1u << 4,
    kTickCatalogSchema = 1u << 5,
};

struct TickPartitionInfo {
    char market[32]{};
    char instrument[64]{};
    char freq[32]{};
    uint32_t versions{0};
    uint32_t blocks{0};
    uint32_t columns{0};
    uint32_t pad{0};
    uint64_t rows{0};
    uint64_t bytes{0};
    uint64_t commit_bytes{0};
    uint64_t schema_hash{0};
    uint64_t prefix_hash{0};
    int64_t first_ts{0};
    int64_t last_ts{0};
};

struct TickDatasetManifest {
    char dataset_id[32]{};
    char parent_id[32]{};
    uint64_t content_hash{0};
    uint64_t created_us{0};
    uint32_t partition_count{0};
    uint32_t pad{0};
    TickPartitionInfo parts[kTickCatalogMaxParts]{};
};

struct TickCatalogVerifyReport {
    bool ok{false};
    uint32_t checked{0};
    uint32_t missing{0};
    uint32_t size_bad{0};
    uint32_t digest_bad{0};
    uint32_t schema_bad{0};
    uint32_t meta_bad{0};
    char detail[192]{};
};

struct TickCatalogChange {
    TickPartitionInfo before{};
    TickPartitionInfo after{};
    uint8_t mask{0};
    uint8_t pad[7]{};
};

struct TickCatalogDiff {
    uint32_t added{0};
    uint32_t removed{0};
    uint32_t changed{0};
    uint32_t total{0};
    int64_t delta_rows{0};
    TickCatalogChange rows[kTickCatalogMaxParts]{};
};

namespace tickcol_catalog_detail {

inline void set_err(char* err, int cap, const char* msg) noexcept {
    if (err && cap > 0) std::snprintf(err, static_cast<std::size_t>(cap), "%s", msg ? msg : "catalog error");
}

inline bool fnv_bytes(uint64_t& h, const void* p, std::size_t n) noexcept {
    const auto* b = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return true;
}

inline bool name_ok(const char* s, std::size_t cap) noexcept {
    if (!s || !s[0]) return false;
    std::size_t n = 0;
    for (; s[n]; ++n) {
        if (n >= cap) return false;
        const unsigned char c = static_cast<unsigned char>(s[n]);
        if (c <= ' ' || c == '/' || c == '\\' || c == '\t' || c == '\n' || c == '\r') return false;
    }
    return n > 0;
}

inline std::string join_root(const std::string& root) noexcept {
    std::string r = root;
    while (r.size() > 1 && r.back() == '/') r.pop_back();
    return r;
}

inline bool is_dir(const std::string& path) noexcept {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

inline bool is_file(const std::string& path) noexcept {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

inline uint64_t schema_digest(const TickSchema& s) noexcept {
    uint64_t h = 1469598103934665603ull;
    const uint16_t n = s.ncols;
    fnv_bytes(h, &n, sizeof n);
    for (uint16_t i = 0; i < n; ++i) {
        fnv_bytes(h, s.cols[i].name, kTickNameCap);
        fnv_bytes(h, &s.cols[i].type, sizeof s.cols[i].type);
    }
    return h;
}

inline bool file_prefix_hash(const std::string& path, uint64_t bytes, uint64_t& out) noexcept {
    out = 1469598103934665603ull;
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) < bytes) {
        ::close(fd);
        return false;
    }
    char buf[65536];
    uint64_t remain = bytes;
    uint64_t off = 0;
    while (remain > 0) {
        const std::size_t want = remain < sizeof buf ? static_cast<std::size_t>(remain) : sizeof buf;
        const ssize_t got = ::pread(fd, buf, want, static_cast<off_t>(off));
        if (got <= 0) {
            ::close(fd);
            return false;
        }
        fnv_bytes(out, buf, static_cast<std::size_t>(got));
        off += static_cast<uint64_t>(got);
        remain -= static_cast<uint64_t>(got);
    }
    ::close(fd);
    return true;
}

inline bool file_size_of(const std::string& path, uint64_t& out) noexcept {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;
    out = static_cast<uint64_t>(st.st_size);
    return true;
}

inline std::string part_path(const std::string& root, const TickPartitionInfo& p) noexcept {
    char buf[1024];
    std::snprintf(buf, sizeof buf, "%s/%s/%s/%s.tkc", root.c_str(), p.market, p.instrument, p.freq);
    return std::string(buf);
}

inline bool key_less(const TickPartitionInfo& a, const TickPartitionInfo& b) noexcept {
    const int m = std::strcmp(a.market, b.market);
    if (m != 0) return m < 0;
    const int i = std::strcmp(a.instrument, b.instrument);
    if (i != 0) return i < 0;
    return std::strcmp(a.freq, b.freq) < 0;
}

inline bool key_eq(const TickPartitionInfo& a, const TickPartitionInfo& b) noexcept {
    return std::strcmp(a.market, b.market) == 0 && std::strcmp(a.instrument, b.instrument) == 0 &&
           std::strcmp(a.freq, b.freq) == 0;
}

inline void format_part_line(const TickPartitionInfo& p, char* out, std::size_t cap) noexcept {
    std::snprintf(out, cap,
                  "p %s %s %s %u %u %u %llu %llu %llu %lld %lld %016llx %016llx\n", p.market, p.instrument,
                  p.freq, static_cast<unsigned>(p.versions), static_cast<unsigned>(p.blocks),
                  static_cast<unsigned>(p.columns), static_cast<unsigned long long>(p.rows),
                  static_cast<unsigned long long>(p.bytes), static_cast<unsigned long long>(p.commit_bytes),
                  static_cast<long long>(p.first_ts), static_cast<long long>(p.last_ts),
                  static_cast<unsigned long long>(p.schema_hash),
                  static_cast<unsigned long long>(p.prefix_hash));
}

inline bool validate_manifest(const TickDatasetManifest& m) noexcept {
    if (m.partition_count == 0 || m.partition_count > static_cast<uint32_t>(kTickCatalogMaxParts)) return false;
    for (uint32_t i = 0; i < m.partition_count; ++i) {
        const TickPartitionInfo& p = m.parts[i];
        if (!name_ok(p.market, sizeof p.market) || !name_ok(p.instrument, sizeof p.instrument) ||
            !name_ok(p.freq, sizeof p.freq)) {
            return false;
        }
        if (p.rows == 0 || p.blocks == 0 || p.versions == 0 || p.columns == 0 ||
            p.commit_bytes < kTickStoreHeaderBytes || p.bytes < p.commit_bytes) {
            return false;
        }
        if (i > 0 && !key_less(m.parts[i - 1], p)) return false;
    }
    return true;
}

inline uint64_t content_digest(const TickDatasetManifest& m) noexcept {
    uint64_t h = 1469598103934665603ull;
    const uint32_t n = m.partition_count;
    fnv_bytes(h, &n, sizeof n);
    char line[512];
    for (uint32_t i = 0; i < n; ++i) {
        format_part_line(m.parts[i], line, sizeof line);
        fnv_bytes(h, line, std::strlen(line));
    }
    return h;
}

inline int64_t now_wall_us() noexcept {
    struct timespec ts {};
    if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000000ll + static_cast<int64_t>(ts.tv_nsec) / 1000;
}

}  // namespace tickcol_catalog_detail

// Scans <root>/<market>/<instrument>/<freq>.tkc and builds an immutable
// manifest. `now_us` <= 0 uses the wall clock. `parent_id` may be empty; when
// non-null it is recorded as lineage without changing the content hash.
inline bool tickcol_catalog_build(const char* root, TickDatasetManifest& out, char* err, int err_cap,
                                  int64_t now_us = 0, const char* parent_id = nullptr) noexcept {
    using namespace tickcol_catalog_detail;
    out = TickDatasetManifest{};
    if (!root || !root[0]) {
        set_err(err, err_cap, "invalid root");
        return false;
    }
    const std::string base = join_root(root);
    if (!is_dir(base)) {
        set_err(err, err_cap, "root is not a directory");
        return false;
    }
    if (parent_id && parent_id[0]) {
        if (std::strlen(parent_id) >= sizeof out.parent_id) {
            set_err(err, err_cap, "parent id too long");
            return false;
        }
        std::snprintf(out.parent_id, sizeof out.parent_id, "%s", parent_id);
    }
    DIR* d_root = ::opendir(base.c_str());
    if (!d_root) {
        set_err(err, err_cap, "cannot open root");
        return false;
    }
    std::vector<std::string> markets;
    while (dirent* e = ::readdir(d_root)) {
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
        const std::string p = base + "/" + e->d_name;
        if (is_dir(p)) markets.emplace_back(e->d_name);
    }
    ::closedir(d_root);
    std::sort(markets.begin(), markets.end());
    for (const std::string& market : markets) {
        if (!name_ok(market.c_str(), 32)) continue;
        const std::string mp = base + "/" + market;
        DIR* d_m = ::opendir(mp.c_str());
        if (!d_m) continue;
        std::vector<std::string> instruments;
        while (dirent* e = ::readdir(d_m)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            if (is_dir(mp + "/" + e->d_name)) instruments.emplace_back(e->d_name);
        }
        ::closedir(d_m);
        std::sort(instruments.begin(), instruments.end());
        for (const std::string& instrument : instruments) {
            if (!name_ok(instrument.c_str(), 64)) continue;
            const std::string ip = mp + "/" + instrument;
            DIR* d_i = ::opendir(ip.c_str());
            if (!d_i) continue;
            std::vector<std::string> freqs;
            while (dirent* e = ::readdir(d_i)) {
                const std::string name = e->d_name;
                static const char kExt[] = ".tkc";
                if (name.size() <= 4 || name.compare(name.size() - 4, 4, kExt) != 0) continue;
                if (!is_file(ip + "/" + name)) continue;
                freqs.emplace_back(name.substr(0, name.size() - 4));
            }
            ::closedir(d_i);
            std::sort(freqs.begin(), freqs.end());
            for (const std::string& freq : freqs) {
                if (!name_ok(freq.c_str(), 32)) continue;
                if (out.partition_count >= static_cast<uint32_t>(kTickCatalogMaxParts)) {
                    set_err(err, err_cap, "too many partitions");
                    out = TickDatasetManifest{};
                    return false;
                }
                TickPartitionInfo p{};
                std::snprintf(p.market, sizeof p.market, "%s", market.c_str());
                std::snprintf(p.instrument, sizeof p.instrument, "%s", instrument.c_str());
                std::snprintf(p.freq, sizeof p.freq, "%s", freq.c_str());
                const std::string path = ip + "/" + freq + ".tkc";
                TickStoreReader rd;
                if (!rd.open(path.c_str())) {
                    set_err(err, err_cap, rd.error());
                    out = TickDatasetManifest{};
                    return false;
                }
                TickStoreMeta meta{};
                if (!rd.meta(meta)) {
                    set_err(err, err_cap, "partition metadata failed");
                    out = TickDatasetManifest{};
                    return false;
                }
                p.versions = meta.versions;
                p.blocks = meta.blocks;
                p.columns = meta.columns;
                p.rows = meta.rows;
                p.bytes = meta.bytes;
                p.commit_bytes = rd.committed_bytes();
                p.first_ts = meta.first_ts;
                p.last_ts = meta.last_ts;
                p.schema_hash = schema_digest(rd.schema());
                if (!file_prefix_hash(path, p.commit_bytes, p.prefix_hash)) {
                    set_err(err, err_cap, "partition digest failed");
                    out = TickDatasetManifest{};
                    return false;
                }
                out.parts[out.partition_count++] = p;
            }
        }
    }
    if (out.partition_count == 0) {
        set_err(err, err_cap, "no tickcol partitions under root");
        return false;
    }
    // Directory scan is already sorted by market/instrument/freq; keep the
    // explicit sort so the manifest digest does not depend on that detail.
    std::sort(out.parts, out.parts + out.partition_count, key_less);
    if (!validate_manifest(out)) {
        set_err(err, err_cap, "invalid manifest");
        out = TickDatasetManifest{};
        return false;
    }
    out.content_hash = content_digest(out);
    std::snprintf(out.dataset_id, sizeof out.dataset_id, "%016llx",
                  static_cast<unsigned long long>(out.content_hash));
    out.created_us = now_us > 0 ? now_us : now_wall_us();
    return true;
}

inline bool tickcol_catalog_save(const char* path, const TickDatasetManifest& m, char* err, int err_cap) noexcept {
    using namespace tickcol_catalog_detail;
    if (!path || !path[0] || !validate_manifest(m)) {
        set_err(err, err_cap, "invalid manifest or path");
        return false;
    }
    if (m.content_hash != content_digest(m)) {
        set_err(err, err_cap, "manifest hash mismatch");
        return false;
    }
    char tmp[1200];
    std::snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, static_cast<long>(::getpid()));
    std::FILE* f = std::fopen(tmp, "wb");
    if (!f) {
        set_err(err, err_cap, "cannot create manifest");
        return false;
    }
    uint64_t h = 1469598103934665603ull;
    char line[512];
    const int n = std::snprintf(line, sizeof line, "%s %u\nid %s\nparent %s\ncreated_us %lld\nparts %u\n",
                                kTickCatalogMagic, kTickCatalogVersion, m.dataset_id,
                                m.parent_id[0] ? m.parent_id : "-", static_cast<long long>(m.created_us),
                                m.partition_count);
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof line) {
        std::fclose(f);
        std::remove(tmp);
        set_err(err, err_cap, "manifest header overflow");
        return false;
    }
    fnv_bytes(h, line, static_cast<std::size_t>(n));
    bool ok = std::fwrite(line, 1, static_cast<std::size_t>(n), f) == static_cast<std::size_t>(n);
    for (uint32_t i = 0; ok && i < m.partition_count; ++i) {
        format_part_line(m.parts[i], line, sizeof line);
        const std::size_t len = std::strlen(line);
        fnv_bytes(h, line, len);
        ok = std::fwrite(line, 1, len, f) == len;
    }
    if (ok) {
        const int hn = std::snprintf(line, sizeof line, "hash %016llx\n",
                                     static_cast<unsigned long long>(h));
        ok = hn > 0 && static_cast<std::size_t>(hn) < sizeof line &&
             std::fwrite(line, 1, static_cast<std::size_t>(hn), f) == static_cast<std::size_t>(hn);
    }
    if (ok) ok = std::fflush(f) == 0 && ::fsync(fileno(f)) == 0;
    if (std::fclose(f) != 0) ok = false;
    if (!ok) {
        std::remove(tmp);
        set_err(err, err_cap, "manifest write failed");
        return false;
    }
    if (std::rename(tmp, path) != 0) {
        std::remove(tmp);
        set_err(err, err_cap, "manifest rename failed");
        return false;
    }
    return true;
}

inline bool tickcol_catalog_load(const char* path, TickDatasetManifest& out, char* err, int err_cap) noexcept {
    using namespace tickcol_catalog_detail;
    out = TickDatasetManifest{};
    if (!path || !path[0]) {
        set_err(err, err_cap, "invalid manifest path");
        return false;
    }
    std::FILE* f = std::fopen(path, "rb");
    if (!f) {
        set_err(err, err_cap, "cannot open manifest");
        return false;
    }
    std::string text;
    char buf[4096];
    while (true) {
        const std::size_t got = std::fread(buf, 1, sizeof buf, f);
        text.append(buf, got);
        if (got < sizeof buf) break;
        if (text.size() > 1024 * 1024) {
            std::fclose(f);
            set_err(err, err_cap, "manifest too large");
            return false;
        }
    }
    const bool read_err = std::ferror(f) != 0;
    std::fclose(f);
    if (read_err || text.empty() || text.back() != '\n') {
        set_err(err, err_cap, "manifest truncated");
        return false;
    }
    const std::size_t hash_pos = text.rfind("hash ");
    if (hash_pos == std::string::npos || (hash_pos > 0 && text[hash_pos - 1] != '\n')) {
        set_err(err, err_cap, "manifest missing checksum");
        return false;
    }
    unsigned long long stored = 0;
    if (std::sscanf(text.c_str() + hash_pos, "hash %llx", &stored) != 1) {
        set_err(err, err_cap, "bad manifest checksum");
        return false;
    }
    uint64_t actual = 1469598103934665603ull;
    fnv_bytes(actual, text.data(), hash_pos);
    if (actual != static_cast<uint64_t>(stored)) {
        set_err(err, err_cap, "manifest checksum mismatch");
        return false;
    }
    // Parse the verified body line by line.
    const char* p = text.c_str();
    const char* const end = text.c_str() + hash_pos;
    int first = 0;
    unsigned declared_parts = 0;
    bool have_parts = false;
    while (p < end) {
        const char* nl = static_cast<const char*>(std::memchr(p, '\n', static_cast<std::size_t>(end - p)));
        if (!nl) {
            set_err(err, err_cap, "manifest missing newline");
            return false;
        }
        std::string line(p, static_cast<std::size_t>(nl - p));
        p = nl + 1;
        if (line.empty()) continue;
        if (first == 0) {
            char magic[16]{};
            unsigned ver = 0;
            if (std::sscanf(line.c_str(), "%15s %u", magic, &ver) != 2 || std::strcmp(magic, kTickCatalogMagic) != 0 ||
                ver != kTickCatalogVersion) {
                set_err(err, err_cap, "bad manifest header");
                return false;
            }
            ++first;
            continue;
        }
        if (line[0] == 'p' && line[1] == ' ') {
            if (out.partition_count >= static_cast<uint32_t>(kTickCatalogMaxParts)) {
                set_err(err, err_cap, "too many manifest partitions");
                return false;
            }
            TickPartitionInfo& q = out.parts[out.partition_count];
            char m[40]{};
            char in[80]{};
            char fr[40]{};
            unsigned versions = 0, blocks = 0, columns = 0;
            unsigned long long rows = 0, bytes = 0, cbytes = 0;
            long long fts = 0, lts = 0;
            unsigned long long sh = 0, ph = 0;
            const int got = std::sscanf(line.c_str(),
                                        "p %39s %79s %39s %u %u %u %llu %llu %llu %lld %lld %llx %llx", m, in,
                                        fr, &versions, &blocks, &columns, &rows, &bytes, &cbytes, &fts, &lts,
                                        &sh, &ph);
            if (got != 13 || !name_ok(m, sizeof q.market) || !name_ok(in, sizeof q.instrument) ||
                !name_ok(fr, sizeof q.freq)) {
                set_err(err, err_cap, "bad manifest partition row");
                return false;
            }
            std::memcpy(q.market, m, std::strlen(m) + 1);
            std::memcpy(q.instrument, in, std::strlen(in) + 1);
            std::memcpy(q.freq, fr, std::strlen(fr) + 1);
            q.versions = static_cast<uint32_t>(versions);
            q.blocks = static_cast<uint32_t>(blocks);
            q.columns = static_cast<uint32_t>(columns);
            q.rows = static_cast<uint64_t>(rows);
            q.bytes = static_cast<uint64_t>(bytes);
            q.commit_bytes = static_cast<uint64_t>(cbytes);
            q.first_ts = static_cast<int64_t>(fts);
            q.last_ts = static_cast<int64_t>(lts);
            q.schema_hash = static_cast<uint64_t>(sh);
            q.prefix_hash = static_cast<uint64_t>(ph);
            ++out.partition_count;
            ++first;
            continue;
        }
        if (line.compare(0, 3, "id ") == 0) {
            if (std::strlen(line.c_str() + 3) >= sizeof out.dataset_id) {
                set_err(err, err_cap, "bad manifest id");
                return false;
            }
            std::snprintf(out.dataset_id, sizeof out.dataset_id, "%s", line.c_str() + 3);
        } else if (line.compare(0, 7, "parent ") == 0) {
            const char* pv = line.c_str() + 7;
            if (std::strcmp(pv, "-") != 0) {
                if (std::strlen(pv) >= sizeof out.parent_id) {
                    set_err(err, err_cap, "bad manifest parent");
                    return false;
                }
                std::snprintf(out.parent_id, sizeof out.parent_id, "%s", pv);
            }
        } else if (line.compare(0, 11, "created_us ") == 0) {
            long long v = 0;
            if (std::sscanf(line.c_str() + 11, "%lld", &v) != 1) {
                set_err(err, err_cap, "bad manifest time");
                return false;
            }
            out.created_us = static_cast<int64_t>(v);
        } else if (line.compare(0, 6, "parts ") == 0) {
            unsigned v = 0;
            if (std::sscanf(line.c_str() + 6, "%u", &v) != 1 ||
                v > static_cast<uint32_t>(kTickCatalogMaxParts)) {
                set_err(err, err_cap, "bad manifest count");
                return false;
            }
            declared_parts = v;
            have_parts = true;
        } else {
            set_err(err, err_cap, "unknown manifest line");
            return false;
        }
    }
    if (first == 0 || !have_parts || declared_parts != out.partition_count || !validate_manifest(out)) {
        set_err(err, err_cap, "invalid manifest");
        out = TickDatasetManifest{};
        return false;
    }
    out.content_hash = content_digest(out);
    char want[32]{};
    std::snprintf(want, sizeof want, "%016llx", static_cast<unsigned long long>(out.content_hash));
    if (std::strcmp(want, out.dataset_id) != 0) {
        set_err(err, err_cap, "manifest id mismatch");
        out = TickDatasetManifest{};
        return false;
    }
    return true;
}

inline bool tickcol_catalog_verify(const char* root, const TickDatasetManifest& m, TickCatalogVerifyReport& out,
                                   char* err, int err_cap) noexcept {
    using namespace tickcol_catalog_detail;
    out = TickCatalogVerifyReport{};
    if (!root || !root[0] || !validate_manifest(m)) {
        set_err(err, err_cap, "invalid manifest");
        return false;
    }
    const std::string base = join_root(root);
    for (uint32_t i = 0; i < m.partition_count; ++i) {
        const TickPartitionInfo& p = m.parts[i];
        ++out.checked;
        const std::string path = part_path(base, p);
        uint64_t fsize = 0;
        if (!file_size_of(path, fsize)) {
            ++out.missing;
            if (!out.detail[0]) std::snprintf(out.detail, sizeof out.detail, "missing %s/%s/%s", p.market, p.instrument, p.freq);
            continue;
        }
        if (fsize < p.commit_bytes) {
            ++out.size_bad;
            if (!out.detail[0]) std::snprintf(out.detail, sizeof out.detail, "short %s/%s/%s", p.market, p.instrument, p.freq);
            continue;
        }
        uint64_t ph = 0;
        if (!file_prefix_hash(path, p.commit_bytes, ph) || ph != p.prefix_hash) {
            ++out.digest_bad;
            if (!out.detail[0]) std::snprintf(out.detail, sizeof out.detail, "digest %s/%s/%s", p.market, p.instrument, p.freq);
            continue;
        }
        TickStoreReader rd;
        if (!rd.open(path.c_str())) {
            ++out.meta_bad;
            if (!out.detail[0]) std::snprintf(out.detail, sizeof out.detail, "open %s/%s/%s", p.market, p.instrument, p.freq);
            continue;
        }
        if (schema_digest(rd.schema()) != p.schema_hash || rd.versions() < p.versions ||
            rd.rows_of(p.versions) != p.rows) {
            ++out.schema_bad;
            if (!out.detail[0]) std::snprintf(out.detail, sizeof out.detail, "schema %s/%s/%s", p.market, p.instrument, p.freq);
            continue;
        }
    }
    out.ok = out.missing == 0 && out.size_bad == 0 && out.digest_bad == 0 && out.schema_bad == 0 &&
             out.meta_bad == 0;
    if (!out.ok) set_err(err, err_cap, out.detail);
    return out.ok;
}

inline void tickcol_catalog_diff(const TickDatasetManifest& prev, const TickDatasetManifest& cur,
                                 TickCatalogDiff& out) noexcept {
    using namespace tickcol_catalog_detail;
    out = TickCatalogDiff{};
    int64_t prev_rows = 0;
    int64_t cur_rows = 0;
    for (uint32_t i = 0; i < prev.partition_count; ++i) prev_rows += static_cast<int64_t>(prev.parts[i].rows);
    for (uint32_t i = 0; i < cur.partition_count; ++i) cur_rows += static_cast<int64_t>(cur.parts[i].rows);
    out.delta_rows = cur_rows - prev_rows;
    uint32_t pi = 0;
    uint32_t ci = 0;
    while (pi < prev.partition_count || ci < cur.partition_count) {
        if (out.total >= static_cast<uint32_t>(kTickCatalogMaxParts)) break;
        const bool has_p = pi < prev.partition_count;
        const bool has_c = ci < cur.partition_count;
        if (!has_c || (has_p && key_less(prev.parts[pi], cur.parts[ci]))) {
            TickCatalogChange& ch = out.rows[out.total++];
            ch.before = prev.parts[pi++];
            ch.mask = kTickCatalogRemoved;
            ++out.removed;
        } else if (!has_p || key_less(cur.parts[ci], prev.parts[pi])) {
            TickCatalogChange& ch = out.rows[out.total++];
            ch.after = cur.parts[ci++];
            ch.mask = kTickCatalogAdded;
            ++out.added;
        } else {
            const TickPartitionInfo& a = prev.parts[pi++];
            const TickPartitionInfo& b = cur.parts[ci++];
            uint8_t mask = 0;
            if (a.rows != b.rows) mask |= kTickCatalogRows;
            if (a.first_ts != b.first_ts || a.last_ts != b.last_ts) mask |= kTickCatalogRange;
            if (a.schema_hash != b.schema_hash) mask |= kTickCatalogSchema;
            if (a.prefix_hash != b.prefix_hash || a.versions != b.versions || a.blocks != b.blocks ||
                a.commit_bytes != b.commit_bytes) {
                mask |= kTickCatalogDigest;
            }
            if (mask != 0) {
                TickCatalogChange& ch = out.rows[out.total++];
                ch.before = a;
                ch.after = b;
                ch.mask = mask;
                ++out.changed;
            }
        }
    }
}

// Snapshot query gateway: selects partitions matching the optional market /
// instrument / frequency filters whose [first_ts, last_ts] overlaps the
// inclusive query range. Null or empty filters match all. Writes at most `cap`
// indices and returns the total match count, or -1 on invalid arguments.
inline int tickcol_catalog_select(const TickDatasetManifest& m, const char* market, const char* instrument,
                                  const char* freq, int64_t since, int64_t until, uint16_t* out,
                                  int cap) noexcept {
    using namespace tickcol_catalog_detail;
    if (!validate_manifest(m) || cap < 0 || (cap > 0 && !out) || until < since) return -1;
    int matches = 0;
    for (uint32_t i = 0; i < m.partition_count; ++i) {
        const TickPartitionInfo& p = m.parts[i];
        if (market && market[0] && std::strcmp(market, p.market) != 0) continue;
        if (instrument && instrument[0] && std::strcmp(instrument, p.instrument) != 0) continue;
        if (freq && freq[0] && std::strcmp(freq, p.freq) != 0) continue;
        if (p.last_ts < since || p.first_ts > until) continue;
        if (matches < cap) out[matches] = static_cast<uint16_t>(i);
        ++matches;
    }
    return matches;
}

// Reads a pinned partition version. The file may have grown since the manifest
// was built; only the recorded commit version and time range are returned.
inline bool tickcol_catalog_read(const char* root, const TickDatasetManifest& m, uint32_t part_index,
                                 int64_t since, int64_t until, TickFrame& out, const uint32_t* cols, int ncols,
                                 char* err, int err_cap) noexcept {
    using namespace tickcol_catalog_detail;
    if (!root || !root[0] || !validate_manifest(m) || part_index >= m.partition_count) {
        set_err(err, err_cap, "invalid catalog read arguments");
        return false;
    }
    const TickPartitionInfo& p = m.parts[part_index];
    const std::string path = part_path(join_root(root), p);
    TickStoreReader rd;
    if (!rd.open(path.c_str())) {
        set_err(err, err_cap, rd.error());
        return false;
    }
    if (schema_digest(rd.schema()) != p.schema_hash || rd.versions() < p.versions ||
        rd.rows_of(p.versions) != p.rows) {
        set_err(err, err_cap, "partition does not match manifest");
        return false;
    }
    if (!rd.read_range(p.versions, since, until, out, cols, ncols)) {
        set_err(err, err_cap, rd.error());
        return false;
    }
    return true;
}

}  // namespace pitlane
