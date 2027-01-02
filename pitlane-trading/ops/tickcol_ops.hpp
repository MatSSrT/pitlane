#pragma once

// Console-side tickcol adapter manager. It owns either the built-in tickcol
// adapter or an external shared-library adapter loaded from tickcol.conf, and
// exposes backend-neutral catalog snapshots, bars, quote stats, features and
// CSV import for the HTTP console. All operations are cold path.

#include "pitlane/tickcol/adapter.hpp"

#ifdef PITLANE_TRADING_HAS_TICKCOL
#include "ops/tickcol_builtin_adapter.hpp"
#endif

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fstream>
#include <initializer_list>
#include <mutex>
#include <new>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace trading_ops {

using TickcolPartition = pitlane::tickcol::Partition;
using TickcolBar = pitlane::tickcol::Bar;
using TickcolQuoteStat = pitlane::tickcol::QuoteStat;
using TickcolFeatureResult = pitlane::tickcol::FeatureResult;

struct TickcolConfig {
    std::string adapter{"builtin"};
    std::string root;
    std::string options;
    std::string catalog;
};

struct TickcolSnapshot {
    std::string adapter;
    std::string root;
    int64_t created_us{0};
    std::vector<TickcolPartition> parts;
};

enum : uint16_t {
    kTickcolDiffAdded = 1u << 0,
    kTickcolDiffRemoved = 1u << 1,
    kTickcolDiffVersion = 1u << 2,
    kTickcolDiffRows = 1u << 3,
    kTickcolDiffBytes = 1u << 4,
    kTickcolDiffRange = 1u << 5,
    kTickcolDiffDigest = 1u << 6,
    kTickcolDiffBlocks = 1u << 7,
    kTickcolDiffColumns = 1u << 8,
    kTickcolDiffSchema = 1u << 9,
};

struct TickcolDiffItem {
    TickcolPartition before{};
    TickcolPartition after{};
    uint16_t mask{0};
};

struct TickcolDiffReport {
    bool ok{false};
    uint32_t snapshot_parts{0};
    uint32_t current_parts{0};
    uint32_t added{0};
    uint32_t removed{0};
    uint32_t changed{0};
    int64_t delta_rows{0};
    std::vector<TickcolDiffItem> items;
};

struct TickcolStatus {
    bool loaded{false};
    std::string error;
    pitlane::tickcol::AdapterInfo info{};
    TickcolConfig cfg;
    bool snapshot_exists{false};
};

class TickcolManager {
public:
    TickcolManager() = default;
    TickcolManager(const TickcolManager&) = delete;
    TickcolManager& operator=(const TickcolManager&) = delete;
    ~TickcolManager() { close(); }

    void init(const char* conf_path, const char* default_root, const char* default_catalog, const char* work_dir) {
        std::lock_guard<std::mutex> lk(mu_);
        if (initialized_) return;
        initialized_ = true;
        conf_path_ = conf_path ? conf_path : "";
        work_dir_ = work_dir ? work_dir : "";
        cfg_ = TickcolConfig{};
        cfg_.root = default_root ? default_root : "";
        cfg_.catalog = default_catalog ? default_catalog : "";
        load_conf_locked();
        if (cfg_.adapter.empty()) cfg_.adapter = "builtin";
        if (cfg_.root.empty()) cfg_.root = default_root ? default_root : "";
        if (cfg_.catalog.empty()) cfg_.catalog = default_catalog ? default_catalog : "";
        std::string err;
        Loaded next{};
        if (!load_adapter_locked(cfg_, next, err)) {
            error_ = err;
            loaded_flag_ = false;
            return;
        }
        unload_locked(loaded_);
        loaded_ = next;
        loaded_flag_ = true;
        error_.clear();
    }

    void close() {
        std::lock_guard<std::mutex> lk(mu_);
        unload_locked(loaded_);
        loaded_flag_ = false;
    }

