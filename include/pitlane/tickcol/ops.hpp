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
#if defined(__GNUC__) || defined(__clang__)
    int64_t r = 0;
    if (__builtin_add_overflow(a, b, &r)) return false;
    out = r;
    return true;
#else
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return false;
    out = a + b;
    return true;
#endif
}

PITLANE_INLINE bool tickcol_sub_i64(int64_t a, int64_t b, int64_t& out) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    int64_t r = 0;
    if (__builtin_sub_overflow(a, b, &r)) return false;
    out = r;
    return true;
#else
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return false;
    out = a - b;
    return true;
#endif
}

// Fast exact division by a positive divisor fixed for the whole call. The
// divisor is split once into a shift or a 64-bit reciprocal so per-row integer
// divisions become multiply-high plus shift. Results match / and % for every
// 64-bit input, including negative values truncating toward zero.
struct TickFastDiv {
    uint64_t d{1};
    uint64_t m{0};
    uint8_t l{0};
    uint8_t kind{0};  // 0: d == 1, 1: power of two, 2: reciprocal, 3: fallback

    void init(uint64_t divisor) noexcept {
        d = divisor ? divisor : 1;
        if (d == 1) {
            kind = 0;
            return;
        }
        if ((d & (d - 1)) == 0) {
            kind = 1;
            l = static_cast<uint8_t>(63 - __builtin_clzll(d));
            return;
        }
        if (d > (1ull << 63)) {
            kind = 3;
            return;
        }
        kind = 2;
        l = static_cast<uint8_t>(64 - __builtin_clzll(d - 1));
#if defined(__SIZEOF_INT128__)
        __extension__ using U128 = unsigned __int128;
        const U128 num = static_cast<U128>(1) << (64u + l);
        m = static_cast<uint64_t>(num / d - (static_cast<U128>(1) << 64) + 1u);
#else
        kind = 3;
#endif
    }

    PITLANE_INLINE uint64_t div(uint64_t n) const noexcept {
        if (kind == 0) return n;
        if (kind == 1) return n >> l;
#if defined(__SIZEOF_INT128__)
        if (kind == 2) {
            __extension__ using U128 = unsigned __int128;
            const uint64_t hi = static_cast<uint64_t>((static_cast<U128>(n) * m) >> 64);
            return static_cast<uint64_t>((static_cast<U128>(hi) + n) >> l);
        }
#endif
        return n / d;
    }

    PITLANE_INLINE int64_t sdiv(int64_t n) const noexcept {
        if (d == 1) return n;
        if (n >= 0) return static_cast<int64_t>(div(static_cast<uint64_t>(n)));
        const uint64_t mag = 0ull - static_cast<uint64_t>(n);
        return -static_cast<int64_t>(div(mag));
    }
};

PITLANE_INLINE bool tickcol_mul_i64(int64_t a, int64_t b, int64_t& out) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    int64_t r = 0;
    if (__builtin_mul_overflow(a, b, &r)) return false;
    out = r;
    return true;
