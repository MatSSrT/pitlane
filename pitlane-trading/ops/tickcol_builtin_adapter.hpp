#pragma once

// Built-in tickcol backend for the console adapter contract. It wraps the
// optional pitlane_tickcol module and is compiled into pitlane_trading_core
// when PITLANE_TRADING_HAS_TICKCOL is defined.

#include "pitlane/tickcol/adapter.hpp"

#include "pitlane/tickcol/catalog.hpp"
#include "pitlane/tickcol/columnar.hpp"
#include "pitlane/tickcol/ops.hpp"
#include "pitlane/tickcol/schema.hpp"
#include "pitlane/tickcol/store.hpp"
#include "pitlane/tickcol/tensor.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace trading_ops {

class BuiltinTickcolAdapter final : public pitlane::tickcol::Adapter {
public:
    using Base = pitlane::tickcol::Adapter;

    pitlane::tickcol::AdapterInfo info() const override {
        pitlane::tickcol::AdapterInfo out{};
        std::snprintf(out.id, sizeof out.id, "%s", "builtin");
        std::snprintf(out.name, sizeof out.name, "%s", "pitlane tickcol");
        std::snprintf(out.version, sizeof out.version, "%s", "1");
        std::snprintf(out.description, sizeof out.description, "%s",
                      "built-in tickcol columnar quote store, catalog snapshots, bars, quote stats and features");
        out.caps = pitlane::tickcol::kCapCatalog | pitlane::tickcol::kCapBars |
                   pitlane::tickcol::kCapQuoteStats | pitlane::tickcol::kCapFeatures |
                   pitlane::tickcol::kCapImport | pitlane::tickcol::kCapPinnedRead;
        return out;
    }

    bool configure(const pitlane::tickcol::AdapterConfig& cfg, char* err, int cap) override {
        if (!cfg.root || !cfg.root[0]) {
            pitlane::tickcol::set_error(err, cap, "root is required");
            return false;
        }
        root_ = cfg.root;
        work_dir_ = cfg.work_dir ? cfg.work_dir : "";
        options_ = cfg.options ? cfg.options : "";
        return true;
    }

    bool catalog(std::vector<pitlane::tickcol::Partition>& out, char* err, int cap) override {
        out.clear();
        if (root_.empty()) {
            pitlane::tickcol::set_error(err, cap, "adapter not configured");
            return false;
        }
        pitlane::TickDatasetManifest m{};
        if (!pitlane::tickcol_catalog_build(root_.c_str(), m, err, cap)) return false;
        out.reserve(m.partition_count);
        for (uint32_t i = 0; i < m.partition_count; ++i) {
            const pitlane::TickPartitionInfo& p = m.parts[i];
            pitlane::tickcol::Partition o{};
            std::snprintf(o.market, sizeof o.market, "%s", p.market);
            std::snprintf(o.instrument, sizeof o.instrument, "%s", p.instrument);
            std::snprintf(o.freq, sizeof o.freq, "%s", p.freq);
            char path[512]{};
            if (!pitlane::tickcol_store_path(root_.c_str(), p.market, p.instrument, p.freq, path, sizeof path)) {
                pitlane::tickcol::set_error(err, cap, "invalid partition path");
                out.clear();
                return false;
            }
            std::snprintf(o.locator, sizeof o.locator, "%s", path);
            o.version = p.versions;
            o.blocks = p.blocks;
            o.columns = p.columns;
            o.rows = p.rows;
            o.bytes = p.bytes;
            o.digest = p.prefix_hash;
            o.first_ts = p.first_ts;
            o.last_ts = p.last_ts;
            pitlane::TickStoreReader rd;
            if (rd.open(path)) {
                schema_text(rd.schema(), o.schema, sizeof o.schema);
            } else {
                std::snprintf(o.schema, sizeof o.schema, "%s", "tickcol");
            }
            out.push_back(o);
        }
        return true;
    }