    TickcolStatus status() const {
        std::lock_guard<std::mutex> lk(mu_);
        TickcolStatus s;
        s.loaded = loaded_flag_ && loaded_.adapter != nullptr;
        s.error = error_;
        if (s.loaded) s.info = loaded_.adapter->info();
        s.cfg = cfg_;
        s.snapshot_exists = !cfg_.catalog.empty() && ::access(cfg_.catalog.c_str(), R_OK) == 0;
        return s;
    }

    bool reload(const std::string& adapter, const std::string& root, const std::string& options,
                const std::string& catalog, std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        if (root.empty()) {
            err = "root is required";
            return false;
        }
        TickcolConfig next = cfg_;
        next.adapter = adapter.empty() ? "builtin" : adapter;
        next.root = root;
        next.options = options;
        if (!catalog.empty()) next.catalog = catalog;
        Loaded loaded_next{};
        if (!load_adapter_locked(next, loaded_next, err)) return false;
        if (!save_conf_locked(next, err)) {
            unload_locked(loaded_next);
            return false;
        }
        unload_locked(loaded_);
        loaded_ = loaded_next;
        loaded_flag_ = true;
        cfg_ = next;
        error_.clear();
        return true;
    }

    bool catalog(std::vector<TickcolPartition>& out, std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        return catalog_locked(out, err);
    }

    bool build_snapshot(TickcolSnapshot& out, std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!require_loaded_locked(err)) return false;
        std::vector<TickcolPartition> parts;
        if (!catalog_locked(parts, err)) return false;
        if (parts.empty()) {
            err = "no partitions in catalog";
            return false;
        }
        out = TickcolSnapshot{};
        out.adapter = loaded_.adapter->info().id;
        out.root = cfg_.root;
        out.created_us = wall_us();
        out.parts = parts;
        if (!save_snapshot_locked(out, err)) return false;
        return true;
    }

    bool load_snapshot(TickcolSnapshot& out, std::string& err) const {
        std::lock_guard<std::mutex> lk(mu_);
        return load_snapshot_locked(out, err);
    }

    bool verify_snapshot(TickcolDiffReport& out, std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        out = TickcolDiffReport{};
        if (!require_loaded_locked(err)) return false;
        TickcolSnapshot snap;
        if (!load_snapshot_locked(snap, err)) return false;
        const std::string cur_id = loaded_.adapter->info().id;
        if (snap.adapter != cur_id) {
            err = "snapshot adapter mismatch";
            return false;
        }
        std::vector<TickcolPartition> cur;
        if (!catalog_locked(cur, err)) return false;
        out.snapshot_parts = static_cast<uint32_t>(snap.parts.size());
        out.current_parts = static_cast<uint32_t>(cur.size());
        int64_t snap_rows = 0;
        int64_t cur_rows = 0;
        for (const auto& p : snap.parts) snap_rows += static_cast<int64_t>(p.rows);
        for (const auto& p : cur) cur_rows += static_cast<int64_t>(p.rows);
        out.delta_rows = cur_rows - snap_rows;
        std::vector<bool> cur_seen(cur.size(), false);
        for (const auto& before : snap.parts) {
            int found = -1;
            for (std::size_t j = 0; j < cur.size(); ++j) {
                if (partition_key_eq(before, cur[j])) {
                    found = static_cast<int>(j);
                    break;
                }
            }
            if (found < 0) {
                TickcolDiffItem it{};
                it.before = before;
                it.mask = kTickcolDiffRemoved;
                out.items.push_back(it);
                ++out.removed;
                continue;
            }
            cur_seen[static_cast<std::size_t>(found)] = true;
            const TickcolPartition& after = cur[static_cast<std::size_t>(found)];
            uint16_t mask = diff_mask(before, after);
            if (mask) {
                TickcolDiffItem it{};
                it.before = before;
                it.after = after;
                it.mask = mask;
                out.items.push_back(it);
                ++out.changed;
            }
        }
        for (std::size_t j = 0; j < cur.size(); ++j) {
            if (cur_seen[j]) continue;
            TickcolDiffItem it{};
            it.after = cur[j];
            it.mask = kTickcolDiffAdded;
            out.items.push_back(it);
            ++out.added;
        }
        out.ok = out.added == 0 && out.removed == 0 && out.changed == 0;
        return true;
    }

    bool bars(const pitlane::tickcol::BarRequest& req, std::vector<TickcolBar>& out, std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!require_loaded_locked(err)) return false;
        char e[256]{};
        if (!loaded_.adapter->bars(req, out, e, sizeof e)) {
            err = e[0] ? e : "bars query failed";
            return false;
        }
        return true;
    }

    bool quote_stats(const pitlane::tickcol::QuoteStatsRequest& req, std::vector<TickcolQuoteStat>& out,
                     std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!require_loaded_locked(err)) return false;
        char e[256]{};
        if (!loaded_.adapter->quote_stats(req, out, e, sizeof e)) {
            err = e[0] ? e : "quote stats query failed";
            return false;
        }
        return true;
    }

    bool features(const pitlane::tickcol::FeatureRequest& req, TickcolFeatureResult& out,
                  std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        return features_locked(req, out, err);
    }

    bool import_csv(const pitlane::tickcol::ImportRequest& req,
                    pitlane::tickcol::ImportResult& out, std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!require_loaded_locked(err)) return false;
        char e[256]{};
        if (!loaded_.adapter->import_csv(req, out, e, sizeof e)) {
            err = e[0] ? e : "import failed";
            return false;
        }
        return true;
    }

    bool export_features_npy(const pitlane::tickcol::FeatureRequest& req, const char* path,
                             TickcolFeatureResult& preview, std::string& err) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!path || !path[0]) {
            err = "output path is required";
            return false;
        }
        if (!features_locked(req, preview, err)) return false;
        char e[256]{};
        if (!write_npy_f32(path, preview, e, sizeof e)) {
            err = e[0] ? e : "cannot write npy";
            return false;
        }
        return true;
    }

    std::string snapshot_path() const {
        std::lock_guard<std::mutex> lk(mu_);
        return cfg_.catalog;
    }

    std::string root() const {
        std::lock_guard<std::mutex> lk(mu_);
        return cfg_.root;
    }

    std::string adapter_spec() const {
        std::lock_guard<std::mutex> lk(mu_);
        return cfg_.adapter;
    }

