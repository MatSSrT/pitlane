#pragma once

// Deterministic walk-forward validation gate for a research candidate. The
// candidate is evaluated on an anchored in-sample window and on the held-out
// tail split into contiguous folds; each fold must carry the chosen direction
// and the parameter neighbourhood around (window, horizon) must stay useful
// on the held-out tail. A pure verdict function maps metrics to reason bits so
// the release rule can be model-checked independently of the tape replay.
// Cold path only: fixed capacity, no heap on the evaluation loop, no
// exceptions, integer metrics.

#include "pitlane/desk/types.hpp"
#include "pitlane/study/factor.hpp"
#include "pitlane/study/factor_eval.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace pitlane {

enum GateReason : uint32_t {
    kGateBadInput = 1u << 0,
    kGateLowSamples = 1u << 1,
    kGateLowRankIc = 1u << 2,
    kGateLowHit = 1u << 3,
    kGateHighTurnover = 1u << 4,
    kGateFoldUnstable = 1u << 5,
    kGateNeighborWeak = 1u << 6,
    kGateOverfitDecay = 1u << 7,
    kGateLowScore = 1u << 8,
};

inline constexpr int kGateMaxFolds = 8;

struct FactorGateCfg {
    int folds{4};
    int stride{0};  // 0 = automatic (rows / 4096, at least 1)
    int64_t train_ppm{500000};
    int64_t min_oos_samples{100};
    int64_t min_fold_samples{20};
    int64_t min_rank_ic_ppm{30000};
    int64_t min_hit_ppm{500000};
    int64_t max_turnover_ppm{900000};
    int min_fold_pass{3};
    int64_t fold_rank_ic_ppm{0};
    int min_neighbors{5};
    int64_t neighbor_rank_ic_ppm{0};
    int64_t max_decay_ppm{300000};
    int64_t min_score_ppm{0};
};

struct FactorGateMetrics {
    int64_t oos_n{0};
    int64_t oos_ic_ppm{0};
    int64_t oos_rank_ic_ppm{0};
    int64_t oos_hit_ppm{0};
    int64_t oos_turnover_ppm{0};
    int64_t oos_score_ppm{0};
    int64_t is_rank_ic_ppm{0};
    int fold_pass{0};
    int fold_n{0};
    int neighbor_pass{0};
    int neighbor_n{0};
};

struct FactorGateFold {
    int32_t index{0};
    int32_t t_begin{0};
    int32_t t_end{0};
    int64_t n{0};
    int64_t ic_ppm{0};
    int64_t rank_ic_ppm{0};
    int64_t hit_ppm{0};
    int64_t turnover_ppm{0};
};

struct FactorGateResult {
    uint32_t reasons{0};
    uint8_t pass{0};
    uint8_t fold_n{0};
    uint8_t fold_pass{0};
    uint8_t neighbor_pass{0};
    uint8_t neighbor_n{0};
    uint8_t pad[3]{};
    int32_t train_end{0};
    int64_t is_n{0};
    int64_t is_ic_ppm{0};
    int64_t is_rank_ic_ppm{0};
    int64_t is_hit_ppm{0};
    int64_t is_turnover_ppm{0};
    int64_t oos_n{0};
    int64_t oos_ic_ppm{0};
    int64_t oos_rank_ic_ppm{0};
    int64_t oos_hit_ppm{0};
    int64_t oos_turnover_ppm{0};
    int64_t oos_score_ppm{0};
    int64_t fold_min_rank_ic_ppm{0};
    int64_t fold_med_rank_ic_ppm{0};
    int64_t checksum{0};
    FactorGateFold folds[kGateMaxFolds]{};
};