    bool bars(const pitlane::tickcol::BarRequest& req, std::vector<pitlane::tickcol::Bar>& out,
              char* err, int cap) override {
        out.clear();
        if (!req.market || !req.instrument || !req.freq || req.interval_us <= 0) {
            pitlane::tickcol::set_error(err, cap, "invalid bar request");
            return false;
        }
        if (req.until < req.since) {
            pitlane::tickcol::set_error(err, cap, "until before since");
            return false;
        }
        pitlane::TickFrame rows;
        if (!read_frame(req.market, req.instrument, req.freq, req.version, req.since, req.until, rows, err, cap))
            return false;
        pitlane::TickBarConfig bc;
        bc.time_col = pitlane::kTickQuoteExch;
        bc.price_col = pitlane::kTickQuoteLastPx;
        bc.qty_col = pitlane::kTickQuoteLastQty;
        bc.span_us = req.interval_us;
        pitlane::TickFrame bars_frame;
        if (!pitlane::tickcol_bars(rows.view(), bc, req.since, req.until, bars_frame)) {
            pitlane::tickcol::set_error(err, cap, "bar aggregation failed");
            return false;
        }
        const int64_t total = bars_frame.rows;
        const int64_t begin = req.limit > 0 && total > static_cast<int64_t>(req.limit)
                                  ? total - static_cast<int64_t>(req.limit)
                                  : 0;
        out.reserve(static_cast<std::size_t>(total - begin));
        for (int64_t i = begin; i < total; ++i) {
            pitlane::tickcol::Bar b{};
            b.start_us = bars_frame.cols[0].data()[i];
            b.open = bars_frame.cols[1].data()[i];
            b.high = bars_frame.cols[2].data()[i];
            b.low = bars_frame.cols[3].data()[i];
            b.close = bars_frame.cols[4].data()[i];
            b.volume = bars_frame.cols[5].data()[i];
            b.amount = bars_frame.cols[6].data()[i];
            out.push_back(b);
        }
        return true;
    }

    bool quote_stats(const pitlane::tickcol::QuoteStatsRequest& req,
                     std::vector<pitlane::tickcol::QuoteStat>& out, char* err, int cap) override {
        out.clear();
        if (!req.market || !req.instrument || !req.freq) {
            pitlane::tickcol::set_error(err, cap, "invalid stats request");
            return false;
        }
        if (req.until < req.since) {
            pitlane::tickcol::set_error(err, cap, "until before since");
            return false;
        }
        pitlane::TickFrame rows;
        if (!read_frame(req.market, req.instrument, req.freq, req.version, req.since, req.until, rows, err, cap))
            return false;
        pitlane::TickQuoteStatsCfg qc;
        pitlane::TickFrame stats;
        if (!pitlane::tickcol_quote_stats(rows.view(), qc, stats)) {
            pitlane::tickcol::set_error(err, cap, "quote stats failed");
            return false;
        }
        if (stats.rows != rows.rows) {
            pitlane::tickcol::set_error(err, cap, "quote stats row mismatch");
            return false;
        }
        const int64_t total = stats.rows;
        const int64_t begin = req.limit > 0 && total > static_cast<int64_t>(req.limit)
                                  ? total - static_cast<int64_t>(req.limit)
                                  : 0;
        out.reserve(static_cast<std::size_t>(total - begin));
        for (int64_t i = begin; i < total; ++i) {
            pitlane::tickcol::QuoteStat s{};
            s.exch_us = rows.cols[pitlane::kTickQuoteExch].data()[i];
            s.spread = stats.cols[0].data()[i];
            s.mid_x2 = stats.cols[1].data()[i];
            s.imbalance_ppm = stats.cols[2].data()[i];
            out.push_back(s);
        }
        return true;
    }

