#pragma once

// Deterministic market-by-order event profile for replay benchmarks.
//
// Real exchange MBO streams are not uniform random messages: adds surround the
// touch with geometrically decaying depth, cancels cluster near the touch and
// on recent orders, modifies split into queue-preserving quantity decreases and
// repricing/quantity increases, trades consume resting queue priority, and
// arrivals alternate between bursty and quiet periods. This header emits a
// fixed, versioned stream with one seed so every benchmark run replays the
// exact same events. A native MboTape captured from an exchange can replace it
// in the benchmark harness; this generator keeps CI and baseline runs
// repeatable when no licensed exchange capture is available.

#include "pitlane/book/orderbook.hpp"

#include <cstdint>
#include <vector>

namespace pitlane {

struct ReplayProfile {
    static constexpr const char* kName = "equity_mbo_v1";
    static constexpr uint64_t kDefaultSeed = 0x7069746c616e6531ull; // "pitlane1"
    static constexpr int64_t kMicrosPerSecond = 1000000;

    uint64_t seed{kDefaultSeed};
    int events{100000};
    int tick{1};
    int base_px{10000};
    int max_live{1800};
    // Fixed event mix, integer percentages summing to 100.
    int add_pct{42};
    int cancel_pct{33};
    int modify_pct{12};
    int trade_pct{13};
    int trade_full_pct{60};
    // Arrival profile: burst, normal, quiet fraction and microsecond ranges.
    int burst_pct{25};
    int quiet_pct{5};
    int burst_min_us{5};
    int burst_max_us{60};
    int quiet_min_us{300};
    int quiet_max_us{2500};
    int normal_min_us{80};
    int normal_max_us{400};
    int64_t start_ts_us{1700000000000000ll};
};

struct ReplaySummary {
    uint64_t events{0};
    uint64_t add{0};
    uint64_t cancel{0};
    uint64_t modify{0};
    uint64_t trade{0};
    uint64_t add_bid{0};
    uint64_t add_ask{0};
    uint64_t trade_full{0};
    uint64_t trade_partial{0};
    uint64_t burst_gaps{0};
    uint64_t quiet_gaps{0};
    int64_t first_ts_us{0};
    int64_t last_ts_us{0};
    int64_t duration_us{0};
    int64_t min_px{0};
    int64_t max_px{0};
    int64_t max_spread_ticks{0};
    int32_t final_live{0};
    uint32_t final_bid_levels{0};
    uint32_t final_ask_levels{0};
    uint64_t stream_checksum{0};
    uint64_t final_state_checksum{0};
};

struct ReplayRng {
    uint64_t s{0};
    explicit ReplayRng(uint64_t seed) noexcept : s(seed ? seed : 0x9e3779b97f4a7c15ull) {}
    uint64_t next() noexcept {
        uint64_t z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    uint32_t below(uint32_t n) noexcept { return n ? static_cast<uint32_t>(next() % n) : 0u; }
    int64_t between(int64_t lo, int64_t hi) noexcept {
        if (hi <= lo) return lo;
        const uint64_t span = static_cast<uint64_t>(hi - lo) + 1ull;
        return lo + static_cast<int64_t>(next() % span);
    }
};

inline uint64_t replay_hash_u64(uint64_t h, uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ull;
    return h;
}

inline uint64_t replay_stream_checksum(const std::vector<BookEvent>& events) noexcept {
    uint64_t h = 1469598103934665603ull;
    for (const BookEvent& e : events) {
        h = replay_hash_u64(h, e.id);
        h = replay_hash_u64(h, static_cast<uint64_t>(e.px));
        h = replay_hash_u64(h, static_cast<uint64_t>(e.qty));
        h = replay_hash_u64(h, static_cast<uint64_t>(e.ts_us));
        h = replay_hash_u64(h, static_cast<uint64_t>(e.side));
        h = replay_hash_u64(h, static_cast<uint64_t>(e.act));
    }
    return h;
}

inline uint64_t replay_state_checksum(const OrderBook<>& book) noexcept {
    BookSnapRow rows[2048];
    const int n = book.snapshot(rows, 2048);
    uint64_t h = 1469598103934665603ull;
    if (n < 0) return 0;
    h = replay_hash_u64(h, static_cast<uint64_t>(n));
    for (int i = 0; i < n; ++i) {
        h = replay_hash_u64(h, rows[i].id);
        h = replay_hash_u64(h, static_cast<uint64_t>(rows[i].px));
        h = replay_hash_u64(h, static_cast<uint64_t>(rows[i].qty));
        h = replay_hash_u64(h, static_cast<uint64_t>(rows[i].side));
    }
    return h;
}

inline bool replay_profile_valid(const ReplayProfile& p) noexcept {
    if (p.events <= 0 || p.tick <= 0 || p.base_px <= p.tick * 4 || p.max_live < 64 || p.max_live > 2000) return false;
    if (p.add_pct < 0 || p.cancel_pct < 0 || p.modify_pct < 0 || p.trade_pct < 0) return false;
    if (p.add_pct + p.cancel_pct + p.modify_pct + p.trade_pct != 100) return false;
    if (p.trade_full_pct < 0 || p.trade_full_pct > 100) return false;
    if (p.burst_pct < 0 || p.quiet_pct < 0 || p.burst_pct + p.quiet_pct > 100) return false;
    if (p.burst_min_us <= 0 || p.burst_max_us < p.burst_min_us) return false;
    if (p.normal_min_us <= 0 || p.normal_max_us < p.normal_min_us) return false;
    if (p.quiet_min_us <= 0 || p.quiet_max_us < p.quiet_min_us) return false;
    return true;
}

inline int64_t replay_next_gap_us(ReplayProfile const& p, ReplayRng& rng, bool& burst, bool& quiet) noexcept {
    const uint32_t r = rng.below(100);
    burst = false;
    quiet = false;
    if (r < static_cast<uint32_t>(p.burst_pct)) {
        burst = true;
        return rng.between(p.burst_min_us, p.burst_max_us);
    }
    if (r >= static_cast<uint32_t>(100 - p.quiet_pct)) {
        quiet = true;
        return rng.between(p.quiet_min_us, p.quiet_max_us);
    }
    return rng.between(p.normal_min_us, p.normal_max_us);
}

// Generates the fixed profile into `out`. The same profile and seed produce the
// same events and checksums across runs and machines. The shadow book validates
// every message and guarantees the stream starts and stays non-crossed.
inline bool replay_generate(const ReplayProfile& p, std::vector<BookEvent>& out, ReplaySummary& sum) noexcept {
    out.clear();
    sum = ReplaySummary{};
    if (!replay_profile_valid(p)) return false;
    out.reserve(static_cast<std::size_t>(p.events));

    OrderBook<> shadow;
    if (!shadow.set_tick(p.tick)) return false;

    struct Live {
        uint64_t id{0};
        int64_t px{0};
        int64_t qty{0};
        uint32_t pos{0};
        uint8_t side{0};
        uint8_t active{0};
    };
    std::vector<Live> orders;
    std::vector<uint32_t> active;
    orders.reserve(static_cast<std::size_t>(p.events) / 2 + 64);
    active.reserve(static_cast<std::size_t>(p.max_live) + 64);

    auto add_active = [&](uint32_t idx) noexcept {
        orders[idx].pos = static_cast<uint32_t>(active.size());
        orders[idx].active = 1;
        active.push_back(idx);
    };
    auto remove_active = [&](uint32_t idx) noexcept {
        Live& o = orders[idx];
        if (!o.active) return;
        const uint32_t pos = o.pos;
        const uint32_t last = active.back();
        active[pos] = last;
        orders[last].pos = pos;
        active.pop_back();
        o.active = 0;
    };
    auto pick_qty = [&](ReplayRng& rng, int64_t scale) noexcept -> int64_t {
        const uint32_t r = rng.below(100);
        int64_t units = 0;
        if (r < 35) {
            units = rng.between(1, 5);
        } else if (r < 65) {
            units = rng.between(5, 15);
        } else if (r < 88) {
            units = rng.between(15, 49);
        } else {
            units = rng.between(50, 200);
        }
        int64_t qty = units * 100;
        if (scale > 1) qty = (qty + scale - 1) / scale * scale;
        return qty > 0 ? qty : 100;
    };
    auto pick_live = [&](ReplayRng& rng, bool near_touch, int64_t anchor, uint8_t side_filter) noexcept -> int32_t {
        if (active.empty()) return -1;
        if (!near_touch || active.size() <= 1) {
            const uint32_t idx = active[rng.below(static_cast<uint32_t>(active.size()))];
            if (side_filter == 0 || orders[idx].side == side_filter) return static_cast<int32_t>(idx);
        }
        int64_t bp = 0, bq = 0, ap = 0, aq = 0;
        (void)shadow.top(&bp, &bq, &ap, &aq);
        uint32_t samples = static_cast<uint32_t>(active.size());
        if (samples > 8) samples = 8;
        int32_t best_idx = -1;
        int64_t best_dist = INT64_MAX;
        for (uint32_t i = 0; i < samples; ++i) {
            const uint32_t idx = active[rng.below(static_cast<uint32_t>(active.size()))];
            const Live& o = orders[idx];
            if (side_filter != 0 && o.side != side_filter) continue;
            int64_t dist = 0;
            if (o.side == 1) {
                const int64_t ref = bp > 0 ? bp : anchor - p.tick;
                dist = ref - o.px;
            } else {
                const int64_t ref = ap > 0 ? ap : anchor + p.tick;
                dist = o.px - ref;
            }
            if (dist < 0) dist = -dist;
            if (dist < best_dist || (dist == best_dist && (best_idx < 0 || idx < static_cast<uint32_t>(best_idx)))) {
                best_dist = dist;
                best_idx = static_cast<int32_t>(idx);
            }
        }
        if (best_idx < 0) {
            const uint32_t idx = active[rng.below(static_cast<uint32_t>(active.size()))];
            if (side_filter == 0 || orders[idx].side == side_filter) best_idx = static_cast<int32_t>(idx);
        }
        return best_idx;
    };

    ReplayRng rng(p.seed);
    ReplayRng gap_rng(p.seed ^ 0x9e3779b97f4a7c15ull);
    int64_t ts_us = p.start_ts_us;
    int64_t anchor = p.base_px;
    uint64_t next_id = 1;
    uint64_t stream_h = 1469598103934665603ull;
    bool first = true;
    uint64_t produced = 0;
    int failed_attempts = 0;

    while (produced < static_cast<uint64_t>(p.events)) {
        // Slow price discovery around the anchor: small ±1 tick steps with a
        // mean-reverting band, so the stream is not a frozen single price.
        if (rng.below(100) < 8) {
            int dir = rng.below(2) == 0 ? 1 : -1;
            const int64_t band = 120ll * p.tick;
            if (anchor + dir * p.tick > p.base_px + band || anchor + dir * p.tick < p.base_px - band) dir = -dir;
            anchor += dir * p.tick;
        }
        bool burst = false, quiet = false;
        const int64_t gap = replay_next_gap_us(p, gap_rng, burst, quiet);
        ts_us += gap;
        if (burst) ++sum.burst_gaps;
        if (quiet) ++sum.quiet_gaps;

        uint32_t roll = rng.below(100);
        uint8_t act = static_cast<uint8_t>(BookAct::Add);
        if (roll < static_cast<uint32_t>(p.add_pct)) {
            act = static_cast<uint8_t>(BookAct::Add);
        } else if (roll < static_cast<uint32_t>(p.add_pct + p.cancel_pct)) {
            act = static_cast<uint8_t>(BookAct::Cancel);
        } else if (roll < static_cast<uint32_t>(p.add_pct + p.cancel_pct + p.modify_pct)) {
            act = static_cast<uint8_t>(BookAct::Modify);
        } else {
            act = static_cast<uint8_t>(BookAct::Trade);
        }

        if (active.empty() && act != static_cast<uint8_t>(BookAct::Add)) act = static_cast<uint8_t>(BookAct::Add);
        if (act == static_cast<uint8_t>(BookAct::Add) && static_cast<int>(active.size()) >= p.max_live &&
            !active.empty()) {
            act = static_cast<uint8_t>(BookAct::Cancel);
        }

        bool ok = false;
        BookEvent e{};
        e.ts_us = ts_us;
        int32_t pick = -1;

        if (act == static_cast<uint8_t>(BookAct::Add)) {
            const uint8_t side = rng.below(2) == 0 ? 1 : 2;
            int off = 0;
            while (off < 64 && rng.below(100) < 55) ++off;
            int64_t px = side == 1 ? anchor - static_cast<int64_t>(off) * p.tick
                                   : anchor + static_cast<int64_t>(off + 1) * p.tick;
            int64_t bp = 0, bq = 0, ap = 0, aq = 0;
            (void)shadow.top(&bp, &bq, &ap, &aq);
            if (side == 1 && ap > 0 && px >= ap) px = ap - p.tick;
            if (side == 2 && bp > 0 && px <= bp) px = bp + p.tick;
            if (px <= p.tick) px = p.tick * 2;
            e.id = next_id++;
            e.px = px;
            e.qty = pick_qty(rng, 1);
            e.side = side;
            e.act = act;
            if (shadow.add(e)) {
                const uint32_t idx = static_cast<uint32_t>(orders.size());
                Live lo;
                lo.id = e.id;
                lo.px = e.px;
                lo.qty = e.qty;
                lo.side = side;
                orders.push_back(lo);
                add_active(idx);
                ok = true;
            }
        } else if (act == static_cast<uint8_t>(BookAct::Cancel)) {
            pick = pick_live(rng, rng.below(100) < 65, anchor, 0);
            if (pick >= 0) {
                Live& o = orders[static_cast<uint32_t>(pick)];
                e.id = o.id;
                e.px = o.px;
                e.qty = o.qty;
                e.side = o.side;
                e.act = act;
                if (shadow.cancel(e.id)) {
                    remove_active(static_cast<uint32_t>(pick));
                    ok = true;
                }
            }
        } else if (act == static_cast<uint8_t>(BookAct::Modify)) {
            pick = pick_live(rng, rng.below(100) < 55, anchor, 0);
            if (pick >= 0) {
                Live& o = orders[static_cast<uint32_t>(pick)];
                e.id = o.id;
                e.side = o.side;
                e.act = act;
                e.px = o.px;
                e.qty = o.qty;
                const uint32_t kind = rng.below(100);
                if (kind < 55) {
                    // Quantity decrease keeps queue priority.
                    if (o.qty > 1) {
                        int64_t dec = rng.between(1, o.qty - 1);
                        if (dec >= o.qty) dec = o.qty - 1;
                        e.qty = o.qty - dec > 0 ? o.qty - dec : 1;
                        if (e.qty >= o.qty) e.qty = o.qty - 1;
                    } else {
                        e.qty = o.qty + pick_qty(rng, 1);
                    }
                } else if (kind < 80) {
                    // Quantity increase moves to queue tail.
                    e.qty = o.qty + pick_qty(rng, 1);
                } else {
                    // Reprice by one to three ticks without crossing the touch.
                    const int64_t dir = rng.below(2) == 0 ? 1 : -1;
                    const int64_t step = static_cast<int64_t>(rng.between(1, 3)) * p.tick * dir;
                    int64_t cand = o.px + step;
                    int64_t bp = 0, bq = 0, ap = 0, aq = 0;
                    (void)shadow.top(&bp, &bq, &ap, &aq);
                    if (o.side == 1 && ap > 0 && cand >= ap) cand = ap - p.tick;
                    if (o.side == 2 && bp > 0 && cand <= bp) cand = bp + p.tick;
                    if (cand > p.tick) {
                        e.px = cand;
                    } else {
                        e.qty = o.qty > 1 ? o.qty - 1 : o.qty + pick_qty(rng, 1);
                    }
                }
                if (shadow.modify(e)) {
                    o.px = e.px;
                    o.qty = e.qty;
                    ok = true;
                }
            }
        } else {
            pick = pick_live(rng, rng.below(100) < 80, anchor, 0);
            if (pick >= 0) {
                Live& o = orders[static_cast<uint32_t>(pick)];
                const bool full = rng.below(100) < static_cast<uint32_t>(p.trade_full_pct);
                int64_t qty = o.qty;
                if (!full && o.qty > 1) {
                    qty = rng.between(1, o.qty - 1);
                    if (qty >= o.qty) qty = o.qty - 1;
                }
                if (qty <= 0) qty = 1;
                e.id = o.id;
                e.px = o.px;
                e.qty = qty;
                e.side = o.side;
                e.act = act;
                if (shadow.trade(e)) {
                    if (qty >= o.qty) {
                        remove_active(static_cast<uint32_t>(pick));
                        ++sum.trade_full;
                    } else {
                        o.qty -= qty;
                        ++sum.trade_partial;
                    }
                    ok = true;
                }
            }
        }

        if (!ok) {
            if (++failed_attempts > static_cast<int>(p.events) + 256) return false;
            continue;
        }
        failed_attempts = 0;
        out.push_back(e);
        stream_h = replay_hash_u64(stream_h, e.id);
        stream_h = replay_hash_u64(stream_h, static_cast<uint64_t>(e.px));
        stream_h = replay_hash_u64(stream_h, static_cast<uint64_t>(e.qty));
        stream_h = replay_hash_u64(stream_h, static_cast<uint64_t>(e.ts_us));
        stream_h = replay_hash_u64(stream_h, static_cast<uint64_t>(e.side));
        stream_h = replay_hash_u64(stream_h, static_cast<uint64_t>(e.act));
        if (first) {
            sum.first_ts_us = ts_us;
            sum.min_px = e.px;
            sum.max_px = e.px;
            first = false;
        }
        if (e.px < sum.min_px) sum.min_px = e.px;
        if (e.px > sum.max_px) sum.max_px = e.px;
        switch (e.act) {
        case static_cast<uint8_t>(BookAct::Add):
            ++sum.add;
            if (e.side == 1)
                ++sum.add_bid;
            else
                ++sum.add_ask;
            break;
        case static_cast<uint8_t>(BookAct::Cancel): ++sum.cancel; break;
        case static_cast<uint8_t>(BookAct::Modify): ++sum.modify; break;
        case static_cast<uint8_t>(BookAct::Trade): ++sum.trade; break;
        default: break;
        }
        {
            int64_t bp = 0, bq = 0, ap = 0, aq = 0;
            if (shadow.top(&bp, &bq, &ap, &aq) && bp < ap) {
                const int64_t spread_ticks = (ap - bp) / p.tick;
                if (spread_ticks > sum.max_spread_ticks) sum.max_spread_ticks = spread_ticks;
            }
        }
        ++produced;
    }

    sum.events = produced;
    sum.last_ts_us = ts_us;
    sum.duration_us = sum.last_ts_us - sum.first_ts_us;
    sum.final_live = shadow.live();
    sum.final_bid_levels = static_cast<uint32_t>(shadow.levels(1));
    sum.final_ask_levels = static_cast<uint32_t>(shadow.levels(2));
    sum.stream_checksum = stream_h;
    sum.final_state_checksum = replay_state_checksum(shadow);
    return shadow.invariant();
}

} // namespace pitlane