// Pure verdict rule: pass iff no reason bit is set. Thresholds are checked in
// a stable order; the set of possible reason bits does not depend on order.
inline uint32_t gate_verdict(const FactorGateCfg& cfg, const FactorGateMetrics& m) noexcept {
    uint32_t r = 0;
    if (m.oos_n < cfg.min_oos_samples) r |= kGateLowSamples;
    if (m.oos_rank_ic_ppm < cfg.min_rank_ic_ppm) r |= kGateLowRankIc;
    if (m.oos_hit_ppm < cfg.min_hit_ppm) r |= kGateLowHit;
    if (m.oos_turnover_ppm > cfg.max_turnover_ppm) r |= kGateHighTurnover;
    if (m.fold_pass < cfg.min_fold_pass) r |= kGateFoldUnstable;
    if (m.neighbor_pass < cfg.min_neighbors) r |= kGateNeighborWeak;
    if (m.is_rank_ic_ppm - m.oos_rank_ic_ppm > cfg.max_decay_ppm) r |= kGateOverfitDecay;
    if (m.oos_score_ppm < cfg.min_score_ppm) r |= kGateLowScore;
    return r;
}

inline const char* gate_reason_name(unsigned bit) noexcept {
    switch (bit) {
        case 0: return "bad_input";
        case 1: return "low_samples";
        case 2: return "low_rank_ic";
        case 3: return "low_hit";
        case 4: return "high_turnover";
        case 5: return "fold_unstable";
        case 6: return "neighbor_weak";
        case 7: return "overfit_decay";
        case 8: return "low_score";
        default: return "unknown";
    }
}

// Writes a comma-separated list of reason names; "pass" when the mask is 0.
inline void gate_reasons_text(uint32_t reasons, char* out, std::size_t cap) noexcept {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (reasons == 0) {
        std::snprintf(out, cap, "pass");
        return;
    }
    std::size_t used = 0;
    bool first = true;
    for (unsigned bit = 0; bit < 9; ++bit) {
        if (!(reasons & (1u << bit))) continue;
        const char* name = gate_reason_name(bit);
        const int w = std::snprintf(out + used, cap - used, "%s%s", first ? "" : ",", name);
        if (w < 0 || static_cast<std::size_t>(w) >= cap - used) break;
        used += static_cast<std::size_t>(w);
        first = false;
    }
    out[cap - 1] = '\0';
}