    bool features(const pitlane::tickcol::FeatureRequest& req,
                  pitlane::tickcol::FeatureResult& out, char* err, int cap) override {
        out = pitlane::tickcol::FeatureResult{};
        if (!req.market || !req.instrument || !req.freq) {
            pitlane::tickcol::set_error(err, cap, "invalid feature request");
            return false;
        }
        if (req.until < req.since) {
            pitlane::tickcol::set_error(err, cap, "until before since");
            return false;
        }
        pitlane::TickFrame rows;
        if (!read_frame(req.market, req.instrument, req.freq, req.version, req.since, req.until, rows, err, cap))
            return false;
        if (rows.rows <= 0) {
            pitlane::tickcol::set_error(err, cap, "no rows in range");
            return false;
        }
        if (rows.rows > 2000000) {
            pitlane::tickcol::set_error(err, cap, "too many rows for feature export");
            return false;
        }
        pitlane::TickFeatureBuilder fb;
        if (!fb.add("last_px", pitlane::TickFeatureKind::Raw, pitlane::kTickQuoteLastPx) ||
            !fb.add("spread", pitlane::TickFeatureKind::Spread) ||
            !fb.add("imbalance", pitlane::TickFeatureKind::Imbalance) ||
            !fb.add("ret_1", pitlane::TickFeatureKind::ReturnPpm, pitlane::kTickQuoteLastPx, 1) ||
            !fb.add("sma_8", pitlane::TickFeatureKind::Sma, pitlane::kTickQuoteLastPx, 8) ||
            !fb.add("ema_8", pitlane::TickFeatureKind::Ema, pitlane::kTickQuoteLastPx, 8)) {
            pitlane::tickcol::set_error(err, cap, "feature builder setup failed");
            return false;
        }
        pitlane::TickTensor tensor;
        std::vector<float> scratch(static_cast<std::size_t>(rows.rows));
        if (!pitlane::tickcol_build_features(rows.view(), fb, tensor, scratch.data(), rows.rows)) {
            pitlane::tickcol::set_error(err, cap, "feature build failed");
            return false;
        }
        const int cols = tensor.cols();
        const int64_t total = tensor.rows();
        const int64_t begin = req.limit > 0 && total > static_cast<int64_t>(req.limit)
                                  ? total - static_cast<int64_t>(req.limit)
                                  : 0;
        if (cols <= 0 || cols > pitlane::tickcol::FeatureResult::kMaxCols) {
            pitlane::tickcol::set_error(err, cap, "feature column count unsupported");
            return false;
        }
        out.ncols = cols;
        out.rows = total - begin;
        for (int c = 0; c < cols; ++c) {
            std::snprintf(out.names[c], sizeof out.names[c], "%s", tensor.name(c) ? tensor.name(c) : "");
        }
        out.data.resize(static_cast<std::size_t>(out.rows) * static_cast<std::size_t>(cols));
        const float* src = tensor.data();
        for (int64_t r = begin; r < total; ++r) {
            std::memcpy(out.data.data() + static_cast<std::size_t>(r - begin) * static_cast<std::size_t>(cols),
                        src + static_cast<std::size_t>(r) * static_cast<std::size_t>(cols),
                        static_cast<std::size_t>(cols) * sizeof(float));
        }
        return true;
    }

