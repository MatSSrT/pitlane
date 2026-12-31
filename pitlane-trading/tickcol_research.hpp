#pragma once

// Optional tickcol research bridge for pitlane-trading. It converts the
// gateway-neutral DepthSnap/RawFrame snapshots into the canonical quote row
// consumed by pitlane_tickcol, appends exactly once to the in-memory columnar
// engine, mirrors the rows to the self-describing .tkc store when enabled, and
// exposes bars, quote statistics and AI feature tensors over the live buffer.
// Nothing in the core trading console depends on this header; link pitlane_tickcol
// and include it only for research/replay workloads.

#include "adapters/md_types.hpp"

#include "pitlane/tickcol/engine.hpp"
#include "pitlane/tickcol/ops.hpp"
#include "pitlane/tickcol/store.hpp"
#include "pitlane/tickcol/tensor.hpp"

#include <cstdint>
#include <cstring>

namespace trading_study {

inline bool tickcol_quote_from_depth_snap(const pitlane::DepthSnap& s,
                                     int64_t row[pitlane::kTickQuoteColumns]) noexcept {
    if (!row || s.exch_us <= 0 || s.n_bid == 0 || s.n_ask == 0 || s.n_bid > pitlane::kBookLevels ||
        s.n_ask > pitlane::kBookLevels) {
        return false;
    }
    const pitlane::BookLevel& bid = s.bid[0];
    const pitlane::BookLevel& ask = s.ask[0];
    if (bid.px <= 0 || ask.px <= 0 || bid.qty <= 0 || ask.qty <= 0 || ask.px < bid.px) return false;
    const int64_t local = s.local_us > 0 ? s.local_us : s.exch_us;
    const int64_t last_px = s.last_px > 0 ? s.last_px : bid.px;
    const int64_t last_qty = s.last_qty > 0 ? s.last_qty : 0;
    row[pitlane::kTickQuoteExch] = s.exch_us;
    row[pitlane::kTickQuoteLocal] = local;
    row[pitlane::kTickQuoteBidPx] = bid.px;
    row[pitlane::kTickQuoteAskPx] = ask.px;
    row[pitlane::kTickQuoteLastPx] = last_px;
    row[pitlane::kTickQuoteBidQty] = bid.qty;
    row[pitlane::kTickQuoteAskQty] = ask.qty;
    row[pitlane::kTickQuoteLastQty] = last_qty;
    return true;
}

inline bool tickcol_quote_from_raw_frame(const pitlane::RawFrame& raw, int64_t day_base_us,
                                    int64_t row[pitlane::kTickQuoteColumns]) noexcept {
    if (!row || day_base_us < 0) return false;
    const int64_t tod_us = pitlane::md_time_us(raw.update_time, raw.update_ms);
    if (tod_us <= 0 || day_base_us > INT64_MAX - tod_us) return false;
    const int64_t exch_us = day_base_us + tod_us;
    const int64_t bid_px = pitlane::md_px(raw.bid_px[0]);
    const int64_t ask_px = pitlane::md_px(raw.ask_px[0]);
    const int64_t last_px = pitlane::md_px(raw.last_px);
    const int64_t bid_qty = raw.bid_qty[0] > 0.0 ? static_cast<int64_t>(raw.bid_qty[0]) : 0;
    const int64_t ask_qty = raw.ask_qty[0] > 0.0 ? static_cast<int64_t>(raw.ask_qty[0]) : 0;
    if (bid_px <= 0 || ask_px <= 0 || ask_px < bid_px || bid_qty <= 0 || ask_qty <= 0) return false;
    row[pitlane::kTickQuoteExch] = exch_us;
    row[pitlane::kTickQuoteLocal] = exch_us;
    row[pitlane::kTickQuoteBidPx] = bid_px;
    row[pitlane::kTickQuoteAskPx] = ask_px;
    row[pitlane::kTickQuoteLastPx] = last_px > 0 ? last_px : bid_px;
    row[pitlane::kTickQuoteBidQty] = bid_qty;
    row[pitlane::kTickQuoteAskQty] = ask_qty;
    row[pitlane::kTickQuoteLastQty] = 0;
    return true;
}

class TickResearchPipeline {
public:
    TickResearchPipeline() = default;
    TickResearchPipeline(const TickResearchPipeline&) = delete;
    TickResearchPipeline& operator=(const TickResearchPipeline&) = delete;
    ~TickResearchPipeline() { close_store(); }

