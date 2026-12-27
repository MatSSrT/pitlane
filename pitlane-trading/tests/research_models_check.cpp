// Model checks for cross-section factor evaluation, preprocessing chain,
// reference masks, participation/impact/delay/round-trip accounting and
// relative report metrics.

#include "study/backtest_report.hpp"
#include "study/cross_section.hpp"
#include "study/portfolio_backtest.hpp"
#include "study/reference_data.hpp"
#include "pitlane/study/factor.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int g_fails = 0;
void check(bool cond, const char* what) {
    if (cond) return;
    std::fprintf(stderr, "fail: %s\n", what);
    ++g_fails;
}

pitlane::Quote q(uint32_t name, int64_t ts, int64_t bid, int64_t ask, int64_t bq, int64_t aq) {
    pitlane::Quote x{};
    x.name = name;
    x.exch_us = ts;
    x.local_us = ts;
    x.bid_px = bid;
    x.ask_px = ask;
    x.last_px = (bid + ask) / 2;
    x.bid_qty = bq;
    x.ask_qty = aq;
    x.phase = static_cast<uint8_t>(pitlane::MarketPhase::Continuous);
    return x;
}

std::vector<pitlane::Quote> make_tape(const std::vector<int64_t>& mids, int64_t bq = 100, int64_t aq = 100) {
    std::vector<pitlane::Quote> t;
    for (std::size_t i = 0; i < mids.size(); ++i) {
        const int64_t mid = mids[i];
        t.push_back(q(1, 1000000 + static_cast<int64_t>(i) * 1000000, mid - 10, mid + 10, bq, aq));
    }
    return t;
}

trading_study::PortfolioSpec base_spec() {
    trading_study::PortfolioSpec s{};
    s.name = 1;
    s.kind = static_cast<uint8_t>(pitlane::FactorKind::Momentum);
    s.window = 2;
    s.sign = 1;
    s.threshold_ppm = 10;
    s.cash = 1000000000;
    s.fee_ppm = 0;
    s.exec_mode = 0;
    s.exec_bars = 1;
    s.rebalance_bars = 1;
    s.buckets = 1;
    s.min_top_qty = 1;
    return s;
}