    bool import_csv(const pitlane::tickcol::ImportRequest& req,
                    pitlane::tickcol::ImportResult& out, char* err, int cap) override {
        out = pitlane::tickcol::ImportResult{};
        if (!req.csv_path || !req.csv_path[0] || !req.market || !req.instrument || !req.freq) {
            pitlane::tickcol::set_error(err, cap, "invalid import request");
            return false;
        }
        char path[512]{};
        if (!pitlane::tickcol_store_path(root_.c_str(), req.market, req.instrument, req.freq, path, sizeof path)) {
            pitlane::tickcol::set_error(err, cap, "invalid partition name or path");
            return false;
        }
        std::ifstream f(req.csv_path);
        if (!f) {
            pitlane::tickcol::set_error(err, cap, "cannot open csv");
            return false;
        }
        std::string header;
        if (!std::getline(f, header)) {
            pitlane::tickcol::set_error(err, cap, "empty csv");
            return false;
        }
        if (header.size() >= 3 && static_cast<unsigned char>(header[0]) == 0xEF &&
            static_cast<unsigned char>(header[1]) == 0xBB && static_cast<unsigned char>(header[2]) == 0xBF) {
            header.erase(0, 3);
        }
        std::vector<std::string> hcols = split_csv_line(header);
        for (std::string& h : hcols) h = lower_trim(h);
        const int i_ts = find_col(hcols, {"exch_us", "ts_us", "ts", "time_us"});
        const int i_local = find_col(hcols, {"local_us"});
        const int i_bid = find_col(hcols, {"bid_px", "bid"});
        const int i_ask = find_col(hcols, {"ask_px", "ask"});
        const int i_last = find_col(hcols, {"last_px", "last"});
        const int i_bqty = find_col(hcols, {"bid_qty", "bid_vol"});
        const int i_aqty = find_col(hcols, {"ask_qty", "ask_vol"});
        const int i_lqty = find_col(hcols, {"last_qty", "last_vol"});
        if (i_ts < 0 || i_bid < 0 || i_ask < 0) {
            pitlane::tickcol::set_error(err, cap, "csv needs time, bid and ask columns");
            return false;
        }
        pitlane::TickFrame frame;
        if (!frame.init(pitlane::tickcol_quote_schema())) {
            pitlane::tickcol::set_error(err, cap, "quote schema init failed");
            return false;
        }
        if (!frame.reserve(1024)) {
            pitlane::tickcol::set_error(err, cap, "frame reserve failed");
            return false;
        }
        std::string line;
        int64_t prev_ts = INT64_MIN;
        constexpr int64_t kMaxRows = 2000000;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> cols = split_csv_line(line);
            auto parse_i64 = [&](int idx, int64_t& v) -> bool {
                if (idx < 0) {
                    v = 0;
                    return true;
                }
                if (idx >= static_cast<int>(cols.size())) return false;
                const char* s = cols[static_cast<std::size_t>(idx)].c_str();
                char* end = nullptr;
                errno = 0;
                const long long x = std::strtoll(s, &end, 10);
                if (end == s || errno == ERANGE) return false;
                while (end && (*end == ' ' || *end == '\t')) ++end;
                if (end && *end) return false;
                v = static_cast<int64_t>(x);
                return true;
            };
            int64_t ts = 0, local = 0, bid = 0, ask = 0, last = 0, bqty = 0, aqty = 0, lqty = 0;
            if (!parse_i64(i_ts, ts) || !parse_i64(i_local, local) || !parse_i64(i_bid, bid) ||
                !parse_i64(i_ask, ask) || !parse_i64(i_last, last) || !parse_i64(i_bqty, bqty) ||
                !parse_i64(i_aqty, aqty) || !parse_i64(i_lqty, lqty)) {
                pitlane::tickcol::set_error(err, cap, "malformed csv row");
                return false;
            }
            if (ts <= 0 || bid <= 0 || ask <= 0 || ask < bid || bqty < 0 || aqty < 0 || lqty < 0) {
                pitlane::tickcol::set_error(err, cap, "invalid quote row");
                return false;
            }
            if (prev_ts != INT64_MIN && ts < prev_ts) {
                pitlane::tickcol::set_error(err, cap, "timestamps must be non-decreasing");
                return false;
            }
            prev_ts = ts;
            if (local <= 0) local = ts;
            if (last <= 0) last = bid + (ask - bid) / 2;
            int64_t row[pitlane::kTickQuoteColumns];
            row[pitlane::kTickQuoteExch] = ts;
            row[pitlane::kTickQuoteLocal] = local;
            row[pitlane::kTickQuoteBidPx] = bid;
            row[pitlane::kTickQuoteAskPx] = ask;
            row[pitlane::kTickQuoteLastPx] = last;
            row[pitlane::kTickQuoteBidQty] = bqty;
            row[pitlane::kTickQuoteAskQty] = aqty;
            row[pitlane::kTickQuoteLastQty] = lqty;
            if (!frame.push_row(row)) {
                pitlane::tickcol::set_error(err, cap, "frame append failed");
                return false;
            }
            if (frame.rows > kMaxRows) {
                pitlane::tickcol::set_error(err, cap, "too many csv rows");
                return false;
            }
        }
        if (frame.rows <= 0) {
            pitlane::tickcol::set_error(err, cap, "csv has no data rows");
            return false;
        }
        if (!mkdir_parent(path)) {
            pitlane::tickcol::set_error(err, cap, "cannot create partition directory");
            return false;
        }
        pitlane::TickStoreOptions opt;
        opt.compression = req.compression == 1 ? pitlane::TickCompression::Zstd : pitlane::TickCompression::None;
        opt.level = req.level > 0 ? req.level : 1;
        opt.append = req.append;
        pitlane::TickStoreWriter writer;
        if (!writer.open(path, frame.schema, opt)) {
            pitlane::tickcol::set_error(err, cap, writer.error());
            return false;
        }
        bool ok = writer.append_rows(frame.view()) && writer.commit();
        out.rows = frame.rows;
        out.bytes = writer.bytes_written();
        out.versions = writer.versions();
        std::snprintf(out.path, sizeof out.path, "%s", path);
        if (!ok) {
            const char* msg = writer.error();
            writer.close();
            if (!req.append) ::unlink(path);
            pitlane::tickcol::set_error(err, cap, msg && msg[0] ? msg : "store write failed");
            return false;
        }
        writer.close();
        return true;
    }