namespace factor_gate_detail {

inline void set_bad(FactorGateResult& out) noexcept {
    out = FactorGateResult{};
    out.reasons = kGateBadInput;
    out.pass = 0;
}

inline bool kind_ok(uint8_t k) noexcept { return (k >= 1 && k <= 8) || (k >= 10 && k <= 13); }

inline bool cfg_ok(const FactorGateCfg& c) noexcept {
    if (c.folds < 2 || c.folds > kGateMaxFolds) return false;
    if (c.stride < 0) return false;
    if (c.train_ppm <= 0 || c.train_ppm >= 1000000) return false;
    if (c.min_oos_samples < 0 || c.min_fold_samples < 0 || c.min_rank_ic_ppm < 0 || c.min_hit_ppm < 0 ||
        c.max_turnover_ppm < 0 || c.fold_rank_ic_ppm < 0 || c.neighbor_rank_ic_ppm < 0 || c.max_decay_ppm < 0 ||
        c.min_score_ppm < 0) {
        return false;
    }
    if (c.min_fold_pass < 0 || c.min_fold_pass > kGateMaxFolds) return false;
    if (c.min_neighbors < 0 || c.min_neighbors > 9) return false;
    return true;
}

inline int64_t mid_of(const Quote& q) noexcept {
    if (q.bid_px > 0 && q.ask_px > 0) return (q.bid_px + q.ask_px) / 2;
    return q.last_px;
}

struct Seg {
    int64_t n{0};
    int64_t ic_ppm{0};
    int64_t rank_ic_ppm{0};
    int64_t hit_ppm{0};
    int64_t turnover_ppm{0};
};

// Evaluates the directional candidate over [t_begin, t_end). The factor engine
// is warmed from the start of the tape so fold indicators are realistic, and
// forward returns stay inside the segment.
inline bool eval_seg(const Quote* tape, int n, uint8_t kind, uint16_t window, int horizon, int8_t sign,
                     int64_t threshold_ppm, int stride, int t_begin, int t_end, Seg& out) noexcept {
    out = Seg{};
    if (!tape || n < 2 || !kind_ok(kind) || window < 1 || window > 256 || horizon < 1 || horizon > 1024 ||
        (sign != 1 && sign != -1) || threshold_ppm < 1 || stride < 1 || t_begin < 0 || t_end > n ||
        t_begin >= t_end) {
        return false;
    }
    FactorEngine<1, 256> eng;
    FactorSpec spec{};
    spec.kind = kind;
    spec.window = window;
    spec.scale = 1000000;
    if (!eng.add(spec)) return false;
    FactorEval<8192> ev;
    int64_t observed = 0;
    int64_t changes = 0;
    int8_t last_pos = 0;
    for (int t = 0; t < t_end; ++t) {
        const Quote& q = tape[t];
        const int64_t mid = mid_of(q);
        if (!eng.on_sample(mid, q.exch_us)) continue;
        if (!eng.on_quote(q.bid_px, q.ask_px, q.bid_qty, q.ask_qty, q.exch_us)) continue;
        if (t < t_begin || (t % stride) != 0) continue;
        if (t + horizon >= t_end) break;
        FactorValue v{};
        if (!eng.value(0, v) || !v.ready) continue;
        const int64_t p0 = mid_of(q);
        const int64_t p1 = mid_of(tape[t + horizon]);
        if (p0 <= 0 || p1 <= 0) continue;
        const int64_t fwd = (p1 - p0) * 1000000 / p0;
        const int64_t signed_v = sign < 0 ? -v.value : v.value;
        (void)ev.observe(signed_v, fwd);
        const int8_t pos = signed_v >= threshold_ppm ? 1 : (signed_v <= -threshold_ppm ? -1 : 0);
        if (observed > 0 && pos != last_pos) ++changes;
        last_pos = pos;
        ++observed;
    }
    out.n = ev.size();
    FactorEval<8192>::Eval e{};
    if (!ev.result(e)) return true;
    out.ic_ppm = e.ic_ppm;
    out.rank_ic_ppm = e.rank_ic_ppm;
    out.hit_ppm = e.hit_rate_ppm;
    out.turnover_ppm = observed > 0 ? changes * 1000000 / observed : 0;
    return true;
}

inline void hash_i64(uint64_t& h, int64_t v) noexcept {
    h ^= static_cast<uint64_t>(v);
    h *= 1099511628211ull;
}

inline uint64_t gate_checksum(uint8_t kind, uint16_t window, int horizon, int8_t sign, int64_t threshold_ppm,
                              const FactorGateCfg& cfg, const FactorGateResult& res) noexcept {
    uint64_t h = 1469598103934665603ull;
    hash_i64(h, kind);
    hash_i64(h, window);
    hash_i64(h, horizon);
    hash_i64(h, sign);
    hash_i64(h, threshold_ppm);
    hash_i64(h, cfg.folds);
    hash_i64(h, cfg.stride);
    hash_i64(h, cfg.train_ppm);
    hash_i64(h, cfg.min_oos_samples);
    hash_i64(h, cfg.min_fold_samples);
    hash_i64(h, cfg.min_rank_ic_ppm);
    hash_i64(h, cfg.min_hit_ppm);
    hash_i64(h, cfg.max_turnover_ppm);
    hash_i64(h, cfg.min_fold_pass);
    hash_i64(h, cfg.fold_rank_ic_ppm);
    hash_i64(h, cfg.min_neighbors);
    hash_i64(h, cfg.neighbor_rank_ic_ppm);
    hash_i64(h, cfg.max_decay_ppm);
    hash_i64(h, cfg.min_score_ppm);
    hash_i64(h, res.reasons);
    hash_i64(h, res.train_end);
    hash_i64(h, res.is_n);
    hash_i64(h, res.is_ic_ppm);
    hash_i64(h, res.is_rank_ic_ppm);
    hash_i64(h, res.is_hit_ppm);
    hash_i64(h, res.is_turnover_ppm);
    hash_i64(h, res.oos_n);
    hash_i64(h, res.oos_ic_ppm);
    hash_i64(h, res.oos_rank_ic_ppm);
    hash_i64(h, res.oos_hit_ppm);
    hash_i64(h, res.oos_turnover_ppm);
    hash_i64(h, res.oos_score_ppm);
    hash_i64(h, res.fold_n);
    hash_i64(h, res.fold_pass);
    hash_i64(h, res.neighbor_n);
    hash_i64(h, res.neighbor_pass);
    for (int i = 0; i < res.fold_n && i < kGateMaxFolds; ++i) {
        const FactorGateFold& f = res.folds[i];
        hash_i64(h, f.index);
        hash_i64(h, f.t_begin);
        hash_i64(h, f.t_end);
        hash_i64(h, f.n);
        hash_i64(h, f.ic_ppm);
        hash_i64(h, f.rank_ic_ppm);
        hash_i64(h, f.hit_ppm);
        hash_i64(h, f.turnover_ppm);
    }
    return static_cast<int64_t>(h);
}

}  // namespace factor_gate_detail

