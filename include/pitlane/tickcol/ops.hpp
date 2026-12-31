#pragma once

// Columnar quant operators: time-range bounds, OHLCV bar aggregation, SMA/EMA
// technical indicators, and quote touch statistics. Every operator reads a
// TickFrameView in place and writes native aligned columns; no row marshalling or
// intermediate serialization happens between the storage and compute layers.

#include "pitlane/tickcol/columnar.hpp"

#include "pitlane/util/ema.hpp"
#include "pitlane/util/hint.hpp"

#include <cstdint>
#include <limits>

namespace pitlane {

PITLANE_INLINE bool tickcol_add_i64(int64_t a, int64_t b, int64_t& out) noexcept {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return false;
    out = a + b;
    return true;
}

PITLANE_INLINE bool tickcol_sub_i64(int64_t a, int64_t b, int64_t& out) noexcept {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return false;
    out = a - b;
    return true;
}

PITLANE_INLINE bool tickcol_mul_i64(int64_t a, int64_t b, int64_t& out) noexcept {
    if (a == 0 || b == 0) {
        out = 0;
        return true;
    }
    if (a == -1 && b == INT64_MIN) return false;
    if (b == -1 && a == INT64_MIN) return false;
    const int64_t p = a * b;
    if (p / b != a) return false;
    out = p;
    return true;
}

// [since, until] inclusive on a sorted timestamp column. Returns false on
// invalid arguments; an empty result has begin == end.
PITLANE_INLINE bool tickcol_slice_bounds(const TickFrameView& v, int time_col, int64_t since, int64_t until, int64_t& begin,
                                    int64_t& end) noexcept {
    begin = 0;
    end = 0;
    if (!v.valid() || time_col < 0 || time_col >= v.schema->ncols || until < since) return false;
    const int64_t* ts = v.cols[time_col];
    int64_t lo = 0;
    int64_t hi = v.rows;
    while (lo < hi) {
        const int64_t mid = lo + (hi - lo) / 2;
        if (ts[mid] < since)
            lo = mid + 1;
        else
            hi = mid;
    }
    begin = lo;
    hi = v.rows;
    while (lo < hi) {
        const int64_t mid = lo + (hi - lo) / 2;
        if (ts[mid] <= until)
            lo = mid + 1;
        else
            hi = mid;
    }
    end = lo;
    return true;
}

struct TickBarConfig {
    int time_col{0};
    int price_col{4};
    int qty_col{7};
    int64_t span_us{1000000};
};

PITLANE_INLINE bool tickcol_bars(const TickFrameView& v, const TickBarConfig& cfg, int64_t since, int64_t until,
                            TickFrame& out) noexcept {
    if (!v.valid() || cfg.span_us <= 0 || cfg.time_col < 0 || cfg.time_col >= v.schema->ncols || cfg.price_col < 0 ||
        cfg.price_col >= v.schema->ncols || cfg.qty_col < 0 || cfg.qty_col >= v.schema->ncols) {
        return false;
    }
    int64_t begin = 0;
    int64_t end = 0;
    if (!tickcol_slice_bounds(v, cfg.time_col, since, until, begin, end)) return false;
    const TickSchema bs = tickcol_bar_schema();
    if (!out.init(bs)) return false;
    const int64_t* ts = v.cols[cfg.time_col];
    const int64_t* px = v.cols[cfg.price_col];
    const int64_t* qty = v.cols[cfg.qty_col];
    int64_t cur_start = 0;
    int64_t row[7] = {0, 0, 0, 0, 0, 0, 0};
    bool open = false;
    int64_t nbars = 0;
    for (int64_t i = begin; i < end; ++i) {
        const int64_t t = ts[i];
        const int64_t p = px[i];
        const int64_t q = qty[i];
        if (t < 0 || p <= 0 || q < 0) continue;
        const int64_t bucket = t - t % cfg.span_us;
        int64_t amt = 0;
        if (!tickcol_mul_i64(p, q, amt)) return false;
        if (!open || bucket != cur_start) {
            if (open) {
                if (!out.push_row(row)) return false;
                ++nbars;
            }
            if (bucket < cur_start) return false;
            cur_start = bucket;
            row[0] = bucket;
            row[1] = p;
            row[2] = p;
            row[3] = p;
            row[4] = p;
            row[5] = q;
            row[6] = amt;
            open = true;
        } else {
            if (p > row[2]) row[2] = p;
            if (p < row[3]) row[3] = p;
            row[4] = p;
            int64_t nv = 0;
            int64_t na = 0;
            if (!tickcol_add_i64(row[5], q, nv) || !tickcol_add_i64(row[6], amt, na)) return false;
            row[5] = nv;
            row[6] = na;
        }
    }
    if (open) {
        if (!out.push_row(row)) return false;
        ++nbars;
    }
    (void)nbars;
    return true;
}

// Column vector with one output column, leading rows before `period - 1` are 0.
// SMA uses integer truncation toward zero; EMA uses the Q16 integer EMA.
PITLANE_INLINE bool tickcol_sma(const TickFrameView& v, int col, int period, TickFrame& out, const char* name = "sma") noexcept {
    if (!v.valid() || period <= 0 || col < 0 || col >= v.schema->ncols) return false;
    TickSchema s;
    if (!s.add(name ? name : "sma")) return false;
    if (!out.init(s)) return false;
    if (!out.reserve(v.rows)) return false;
    const int64_t* x = v.cols[col];
    int64_t sum = 0;
    int64_t val = 0;
    for (int64_t i = 0; i < v.rows; ++i) {
        int64_t next = 0;
        if (!tickcol_add_i64(sum, x[i], next)) return false;
        sum = next;
        if (i >= period) {
            if (!tickcol_sub_i64(sum, x[i - period], next)) return false;
            sum = next;
        }
        val = i >= period - 1 ? sum / period : 0;
        if (!out.push_row(&val)) return false;
    }
    return true;
}

PITLANE_INLINE bool tickcol_ema(const TickFrameView& v, int col, int period, TickFrame& out, const char* name = "ema") noexcept {
    if (!v.valid() || period == 0 || col < 0 || col >= v.schema->ncols) return false;
    TickSchema s;
    if (!s.add(name ? name : "ema")) return false;
    if (!out.init(s)) return false;
    if (!out.reserve(v.rows)) return false;
    if (v.rows == 0) return true;
    const int64_t* x = v.cols[col];
    IntEma e{};
    if (!ema_open(e, static_cast<unsigned>(period), x[0])) return false;
    if (!out.push_row(&e.v)) return false;
    for (int64_t i = 1; i < v.rows; ++i) {
        if (!ema_push(e, x[i])) return false;
        if (!out.push_row(&e.v)) return false;
    }
    return true;
}

PITLANE_INLINE int64_t tickcol_imbalance_ppm(int64_t bid_qty, int64_t ask_qty) noexcept {
    int64_t total = 0;
    if (!tickcol_add_i64(bid_qty, ask_qty, total) || total <= 0) return 0;
    if (total <= INT64_MAX / 1000000) return (bid_qty * 1000000 + total / 2) / total;
    const int64_t whole = bid_qty / total;
    int64_t rest = bid_qty % total;
    int64_t ppm = whole * 1000000;
    if (total <= INT64_MAX / 10) {
        for (int i = 0; i < 6; ++i) {
            rest *= 10;
            ppm = ppm * 10 + rest / total;
            rest %= total;
        }
        if (rest * 2 >= total) ++ppm;
    } else {
        ppm = bid_qty >= total ? 1000000 : 0;
    }
    return ppm;
}

struct TickQuoteStatsCfg {
    int bid_px_col{kTickQuoteBidPx};
    int ask_px_col{kTickQuoteAskPx};
    int bid_qty_col{kTickQuoteBidQty};
    int ask_qty_col{kTickQuoteAskQty};
};

// Derives spread, mid_x2 and top-of-book imbalance from quote columns in one
// pass. Fails closed on non-positive prices or negative quantities.
PITLANE_INLINE bool tickcol_quote_stats(const TickFrameView& v, const TickQuoteStatsCfg& cfg, TickFrame& out) noexcept {
    if (!v.valid()) return false;
    const int ci[4] = {cfg.bid_px_col, cfg.ask_px_col, cfg.bid_qty_col, cfg.ask_qty_col};
    for (int k = 0; k < 4; ++k) {
        if (ci[k] < 0 || ci[k] >= v.schema->ncols) return false;
    }
    if (!out.init(tickcol_quote_stat_schema())) return false;
    if (!out.reserve(v.rows)) return false;
    const int64_t* bid = v.cols[cfg.bid_px_col];
    const int64_t* ask = v.cols[cfg.ask_px_col];
    const int64_t* bq = v.cols[cfg.bid_qty_col];
    const int64_t* aq = v.cols[cfg.ask_qty_col];
    for (int64_t i = 0; i < v.rows; ++i) {
        if (bid[i] <= 0 || ask[i] <= 0 || bq[i] < 0 || aq[i] < 0) return false;
        int64_t spread = 0;
        int64_t mid_x2 = 0;
        if (!tickcol_sub_i64(ask[i], bid[i], spread) || !tickcol_add_i64(bid[i], ask[i], mid_x2)) return false;
        int64_t row[3] = {spread, mid_x2, tickcol_imbalance_ppm(bq[i], aq[i])};
        if (!out.push_row(row)) return false;
    }
    return true;
}

} // namespace pitlane