private:
    bool read_frame(const char* market, const char* instrument, const char* freq, uint32_t version, int64_t since,
                    int64_t until, pitlane::TickFrame& out, char* err, int cap) const {
        if (root_.empty()) {
            pitlane::tickcol::set_error(err, cap, "adapter not configured");
            return false;
        }
        char path[512]{};
        if (!pitlane::tickcol_store_path(root_.c_str(), market, instrument, freq, path, sizeof path)) {
            pitlane::tickcol::set_error(err, cap, "invalid partition name or path");
            return false;
        }
        pitlane::TickStoreReader rd;
        if (!rd.open(path)) {
            pitlane::tickcol::set_error(err, cap, rd.error());
            return false;
        }
        if (!rd.read_range(version, since, until, out)) {
            pitlane::tickcol::set_error(err, cap, rd.error());
            return false;
        }
        return true;
    }

    static void schema_text(const pitlane::TickSchema& s, char* out, std::size_t cap) noexcept {
        if (!out || cap == 0) return;
        out[0] = 0;
        std::size_t pos = 0;
        for (uint16_t i = 0; i < s.ncols; ++i) {
            const int w = std::snprintf(out + pos, cap - pos, "%s%s", i ? "," : "", s.cols[i].name);
            if (w <= 0 || static_cast<std::size_t>(w) >= cap - pos) break;
            pos += static_cast<std::size_t>(w);
        }
    }

    static std::string lower_trim(std::string s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.erase(s.begin());
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
        for (char& c : s) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return s;
    }

    static std::vector<std::string> split_csv_line(const std::string& line) {
        std::vector<std::string> out;
        std::string cur;
        for (char c : line) {
            if (c == ',') {
                out.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        out.push_back(cur);
        return out;
    }

    static int find_col(const std::vector<std::string>& cols, std::initializer_list<const char*> names) {
        for (const char* n : names) {
            for (std::size_t i = 0; i < cols.size(); ++i) {
                if (cols[i] == n) return static_cast<int>(i);
            }
        }
        return -1;
    }

    static bool mkdir_parent(const char* path) {
        if (!path || !path[0]) return false;
        std::string dir(path);
        const std::size_t slash = dir.rfind('/');
        if (slash == std::string::npos) return true;
        dir.resize(slash);
        if (dir.empty()) return true;
        std::string cur;
        std::size_t pos = 0;
        if (dir[0] == '/') {
            cur = "/";
            pos = 1;
        }
        while (pos <= dir.size()) {
            const std::size_t next = dir.find('/', pos);
            const std::string part = dir.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
            if (!part.empty()) {
                if (!cur.empty() && cur.back() != '/') cur.push_back('/');
                cur += part;
                if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
            }
            if (next == std::string::npos) break;
            pos = next + 1;
        }
        return true;
    }

    std::string root_;
    std::string work_dir_;
    std::string options_;
};

}  // namespace trading_ops