void test_cross_section() {
    using namespace trading_study;
    const int64_t ts[3] = {1577836800000000ll, 1580515200000000ll, 1583020800000000ll};
    const int64_t fac[6] = {-15, -5, 5, 15, 25, 35};
    std::vector<PanelRow> rows;
    for (int t = 0; t < 3; ++t) {
        for (int i = 0; i < 6; ++i) {
            PanelRow r{};
            r.ts_us = ts[t];
            r.name = static_cast<uint32_t>(i + 1);
            r.factor = fac[i] * (t + 1);
            r.fwd_ret_ppm = r.factor * 1000;
            r.industry = static_cast<int16_t>(i < 3 ? 1 : 2);
            r.size_bucket = static_cast<int16_t>(i < 2 ? 0 : (i < 4 ? 1 : 2));
            rows.push_back(r);
        }
    }
    CrossSpec spec{};
    spec.groups = 3;
    spec.long_groups = 1;
    spec.short_groups = 1;
    spec.top_k = 2;
    spec.fee_ppm = 100;
    CrossResult cr{};
    check(run_cross_section(rows, spec, cr) && cr.ok, "cross-section basic run");
    check(cr.periods == 3 && cr.rows == 18, "cross periods/rows");
    check(cr.rank_ic_ppm == 1000000 && cr.hit_ppm == 1000000, "cross perfect rank ic");
    check(cr.group_mean_ppm[2] > cr.group_mean_ppm[1] && cr.group_mean_ppm[1] > cr.group_mean_ppm[0],
          "cross group monotonic");
    check(cr.long_mean_ppm > 0 && cr.short_mean_ppm < 0, "cross legs sign");
    check(cr.ls_mean_ppm == cr.long_mean_ppm - cr.short_mean_ppm - spec.fee_ppm, "cross ls mean net of cost");
    check(cr.ls_total_ppm > cr.ls_net_total_ppm && cr.cost_total_ppm == 300, "cross fees reduce total");
    check(cr.long_n == 2 && cr.short_n == 2, "cross top-k targets");
    check(cr.long_targets[0].name == 6 && cr.long_targets[1].name == 5, "cross long targets sorted");
    check(cr.short_targets[0].name == 1 && cr.short_targets[1].name == 2, "cross short targets sorted");
    check(cr.long_targets[0].weight_ppm + cr.long_targets[1].weight_ppm == 1000000, "cross target weights");
    check(cr.report.month_n == 3 && cr.report.year_n == 1, "cross report periods");
    check(cr.curve_n >= 1 && cr.curve[0].equity >= 1000000, "cross equity curve");
    check(cr.ic_std_ppm == 0 && cr.ic_ir_milli == 0, "cross perfect ic dispersion");
    check(cr.win_ppm == 1000000 && cr.pnl_ratio_milli == 0, "cross win/pnl ratio all wins");
    check(cr.long_turnover_ppm == 0 && cr.short_turnover_ppm == 0 && cr.ls_turnover_ppm == 0,
          "cross static basket turnover");

    // Higher cost lowers the net total monotonically.
    CrossSpec high = spec;
    high.fee_ppm = 1000;
    CrossResult cr_hi{};
    check(run_cross_section(rows, high, cr_hi) && cr_hi.ls_net_total_ppm < cr.ls_net_total_ppm,
          "cross higher fee lowers net");
    check(cr_hi.cost_total_ppm == 3000, "cross cost sum");

    // Z-score is rank-invariant; winsorization is bounded and neutralization
    // changes the ranking when industry means differ.
    CrossSpec zs = spec;
    zs.preprocess = kCrossZScore;
    CrossResult cr_z{};
    check(run_cross_section(rows, zs, cr_z) && cr_z.rank_ic_ppm == cr.rank_ic_ppm, "zscore rank invariant");
    CrossSpec ws = spec;
    ws.preprocess = kCrossWinsor;
    CrossResult cr_w{};
    check(run_cross_section(rows, ws, cr_w) && cr_w.rank_ic_ppm >= -1000000 && cr_w.rank_ic_ppm <= 1000000,
          "winsor bounded");

    std::vector<PanelRow> neutral_rows;
    const int64_t nf[4] = {1, 2, 101, 102};
    const int64_t nr[4] = {10, 20, 1, 2};
    for (int i = 0; i < 4; ++i) {
        PanelRow r{};
        r.ts_us = ts[1];
        r.name = static_cast<uint32_t>(i + 1);
        r.factor = nf[i];
        r.fwd_ret_ppm = nr[i];
        r.industry = static_cast<int16_t>(i < 2 ? 1 : 2);
        neutral_rows.push_back(r);
    }
    CrossSpec raw{};
    raw.groups = 2;
    CrossResult cr_raw{};
    check(run_cross_section(neutral_rows, raw, cr_raw), "neutral raw");
    CrossSpec ind = raw;
    ind.preprocess = kCrossNeutralIndustry;
    CrossResult cr_ind{};
    check(run_cross_section(neutral_rows, ind, cr_ind), "industry neutral");
    check(cr_ind.rank_ic_ppm != cr_raw.rank_ic_ppm, "industry neutralization changes ranking");

    // Dispersion / win-rate / pnl-ratio: one positive and one negative period.
    std::vector<PanelRow> disp_rows;
    for (int t = 0; t < 2; ++t) {
        for (int i = 0; i < 6; ++i) {
            PanelRow r{};
            r.ts_us = ts[t];
            r.name = static_cast<uint32_t>(i + 1);
            r.factor = fac[i];
            r.fwd_ret_ppm = (t == 0 ? 1 : -1) * fac[i] * 1000;
            disp_rows.push_back(r);
        }
    }
    CrossSpec dspec{};
    dspec.groups = 3;
    dspec.long_groups = 1;
    dspec.short_groups = 1;
    dspec.top_k = 2;
    CrossResult cr_d{};
    check(run_cross_section(disp_rows, dspec, cr_d), "cross dispersion run");
    check(cr_d.ic_std_ppm == 1000000 && cr_d.ic_ir_milli == 0, "cross ic dispersion/std");
    check(cr_d.win_ppm == 500000 && cr_d.pnl_ratio_milli == 1000, "cross win/pnl ratio mixed");

    // Basket turnover: reverse the factor ordering between the two periods.
    std::vector<PanelRow> turn_rows;
    for (int t = 0; t < 2; ++t) {
        for (int i = 0; i < 6; ++i) {
            PanelRow r{};
            r.ts_us = ts[t];
            r.name = static_cast<uint32_t>(i + 1);
            r.factor = t == 0 ? fac[i] : -fac[i];
            r.fwd_ret_ppm = r.factor * 1000;
            turn_rows.push_back(r);
        }
    }
    CrossResult cr_t{};
    check(run_cross_section(turn_rows, dspec, cr_t), "cross turnover run");
    check(cr_t.long_turnover_ppm == 1000000 && cr_t.short_turnover_ppm == 1000000 &&
              cr_t.ls_turnover_ppm == 1000000,
          "cross reversed basket turnover");

    // Panel loader parses optional industry/size and sorts timestamps.
    const char* path = "/tmp/pitlane_panel_check.csv";
    std::FILE* fp = std::fopen(path, "w");
    std::fprintf(fp, "ts_us,name,factor,fwd_ret_ppm,industry,size_bucket\n");
    std::fprintf(fp, "20,2,3,30,1,0\n10,1,2,20,1,1\n");
    std::fclose(fp);
    std::vector<PanelRow> loaded;
    char err[64]{};
    check(load_panel_csv(path, loaded, err, sizeof err) && loaded.size() == 2, "panel loader");
    check(loaded[0].ts_us == 10 && loaded[1].ts_us == 20 && loaded[1].industry == 1, "panel loader sorted");
    std::remove(path);
}