private:
    struct Loaded {
        pitlane::tickcol::Adapter* adapter{nullptr};
        pitlane::tickcol::DestroyFn destroy{nullptr};
        void* dl{nullptr};
    };

    static void builtin_destroy(pitlane::tickcol::Adapter* p) { delete p; }

    bool require_loaded_locked(std::string& err) const {
        if (!loaded_flag_ || !loaded_.adapter) {
            err = error_.empty() ? "tickcol adapter not loaded" : error_;
            return false;
        }
        return true;
    }

    void unload_locked(Loaded& l) {
        if (l.adapter) {
            if (l.destroy) l.destroy(l.adapter);
            else delete l.adapter;
        }
        if (l.dl) ::dlclose(l.dl);
        l = Loaded{};
    }

    bool load_adapter_locked(const TickcolConfig& cfg, Loaded& out, std::string& err) {
        out = Loaded{};
        if (cfg.adapter.empty() || cfg.adapter == "builtin") {
#ifdef PITLANE_TRADING_HAS_TICKCOL
            auto* a = new (std::nothrow) BuiltinTickcolAdapter();
            if (!a) {
                err = "builtin adapter allocation failed";
                return false;
            }
            pitlane::tickcol::AdapterConfig ac{};
            ac.root = cfg.root.c_str();
            ac.work_dir = work_dir_.c_str();
            ac.options = cfg.options.c_str();
            char e[256]{};
            if (!a->configure(ac, e, sizeof e)) {
                delete a;
                err = e[0] ? e : "builtin adapter configure failed";
                return false;
            }
            out.adapter = a;
            out.destroy = builtin_destroy;
            return true;
#else
            err = "builtin tickcol adapter is not available in this build";
            return false;
#endif
        }
        void* h = ::dlopen(cfg.adapter.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            const char* de = ::dlerror();
            err = std::string("cannot load adapter: ") + (de ? de : cfg.adapter.c_str());
            return false;
        }
        auto abi = reinterpret_cast<pitlane::tickcol::AbiFn>(::dlsym(h, "pl_tickcol_adapter_abi"));
        auto create = reinterpret_cast<pitlane::tickcol::CreateFn>(::dlsym(h, "pl_tickcol_adapter_create"));
        auto destroy =
            reinterpret_cast<pitlane::tickcol::DestroyFn>(::dlsym(h, "pl_tickcol_adapter_destroy"));
        if (!abi || !create || !destroy) {
            ::dlclose(h);
            err = "adapter is missing required symbols";
            return false;
        }
        if (abi() != pitlane::tickcol::kAbiVersion) {
            ::dlclose(h);
            err = "adapter ABI version mismatch";
            return false;
        }
        pitlane::tickcol::Adapter* a = create();
        if (!a) {
            ::dlclose(h);
            err = "adapter create failed";
            return false;
        }
        const auto info = a->info();
        if (!info.id[0]) {
            destroy(a);
            ::dlclose(h);
            err = "adapter has empty id";
            return false;
        }
        pitlane::tickcol::AdapterConfig ac{};
        ac.root = cfg.root.c_str();
        ac.work_dir = work_dir_.c_str();
        ac.options = cfg.options.c_str();
        char e[256]{};
        if (!a->configure(ac, e, sizeof e)) {
            destroy(a);
            ::dlclose(h);
            err = e[0] ? e : "adapter configure failed";
            return false;
        }
        out.adapter = a;
        out.destroy = destroy;
        out.dl = h;
        return true;
    }

    bool catalog_locked(std::vector<TickcolPartition>& out, std::string& err) {
        if (!require_loaded_locked(err)) return false;
        char e[256]{};
        if (!loaded_.adapter->catalog(out, e, sizeof e)) {
            err = e[0] ? e : "catalog failed";
            return false;
        }
        std::sort(out.begin(), out.end(), [](const TickcolPartition& a, const TickcolPartition& b) {
            int c = std::strcmp(a.market, b.market);
            if (c != 0) return c < 0;
            c = std::strcmp(a.instrument, b.instrument);
            if (c != 0) return c < 0;
            return std::strcmp(a.freq, b.freq) < 0;
        });
        return true;
    }

    bool features_locked(const pitlane::tickcol::FeatureRequest& req, TickcolFeatureResult& out,
                         std::string& err) {
        if (!require_loaded_locked(err)) return false;
        char e[256]{};
        if (!loaded_.adapter->features(req, out, e, sizeof e)) {
            err = e[0] ? e : "features query failed";
            return false;
        }
        return true;
    }

    static bool partition_key_eq(const TickcolPartition& a, const TickcolPartition& b) {
        return std::strcmp(a.market, b.market) == 0 && std::strcmp(a.instrument, b.instrument) == 0 &&
               std::strcmp(a.freq, b.freq) == 0;
    }

    static uint16_t diff_mask(const TickcolPartition& a, const TickcolPartition& b) {
        uint16_t m = 0;
        if (a.version != b.version) m |= kTickcolDiffVersion;
        if (a.rows != b.rows) m |= kTickcolDiffRows;
        if (a.bytes != b.bytes) m |= kTickcolDiffBytes;
        if (a.first_ts != b.first_ts || a.last_ts != b.last_ts) m |= kTickcolDiffRange;
        if (a.digest != b.digest) m |= kTickcolDiffDigest;
        if (a.blocks != b.blocks) m |= kTickcolDiffBlocks;
        if (a.columns != b.columns) m |= kTickcolDiffColumns;
        if (std::strcmp(a.schema, b.schema) != 0) m |= kTickcolDiffSchema;
        return m;
    }

    static int64_t wall_us() {
        struct timespec ts {};
        clock_gettime(CLOCK_REALTIME, &ts);
        return static_cast<int64_t>(ts.tv_sec) * 1000000ll + static_cast<int64_t>(ts.tv_nsec) / 1000ll;
    }

    static uint64_t fnv1a(const std::string& s) {
        uint64_t h = 1469598103934665603ull;
        for (unsigned char c : s) {
            h ^= c;
            h *= 1099511628211ull;
        }
        return h;
    }

    static std::string trim(const std::string& s) {
        std::size_t a = 0;
        std::size_t b = s.size();
        while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
        return s.substr(a, b - a);
    }

    static std::string clean_field(const char* s) {
        std::string out = s ? s : "";
        for (char& c : out) {
            if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        }
        return out;
    }

    static std::vector<std::string> split_tabs(const std::string& line) {
        std::vector<std::string> out;
        std::string cur;
        for (char c : line) {
            if (c == '\t') {
                out.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        out.push_back(cur);
        return out;
    }

    void load_conf_locked() {
        if (conf_path_.empty()) return;
        std::ifstream f(conf_path_);
        if (!f) return;
        std::string line;
        while (std::getline(f, line)) {
            const std::string t = trim(line);
            if (t.empty() || t[0] == '#') continue;
            const std::size_t eq = t.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = trim(t.substr(0, eq));
            const std::string v = trim(t.substr(eq + 1));
            if (k == "adapter") cfg_.adapter = v;
            else if (k == "root") cfg_.root = v;
            else if (k == "options") cfg_.options = v;
            else if (k == "catalog") cfg_.catalog = v;
        }
    }

    bool save_conf_locked(const TickcolConfig& cfg, std::string& err) const {
        if (conf_path_.empty()) return true;
        const std::string tmp = conf_path_ + ".tmp";
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            err = "cannot write tickcol.conf";
            return false;
        }
        f << "# tickcol adapter configuration\n";
        f << "adapter = " << clean_field(cfg.adapter.c_str()) << "\n";
        f << "root = " << clean_field(cfg.root.c_str()) << "\n";
        f << "options = " << clean_field(cfg.options.c_str()) << "\n";
        f << "catalog = " << clean_field(cfg.catalog.c_str()) << "\n";
        f.flush();
        if (!f.good()) {
            f.close();
            ::unlink(tmp.c_str());
            err = "cannot write tickcol.conf";
            return false;
        }
        f.close();
        if (::rename(tmp.c_str(), conf_path_.c_str()) != 0) {
            ::unlink(tmp.c_str());
            err = "cannot replace tickcol.conf";
            return false;
        }
        return true;
    }

    bool save_snapshot_locked(const TickcolSnapshot& snap, std::string& err) const {
        if (cfg_.catalog.empty()) {
            err = "snapshot path is not configured";
            return false;
        }
        std::string body;
        char line[2048];
        std::snprintf(line, sizeof line, "PLTICKCOL_SNAPSHOT 1\nadapter=%s\nroot=%s\ncreated_us=%lld\ncount=%u\n",
                      clean_field(snap.adapter.c_str()).c_str(), clean_field(snap.root.c_str()).c_str(),
                      static_cast<long long>(snap.created_us), static_cast<unsigned>(snap.parts.size()));
        body += line;
        for (const auto& p : snap.parts) {
            std::snprintf(line, sizeof line, "part=%s\t%s\t%s\t%u\t%u\t%u\t%llu\t%llu\t%016llx\t%lld\t%lld\t%s\t%s\n",
                          clean_field(p.market).c_str(), clean_field(p.instrument).c_str(), clean_field(p.freq).c_str(),
                          static_cast<unsigned>(p.version), static_cast<unsigned>(p.blocks),
                          static_cast<unsigned>(p.columns), static_cast<unsigned long long>(p.rows),
                          static_cast<unsigned long long>(p.bytes), static_cast<unsigned long long>(p.digest),
                          static_cast<long long>(p.first_ts), static_cast<long long>(p.last_ts),
                          clean_field(p.locator).c_str(), clean_field(p.schema).c_str());
            body += line;
        }
        char tail[64];
        std::snprintf(tail, sizeof tail, "checksum=%016llx\n", static_cast<unsigned long long>(fnv1a(body)));
        body += tail;
        const std::string tmp = cfg_.catalog + ".tmp";
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            err = "cannot write snapshot";
            return false;
        }
        f.write(body.data(), static_cast<std::streamsize>(body.size()));
        f.flush();
        if (!f.good()) {
            f.close();
            ::unlink(tmp.c_str());
            err = "cannot write snapshot";
            return false;
        }
        f.close();
        if (::rename(tmp.c_str(), cfg_.catalog.c_str()) != 0) {
            ::unlink(tmp.c_str());
            err = "cannot replace snapshot";
            return false;
        }
        return true;
    }

    bool load_snapshot_locked(TickcolSnapshot& out, std::string& err) const {
        out = TickcolSnapshot{};
        if (cfg_.catalog.empty()) {
            err = "snapshot path is not configured";
            return false;
        }
        std::ifstream f(cfg_.catalog, std::ios::binary);
        if (!f) {
            err = "snapshot not found";
            return false;
        }
        std::string line;
        if (!std::getline(f, line) || trim(line) != "PLTICKCOL_SNAPSHOT 1") {
            err = "invalid snapshot header";
            return false;
        }
        std::string body = line;
        body.push_back('\n');
        bool have_checksum = false;
        std::string expected;
        uint32_t count = 0;
        while (std::getline(f, line)) {
            const std::string t = trim(line);
            if (t.empty()) continue;
            if (t.rfind("checksum=", 0) == 0) {
                if (have_checksum) {
                    err = "duplicate snapshot checksum";
                    return false;
                }
                expected = trim(t.substr(9));
                have_checksum = true;
                continue;
            }
            if (have_checksum) {
                err = "snapshot has trailing data";
                return false;
            }
            if (t.rfind("adapter=", 0) == 0) out.adapter = trim(t.substr(8));
            else if (t.rfind("root=", 0) == 0) out.root = trim(t.substr(5));
            else if (t.rfind("created_us=", 0) == 0) {
                char* end = nullptr;
                out.created_us = std::strtoll(t.c_str() + 11, &end, 10);
                if (!end || *end) {
                    err = "invalid snapshot timestamp";
                    return false;
                }
            } else if (t.rfind("count=", 0) == 0) {
                char* end = nullptr;
                const unsigned long long v = std::strtoull(t.c_str() + 6, &end, 10);
                if (!end || *end || v > 256) {
                    err = "invalid snapshot count";
                    return false;
                }
                count = static_cast<uint32_t>(v);
            } else if (t.rfind("part=", 0) == 0) {
                std::vector<std::string> c = split_tabs(t.substr(5));
                if (c.size() != 13) {
                    err = "invalid snapshot partition";
                    return false;
                }
                TickcolPartition p{};
                auto copy = [](char* dst, std::size_t cap, const std::string& src) {
                    std::snprintf(dst, cap, "%s", src.c_str());
                };
                copy(p.market, sizeof p.market, c[0]);
                copy(p.instrument, sizeof p.instrument, c[1]);
                copy(p.freq, sizeof p.freq, c[2]);
                char* end = nullptr;
                p.version = static_cast<uint32_t>(std::strtoul(c[3].c_str(), &end, 10));
                if (!end || *end) { err = "invalid snapshot version"; return false; }
                p.blocks = static_cast<uint32_t>(std::strtoul(c[4].c_str(), &end, 10));
                if (!end || *end) { err = "invalid snapshot blocks"; return false; }
                p.columns = static_cast<uint32_t>(std::strtoul(c[5].c_str(), &end, 10));
                if (!end || *end) { err = "invalid snapshot columns"; return false; }
                p.rows = std::strtoull(c[6].c_str(), &end, 10);
                if (!end || *end) { err = "invalid snapshot rows"; return false; }
                p.bytes = std::strtoull(c[7].c_str(), &end, 10);
                if (!end || *end) { err = "invalid snapshot bytes"; return false; }
                p.digest = std::strtoull(c[8].c_str(), &end, 16);
                if (!end || *end) { err = "invalid snapshot digest"; return false; }
                p.first_ts = std::strtoll(c[9].c_str(), &end, 10);
                if (!end || *end) { err = "invalid snapshot first_ts"; return false; }
                p.last_ts = std::strtoll(c[10].c_str(), &end, 10);
                if (!end || *end) { err = "invalid snapshot last_ts"; return false; }
                copy(p.locator, sizeof p.locator, c[11]);
                copy(p.schema, sizeof p.schema, c[12]);
                out.parts.push_back(p);
            } else {
                err = "invalid snapshot line";
                return false;
            }
            body += line;
            body.push_back('\n');
        }
        if (!have_checksum || out.adapter.empty() || out.parts.size() != count) {
            err = "incomplete snapshot";
            return false;
        }
        char got[32];
        std::snprintf(got, sizeof got, "%016llx", static_cast<unsigned long long>(fnv1a(body)));
        if (expected != got) {
            err = "snapshot checksum mismatch";
            return false;
        }
        return true;
    }

    static bool write_npy_f32(const char* path, const TickcolFeatureResult& fr, char* err, int cap) {
        if (!path || !path[0] || fr.ncols <= 0 || fr.ncols > TickcolFeatureResult::kMaxCols || fr.rows < 0 ||
            (fr.rows > 0 && fr.data.size() < static_cast<std::size_t>(fr.rows) * static_cast<std::size_t>(fr.ncols))) {
            pitlane::tickcol::set_error(err, cap, "invalid feature matrix");
            return false;
        }
        char dict[256];
        const int base = std::snprintf(dict, sizeof dict,
                                       "{'descr': '<f4', 'fortran_order': False, 'shape': (%lld, %d), }",
                                       static_cast<long long>(fr.rows), fr.ncols);
        if (base <= 0 || static_cast<std::size_t>(base) >= sizeof dict) {
            pitlane::tickcol::set_error(err, cap, "npy header overflow");
            return false;
        }
        const int pad = (64 - ((10 + base + 1) % 64)) % 64;
        const int hlen = base + pad + 1;
        if (hlen > 65535 || static_cast<std::size_t>(hlen) > 512) {
            pitlane::tickcol::set_error(err, cap, "npy header too long");
            return false;
        }
        char header[512];
        std::memcpy(header, dict, static_cast<std::size_t>(base));
        std::memset(header + base, ' ', static_cast<std::size_t>(pad));
        header[base + pad] = '\n';
        std::FILE* f = std::fopen(path, "wb");
        if (!f) {
            pitlane::tickcol::set_error(err, cap, "cannot open npy output");
            return false;
        }
        static const unsigned char magic[8] = {0x93, 'N', 'U', 'M', 'P', 'Y', 1, 0};
        const unsigned char len_le[2] = {static_cast<unsigned char>(hlen & 0xff),
                                         static_cast<unsigned char>((hlen >> 8) & 0xff)};
        bool ok = std::fwrite(magic, 1, sizeof magic, f) == sizeof magic &&
                  std::fwrite(len_le, 1, sizeof len_le, f) == sizeof len_le &&
                  std::fwrite(header, 1, static_cast<std::size_t>(hlen), f) == static_cast<std::size_t>(hlen);
        if (ok && !fr.data.empty()) {
            ok = std::fwrite(fr.data.data(), sizeof(float), fr.data.size(), f) == fr.data.size();
        }
        if (std::fclose(f) != 0) ok = false;
        if (!ok) pitlane::tickcol::set_error(err, cap, "failed writing npy file");
        return ok;
    }

    mutable std::mutex mu_;
    bool initialized_{false};
    std::string conf_path_;
    std::string work_dir_;
    TickcolConfig cfg_;
    Loaded loaded_{};
    bool loaded_flag_{false};
    std::string error_;
};

}  // namespace trading_ops