#else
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
#endif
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
    if (v.rows > 0 && ts[0] >= since) {
        lo = 0;
    } else {
        int64_t hi = v.rows;
        while (lo < hi) {
            const int64_t mid = lo + (hi - lo) / 2;
            if (ts[mid] < since)
                lo = mid + 1;
            else
                hi = mid;
        }
    }
    begin = lo;
    if (v.rows > 0 && ts[v.rows - 1] <= until) {
        end = v.rows;
        return true;
    }
    int64_t hi = v.rows;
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
    static const TickSchema bs = tickcol_bar_schema();
    if (!out.init(bs)) return false;
    const int64_t max_bars = end > begin ? end - begin : 0;
    int64_t cap = max_bars < 1024 ? max_bars : 1024;
    if (cap > 0 && !out.reserve(cap)) return false;
    int64_t* o_start = out.cols[0].data();
    int64_t* o_open = out.cols[1].data();
    int64_t* o_high = out.cols[2].data();
    int64_t* o_low = out.cols[3].data();
    int64_t* o_close = out.cols[4].data();
    int64_t* o_vol = out.cols[5].data();
    int64_t* o_amt = out.cols[6].data();
    const int64_t* ts = v.cols[cfg.time_col];
    const int64_t* px = v.cols[cfg.price_col];
    const int64_t* qty = v.cols[cfg.qty_col];
    const int64_t span = cfg.span_us;
    int64_t cur_start = 0;
    int64_t b_open = 0;
    int64_t b_high = 0;
    int64_t b_low = 0;
    int64_t b_close = 0;
    int64_t b_vol = 0;
    int64_t b_amt = 0;
    bool open = false;
    int64_t nbars = 0;
    auto grow = [&]() noexcept -> bool {
        if (cap >= max_bars) return false;
        cap = cap * 2 < max_bars ? cap * 2 : max_bars;
        if (!out.reserve(cap)) return false;
        o_start = out.cols[0].data();
        o_open = out.cols[1].data();
        o_high = out.cols[2].data();
        o_low = out.cols[3].data();
        o_close = out.cols[4].data();
        o_vol = out.cols[5].data();
        o_amt = out.cols[6].data();
        return true;
    };
    for (int64_t i = begin; i < end; ++i) {
        const int64_t t = ts[i];
        const int64_t p = px[i];
        const int64_t q = qty[i];
        if (t < 0 || p <= 0 || q < 0) continue;
        int64_t amt = 0;
        if (!tickcol_mul_i64(p, q, amt)) return false;
        // Timestamps are non-decreasing within a bar: a row still inside the
        // open bucket skips the modulo entirely.
        int64_t bucket = cur_start;
        if (!(open && t >= cur_start && t - cur_start < span)) {
            bucket = t - t % span;
        }
        if (!open || bucket != cur_start) {
            if (open) {
                if (nbars >= cap && !grow()) return false;
                o_start[nbars] = cur_start;
                o_open[nbars] = b_open;
                o_high[nbars] = b_high;
                o_low[nbars] = b_low;
                o_close[nbars] = b_close;
                o_vol[nbars] = b_vol;
                o_amt[nbars] = b_amt;
                ++nbars;
            }
            if (bucket < cur_start) return false;
            cur_start = bucket;
            b_open = p;
            b_high = p;
            b_low = p;
            b_close = p;
            b_vol = q;
            b_amt = amt;
            open = true;
        } else {
            if (p > b_high) b_high = p;
            if (p < b_low) b_low = p;
            b_close = p;
            int64_t nv = 0;
            int64_t na = 0;
            if (!tickcol_add_i64(b_vol, q, nv) || !tickcol_add_i64(b_amt, amt, na)) return false;
            b_vol = nv;
            b_amt = na;
        }
    }
    if (open) {
        if (nbars >= cap && !grow()) return false;
        o_start[nbars] = cur_start;
        o_open[nbars] = b_open;
        o_high[nbars] = b_high;
        o_low[nbars] = b_low;
        o_close[nbars] = b_close;
        o_vol[nbars] = b_vol;
        o_amt[nbars] = b_amt;
        ++nbars;
    }
    for (uint16_t c = 0; c < bs.ncols; ++c) out.cols[c].set_size(nbars);
    out.rows = nbars;
    return true;
}

// Column vector with one output column, leading rows before `period - 1` are 0.
// SMA uses integer truncation toward zero; EMA uses the Q16 integer EMA.
PITLANE_INLINE bool tickcol_sma(const TickFrameView& v, int col, int period, TickFrame& out, const char* name = "sma") noexcept {
    if (!v.valid() || period <= 0 || col < 0 || col >= v.schema->ncols) return false;
    static const TickSchema default_schema = []() noexcept {
        TickSchema s;
        (void)s.add("sma");
        return s;
    }();
    TickSchema custom;
    const char* nm = name ? name : "sma";
    const bool is_default = std::strcmp(nm, "sma") == 0;
    if (!is_default && !custom.add(nm)) return false;
    if (!out.init(is_default ? default_schema : custom)) return false;
    if (!out.reserve(v.rows)) return false;
    const int64_t* x = v.cols[col];
    const int64_t n = v.rows;
    int64_t* dst = out.cols[0].data();
    TickFastDiv fd;
    fd.init(static_cast<uint64_t>(period));
    int64_t sum = 0;
    for (int64_t i = 0; i < n; ++i) {
        int64_t next = 0;
        if (!tickcol_add_i64(sum, x[i], next)) return false;
        sum = next;
        if (i >= period) {
            if (!tickcol_sub_i64(sum, x[i - period], next)) return false;
            sum = next;
        }
        dst[i] = i >= period - 1 ? fd.sdiv(sum) : 0;
    }
    out.cols[0].set_size(n);
    out.rows = n;
    return true;
}