void test_reference_and_portfolio() {
    using namespace trading_study;
    // Pure reference mask semantics.
    RefWindow ref[3]{};
    ref[0] = {0, 100, 1, kRefSuspended, -1, -1};
    ref[1] = {100, 200, 1, kRefLimitUp, -1, -1};
    ref[2] = {200, 300, 1, kRefLimitDown, -1, -1};
    check(ref_blocked(ref, 3, 1, 50, true) && ref_blocked(ref, 3, 1, 50, false), "suspended blocks both");
    check(ref_blocked(ref, 3, 1, 150, true) && !ref_blocked(ref, 3, 1, 150, false), "limit up blocks buy only");
    check(!ref_blocked(ref, 3, 1, 250, true) && ref_blocked(ref, 3, 1, 250, false), "limit down blocks sell only");
    check(!ref_blocked(ref, 3, 2, 50, true), "other name not blocked");
    RefWindow elig[2]{};
    elig[0] = {0, 100, 1, kRefNoBuy, -1, -1};
    elig[1] = {0, 100, 1, kRefNoSell, -1, -1};
    check(ref_blocked(elig, 1, 1, 50, true) && !ref_blocked(elig, 1, 1, 50, false), "eligibility no-buy blocks buy");
    check(!ref_blocked(elig + 1, 1, 1, 50, true) && ref_blocked(elig + 1, 1, 1, 50, false),
          "eligibility no-sell blocks sell");

    const char* ref_path = "/tmp/pitlane_ref_check.csv";
    std::FILE* rf = std::fopen(ref_path, "w");
    std::fprintf(rf, "start_us,end_us,name,flags,industry,size_bucket\n0,100,1,1,2,3\n");
    std::fclose(rf);
    std::vector<RefWindow> loaded;
    char rerr[64]{};
    check(load_reference_csv(ref_path, loaded, rerr, sizeof rerr) && loaded.size() == 1 &&
              loaded[0].flags == 1 && loaded[0].industry == 2 && loaded[0].size_bucket == 3,
          "reference csv loader");
    std::remove(ref_path);

    // Signal delay: mode 1 delay 2 misses the jump that delay 0 captures.
    const std::vector<int64_t> mids = {100000, 101000, 102000, 110000, 120000};
    const auto tape = make_tape(mids);
    auto d0 = base_spec();
    d0.exec_mode = 1;
    auto d2 = d0;
    d2.signal_delay_bars = 2;
    PortfolioRun r0{}, r2{};
    check(run_portfolio_tape(tape.data(), static_cast<int>(tape.size()), d0, r0), "delay0 run");
    check(run_portfolio_tape(tape.data(), static_cast<int>(tape.size()), d2, r2), "delay2 run");
    check(r0.final_equity > r2.final_equity, "signal delay misses early move");

    // mode 0 with one-bar delay matches mode 1 with zero extra delay.
    auto m0 = base_spec();
    m0.signal_delay_bars = 1;
    auto m1 = base_spec();
    m1.exec_mode = 1;
    PortfolioRun a0{}, a1{};
    check(run_portfolio_tape(tape.data(), static_cast<int>(tape.size()), m0, a0), "mode0 delay1");
    check(run_portfolio_tape(tape.data(), static_cast<int>(tape.size()), m1, a1), "mode1 delay0");
    check(a0.final_equity == a1.final_equity && a0.trades == a1.trades, "mode0 delay1 equals next-bar touch");

    // Participation cap splits one slice across bars; impact adds adverse cost.
    std::vector<int64_t> long_mids;
    for (int i = 0; i < 30; ++i) long_mids.push_back(100000 + (i < 3 ? 0 : 0) + i * 10);
    auto lt = make_tape(long_mids, 10, 10);
    auto part = base_spec();
    part.exec_mode = 1;
    part.participation_ppm = 500000;  // cap = 5 units per bar
    PortfolioRun pr{};
    check(run_portfolio_tape(lt.data(), static_cast<int>(lt.size()), part, pr), "participation run");
    check(pr.partials > 0 && pr.trades > 1, "participation splits slices");
    auto base_run = base_spec();
    base_run.exec_mode = 1;
    PortfolioRun br{};
    check(run_portfolio_tape(lt.data(), static_cast<int>(lt.size()), base_run, br), "full participation run");
    check(pr.trades > 1 && pr.final_equity < br.final_equity, "partial fills lose exposure in uptrend");

    auto imp = base_run;
    imp.impact_coeff_ppm = 10000;
    imp.participation_ppm = 1000000;
    PortfolioRun ir{}, ir0{};
    check(run_portfolio_tape(lt.data(), static_cast<int>(lt.size()), imp, ir), "impact run");
    check(run_portfolio_tape(lt.data(), static_cast<int>(lt.size()), base_run, ir0), "no impact run");
    check(ir.final_equity < ir0.final_equity, "impact reduces equity");

    // Reference mask blocks trades in the configured window.
    auto blocked = base_spec();
    RefWindow cover[1]{{0, 999999999999ll, 1, kRefSuspended, -1, -1}};
    blocked.ref = cover;
    blocked.ref_n = 1;
    PortfolioRun rb{};
    check(run_portfolio_tape(tape.data(), static_cast<int>(tape.size()), blocked, rb), "suspended run");
    check(rb.trades == 0 && rb.blocked > 0, "suspended reference blocks");
    RefWindow up[1]{{0, 999999999999ll, 1, kRefLimitUp, -1, -1}};
    blocked.ref = up;
    PortfolioRun ru{};
    check(run_portfolio_tape(tape.data(), static_cast<int>(tape.size()), blocked, ru), "limit up run");
    check(ru.trades == 0 && ru.blocked > 0, "limit up blocks buy");
    RefWindow down[1]{{0, 999999999999ll, 1, kRefLimitDown, -1, -1}};
    blocked.ref = down;
    PortfolioRun rd{};
    check(run_portfolio_tape(tape.data(), static_cast<int>(tape.size()), blocked, rd), "limit down run");
    check(rd.trades > 0, "limit down allows buy");

    // Round-trip accounting: buy rising, close after a pullback still above cost.
    const std::vector<int64_t> rt_mids = {100000, 101000, 102000, 112000, 110000, 108000};
    const auto rt = make_tape(rt_mids);
    auto rspec = base_spec();
    rspec.allow_short = 0;
    PortfolioRun rr{};
    check(run_portfolio_tape(rt.data(), static_cast<int>(rt.size()), rspec, rr), "round-trip run");
    check(rr.round_trips >= 1 && rr.wins >= 1 && rr.win_ppm > 0, "round-trip win accounting");
    check(rr.realized_pnl > 0 && rr.gross_profit > 0, "round-trip realized profit");
}