// Runs the validation gate on a recorded quote tape. Returns false only for
// invalid arguments or configuration (out.reasons == kGateBadInput); a valid
// evaluation that fails the rule returns true with out.pass == 0 and the
// reason bits populated.
inline bool factor_gate(const Quote* tape, int n, uint8_t kind, uint16_t window, int horizon, int8_t sign,
                        int64_t threshold_ppm, const FactorGateCfg& cfg, FactorGateResult& out) noexcept {
    using namespace factor_gate_detail;
    out = FactorGateResult{};
    if (!tape || n < 2 || !kind_ok(kind) || window < 1 || window > 256 || horizon < 1 || horizon > 1024 ||
        (sign != 1 && sign != -1) || threshold_ppm < 1 || !cfg_ok(cfg)) {
        set_bad(out);
        return false;
    }
    const int stride = cfg.stride > 0 ? cfg.stride : (n / 4096 < 1 ? 1 : n / 4096);
    int train_end = static_cast<int>((static_cast<int64_t>(n) * cfg.train_ppm) / 1000000);
    if (train_end < 2) train_end = 2;
    if (train_end > n - 2) train_end = n - 2;
    if (train_end < 2 || n - train_end < 2) {
        out.reasons = kGateLowSamples;
        out.train_end = train_end < 0 ? 0 : train_end;
        out.checksum = gate_checksum(kind, window, horizon, sign, threshold_ppm, cfg, out);
        return true;
    }
    out.train_end = train_end;
    Seg is{};
    if (eval_seg(tape, n, kind, window, horizon, sign, threshold_ppm, stride, 0, train_end, is)) {
        out.is_n = is.n;
        out.is_ic_ppm = is.ic_ppm;
        out.is_rank_ic_ppm = is.rank_ic_ppm;
        out.is_hit_ppm = is.hit_ppm;
        out.is_turnover_ppm = is.turnover_ppm;
    }
    Seg oos{};
    const bool oos_ok =
        eval_seg(tape, n, kind, window, horizon, sign, threshold_ppm, stride, train_end, n, oos);
    if (oos_ok) {
        out.oos_n = oos.n;
        out.oos_ic_ppm = oos.ic_ppm;
        out.oos_rank_ic_ppm = oos.rank_ic_ppm;
        out.oos_hit_ppm = oos.hit_ppm;
        out.oos_turnover_ppm = oos.turnover_ppm;
        out.oos_score_ppm = oos.rank_ic_ppm - oos.turnover_ppm * 20 / 100;
    }

    const int folds = cfg.folds;
    const int oos_len = n - train_end;
    out.fold_n = static_cast<uint8_t>(folds);
    int64_t fold_values[kGateMaxFolds]{};
    for (int i = 0; i < folds; ++i) {
        const int b = train_end + static_cast<int>((static_cast<int64_t>(oos_len) * i) / folds);
        const int e = train_end + static_cast<int>((static_cast<int64_t>(oos_len) * (i + 1)) / folds);
        FactorGateFold f{};
        f.index = i;
        f.t_begin = b;
        f.t_end = e;
        Seg seg{};
        if (e > b && eval_seg(tape, n, kind, window, horizon, sign, threshold_ppm, stride, b, e, seg)) {
            f.n = seg.n;
            f.ic_ppm = seg.ic_ppm;
            f.rank_ic_ppm = seg.rank_ic_ppm;
            f.hit_ppm = seg.hit_ppm;
            f.turnover_ppm = seg.turnover_ppm;
        }
        out.folds[i] = f;
        fold_values[i] = f.rank_ic_ppm;
        if (f.n >= cfg.min_fold_samples && f.rank_ic_ppm >= cfg.fold_rank_ic_ppm) ++out.fold_pass;
    }
    // Fold dispersion summary: minimum and lower median of directional rank-IC.
    for (int i = 1; i < folds; ++i) {
        const int64_t key = fold_values[i];
        int j = i - 1;
        while (j >= 0 && fold_values[j] > key) {
            fold_values[j + 1] = fold_values[j];
            --j;
        }
        fold_values[j + 1] = key;
    }
    out.fold_min_rank_ic_ppm = folds > 0 ? fold_values[0] : 0;
    out.fold_med_rank_ic_ppm = folds > 0 ? fold_values[(folds - 1) / 2] : 0;

    // Parameter-neighbourhood robustness on the held-out tail.
    int win[3]{static_cast<int>(window), static_cast<int>(window) / 2, static_cast<int>(window) * 2};
    int hor[3]{horizon, horizon - 1, horizon + 1};
    if (win[1] < 2) win[1] = 2;
    if (win[2] > 256) win[2] = 256;
    if (hor[1] < 1) hor[1] = 1;
    if (hor[2] > 1024) hor[2] = 1024;
    int neighbor_n = 0;
    int neighbor_pass = 0;
    for (int wi = 0; wi < 3; ++wi) {
        if (wi > 0 && win[wi] == win[0]) continue;
        for (int hi = 0; hi < 3; ++hi) {
            if (hi > 0 && hor[hi] == hor[0]) continue;
            Seg seg{};
            if (!eval_seg(tape, n, kind, static_cast<uint16_t>(win[wi]), hor[hi], sign, threshold_ppm, stride,
                          train_end, n, seg)) {
                continue;
            }
            ++neighbor_n;
            if (seg.n >= cfg.min_oos_samples && seg.rank_ic_ppm >= cfg.neighbor_rank_ic_ppm) ++neighbor_pass;
        }
    }
    out.neighbor_n = static_cast<uint8_t>(neighbor_n > 255 ? 255 : neighbor_n);
    out.neighbor_pass = static_cast<uint8_t>(neighbor_pass > 255 ? 255 : neighbor_pass);

    FactorGateMetrics m{};
    m.oos_n = out.oos_n;
    m.oos_ic_ppm = out.oos_ic_ppm;
    m.oos_rank_ic_ppm = out.oos_rank_ic_ppm;
    m.oos_hit_ppm = out.oos_hit_ppm;
    m.oos_turnover_ppm = out.oos_turnover_ppm;
    m.oos_score_ppm = out.oos_score_ppm;
    m.is_rank_ic_ppm = out.is_rank_ic_ppm;
    m.fold_pass = out.fold_pass;
    m.fold_n = out.fold_n;
    m.neighbor_pass = out.neighbor_pass;
    m.neighbor_n = out.neighbor_n;
    out.reasons = gate_verdict(cfg, m);
    out.pass = out.reasons == 0 ? 1 : 0;
    out.checksum = gate_checksum(kind, window, horizon, sign, threshold_ppm, cfg, out);
    return true;
}

}  // namespace pitlane