PITLANE_INLINE bool tickcol_ema(const TickFrameView& v, int col, int period, TickFrame& out, const char* name = "ema") noexcept {
    if (!v.valid() || period == 0 || col < 0 || col >= v.schema->ncols) return false;
    static const TickSchema default_schema = []() noexcept {
        TickSchema s;
        (void)s.add("ema");
        return s;
    }();
    TickSchema custom;
    const char* nm = name ? name : "ema";
    const bool is_default = std::strcmp(nm, "ema") == 0;
    if (!is_default && !custom.add(nm)) return false;
    if (!out.init(is_default ? default_schema : custom)) return false;
    if (!out.reserve(v.rows)) return false;
    if (v.rows == 0) return true;
    const int64_t* x = v.cols[col];
    int64_t* dst = out.cols[0].data();
    IntEma e{};
    if (!ema_open(e, static_cast<unsigned>(period), x[0])) return false;
    dst[0] = e.v;
    for (int64_t i = 1; i < v.rows; ++i) {
        if (!ema_push(e, x[i])) return false;
        dst[i] = e.v;
    }
    out.cols[0].set_size(v.rows);
    out.rows = v.rows;
    return true;
}

PITLANE_INLINE int64_t tickcol_imbalance_ppm(int64_t bid_qty, int64_t ask_qty) noexcept {
    int64_t total = 0;
    if (!tickcol_add_i64(bid_qty, ask_qty, total) || total <= 0) return 0;
    if (total <= INT64_MAX / 1000000) {
        const int64_t num = bid_qty * 1000000 + total / 2;
        // The quotient is at most 1,000,000, so a double estimate is within
        // one unit; one exact product check restores the integer result.
        int64_t q = static_cast<int64_t>(static_cast<double>(num) / static_cast<double>(total));
        const int64_t prod = q * total;
        if (prod > num)
            --q;
        else if (num - prod >= total)
            ++q;
        return q;
    }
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
    static const TickSchema qs_schema = tickcol_quote_stat_schema();
    if (!out.init(qs_schema)) return false;
    if (!out.reserve(v.rows)) return false;
    const int64_t* bid = v.cols[cfg.bid_px_col];
    const int64_t* ask = v.cols[cfg.ask_px_col];
    const int64_t* bq = v.cols[cfg.bid_qty_col];
    const int64_t* aq = v.cols[cfg.ask_qty_col];
    int64_t* o_spread = out.cols[0].data();
    int64_t* o_mid = out.cols[1].data();
    int64_t* o_imb = out.cols[2].data();
    for (int64_t i = 0; i < v.rows; ++i) {
        if (bid[i] <= 0 || ask[i] <= 0 || bq[i] < 0 || aq[i] < 0) return false;
        int64_t spread = 0;
        int64_t mid_x2 = 0;
        if (!tickcol_sub_i64(ask[i], bid[i], spread) || !tickcol_add_i64(bid[i], ask[i], mid_x2)) return false;
        o_spread[i] = spread;
        o_mid[i] = mid_x2;
        o_imb[i] = tickcol_imbalance_ppm(bq[i], aq[i]);
    }
    for (uint16_t c = 0; c < out.schema.ncols; ++c) out.cols[c].set_size(v.rows);
    out.rows = v.rows;
    return true;
}

} // namespace pitlane