void test_relative_report() {
    using namespace trading_study;
    // Relative drawdown equals strategy drawdown when the benchmark is flat.
    const int64_t day = 86400000000ll;
    int64_t ts[3] = {1577836800000000ll, 1577836800000000ll + 31 * day, 1577836800000000ll + 62 * day};
    int64_t eq[3] = {1000000, 1100000, 1000000};
    int64_t bench[3] = {1000000, 1000000, 1000000};
    BacktestReport rpt{};
    check(summarize(ts, eq, bench, 3, 1000000, rpt), "relative report flat bench");
    check(rpt.excess_dd_ppm == 90909, "relative dd on flat benchmark matches strategy dd");
    check(rpt.beta_milli == 0, "flat benchmark beta zero");
    check(rpt.excess_ppm == 0, "flat benchmark excess equals total");

    int64_t eq2[3] = {1000000, 1020000, 1060800};
    int64_t bench2[3] = {1000000, 1010000, 1043000};
    BacktestReport r2{};
    check(summarize(ts, eq2, bench2, 3, 1000000, r2), "relative report active");
    check(r2.tracking_error_milli >= 0 && r2.excess_dd_ppm >= 0, "relative metrics non-negative");
    check(r2.beta_milli > 500 && r2.beta_milli < 1500, "relative beta near one");
    check(r2.alpha_ppm != 0, "relative alpha computed");
}

}  // namespace

int main() {
    test_cross_section();
    test_reference_and_portfolio();
    test_relative_report();
    if (g_fails != 0) {
        std::fprintf(stderr, "research model checks failed: %d\n", g_fails);
        return 1;
    }
    std::printf("research model checks ok\n");
    return 0;
}