    bool init(int64_t capacity) noexcept {
        close_store();
        rows_ = 0;
        rejected_ = 0;
        errors_ = 0;
        last_exch_us_ = 0;
        have_last_ = false;
        return engine_.init(pitlane::tickcol_quote_schema(), capacity);
    }

    bool open_store(const char* path, bool append = false,
                    pitlane::TickCompression compression = pitlane::TickCompression::Zstd,
                    int level = 1) noexcept {
        if (!path || !path[0]) {
            ++errors_;
            return false;
        }
        pitlane::TickStoreOptions opt;
        opt.compression = compression;
        opt.level = level;
        opt.append = append;
        if (!store_.open(path, engine_.schema(), opt)) {
            ++errors_;
            return false;
        }
        store_open_ = true;
        return true;
    }

    bool commit_store() noexcept {
        if (!store_open_ || !store_.commit()) {
            ++errors_;
            return false;
        }
        return true;
    }

    void close_store() noexcept {
        if (store_open_) store_.close();
        store_open_ = false;
    }

    bool ingest_depth(const pitlane::DepthSnap& s) noexcept {
        int64_t row[pitlane::kTickQuoteColumns];
        if (!tickcol_quote_from_depth_snap(s, row)) {
            ++rejected_;
            return false;
        }
        return append_row(row);
    }

    bool ingest_raw(const pitlane::RawFrame& raw, int64_t day_base_us) noexcept {
        int64_t row[pitlane::kTickQuoteColumns];
        if (!tickcol_quote_from_raw_frame(raw, day_base_us, row)) {
            ++rejected_;
            return false;
        }
        return append_row(row);
    }

    bool append_row(const int64_t row[pitlane::kTickQuoteColumns]) noexcept {
        if (!row) {
            ++errors_;
            return false;
        }
        if (have_last_ && row[pitlane::kTickQuoteExch] < last_exch_us_) {
            ++errors_;
            return false;
        }
        if (engine_.published() >= engine_.capacity()) {
            ++errors_;
            return false;
        }
        if (store_open_ && !store_.append_row(row)) {
            ++errors_;
            return false;
        }
        if (!engine_.append_row(row)) {
            ++errors_;
            return false;
        }
        last_exch_us_ = row[pitlane::kTickQuoteExch];
        have_last_ = true;
        ++rows_;
        return true;
    }

    bool build_bars(const pitlane::TickBarConfig& cfg, int64_t since, int64_t until,
                    pitlane::TickFrame& out) const noexcept {
        return pitlane::tickcol_bars(engine_.view(), cfg, since, until, out);
    }

    bool build_quote_stats(const pitlane::TickQuoteStatsCfg& cfg, pitlane::TickFrame& out) const noexcept {
        return pitlane::tickcol_quote_stats(engine_.view(), cfg, out);
    }

    bool build_features(const pitlane::TickFeatureBuilder& fb, pitlane::TickTensor& out,
                        float* scratch = nullptr, int64_t scratch_rows = 0) const noexcept {
        return pitlane::tickcol_build_features(engine_.view(), fb, out, scratch, scratch_rows);
    }

    const pitlane::TickEngine& engine() const noexcept { return engine_; }
    uint64_t rows() const noexcept { return rows_; }
    uint64_t rejected() const noexcept { return rejected_; }
    uint64_t errors() const noexcept { return errors_; }
    bool store_open() const noexcept { return store_open_; }
    int64_t first_exch_us() const noexcept {
        const pitlane::TickFrameView v = engine_.view();
        return v.rows > 0 ? v.cols[pitlane::kTickQuoteExch][0] : 0;
    }
    int64_t last_exch_us() const noexcept { return engine_.view().rows > 0 ? last_exch_us_ : 0; }

private:
    pitlane::TickEngine engine_{};
    pitlane::TickStoreWriter store_{};
    uint64_t rows_{0};
    uint64_t rejected_{0};
    uint64_t errors_{0};
    int64_t last_exch_us_{0};
    bool have_last_{false};
    bool store_open_{false};
};

} // namespace trading_study
