// Cross-sectional factor evaluation: preprocessing chain, rank IC, quantile
// group returns, long/short portfolio curve and latest target basket. Cold
// path only and deterministic; no live trading code calls it.

#pragma once

#include "study/backtest_report.hpp"
#include "study/reference_data.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

namespace trading_study {

enum CrossPreprocess : uint8_t {
    kCrossWinsor = 1,
    kCrossNeutralIndustry = 2,
    kCrossNeutralSize = 4,
    kCrossZScore = 8,
};

struct PanelRow {
    int64_t ts_us{0};
    uint32_t name{0};
    int64_t factor{0};
    int64_t fwd_ret_ppm{0};
    int16_t industry{-1};
    int16_t size_bucket{-1};
};

struct CrossSpec {
    uint8_t groups{5};
    uint8_t long_groups{1};
    uint8_t short_groups{1};
    uint8_t top_k{0};
    uint8_t preprocess{0};
    int64_t fee_ppm{0};
    int64_t winsor_k{3};
};

struct CrossTarget {
    uint32_t name{0};
    int64_t weight_ppm{0};
};

struct CrossWeight {
    uint32_t name{0};
    int64_t weight_ppm{0};
};

inline int64_t cross_turnover(const std::vector<CrossWeight>& prev, const std::vector<CrossWeight>& cur) noexcept {
    if (prev.empty() && cur.empty()) return 0;
    std::vector<CrossWeight> a = prev;
    std::vector<CrossWeight> b = cur;
    std::sort(a.begin(), a.end(), [](const CrossWeight& x, const CrossWeight& y) { return x.name < y.name; });
    std::sort(b.begin(), b.end(), [](const CrossWeight& x, const CrossWeight& y) { return x.name < y.name; });
    std::size_t i = 0, j = 0;
    int64_t sum = 0;
    while (i < a.size() || j < b.size()) {
        if (j >= b.size() || (i < a.size() && a[i].name < b[j].name)) {
            sum += a[i].weight_ppm < 0 ? -a[i].weight_ppm : a[i].weight_ppm;
            ++i;
        } else if (i >= a.size() || b[j].name < a[i].name) {
            sum += b[j].weight_ppm < 0 ? -b[j].weight_ppm : b[j].weight_ppm;
            ++j;
        } else {
            const int64_t d = b[j].weight_ppm - a[i].weight_ppm;
            sum += d < 0 ? -d : d;
            ++i;
            ++j;
        }
    }
    return sum / 2;
}

struct CrossResult {
    bool ok{false};
    uint8_t groups{5};
    uint8_t long_groups{1};
    uint8_t short_groups{1};
    uint8_t top_k{0};
    uint8_t preprocess{0};
    int64_t fee_ppm{0};
    int64_t periods{0};
    int64_t rows{0};
    int64_t rank_ic_ppm{0};
    int64_t hit_ppm{0};
    int64_t group_mean_ppm[10]{};
    int64_t group_last_ppm[10]{};
    int64_t long_mean_ppm{0};
    int64_t short_mean_ppm{0};
    int64_t ls_mean_ppm{0};
    int64_t long_total_ppm{0};
    int64_t ls_total_ppm{0};
    int64_t ls_net_total_ppm{0};
    int64_t cost_total_ppm{0};
    int64_t ic_std_ppm{0};
    int64_t ic_ir_milli{0};
    int64_t win_ppm{0};
    int64_t pnl_ratio_milli{0};
    int64_t long_turnover_ppm{0};
    int64_t short_turnover_ppm{0};
    int64_t ls_turnover_ppm{0};
    int64_t target_ts_us{0};
    int32_t long_n{0};
    CrossTarget long_targets[16]{};
    int32_t short_n{0};
    CrossTarget short_targets[16]{};
    BacktestReport report{};
    int curve_n{0};
    struct Point {
        int64_t ts_us{0};
        int64_t equity{0};
        int64_t benchmark{0};
        int64_t dd_ppm{0};
    } curve[512]{};
    char note[96]{};
};

inline std::vector<long double> cross_ranks(const std::vector<long double>& v) noexcept {
    const int n = static_cast<int>(v.size());
    std::vector<int> idx(static_cast<std::size_t>(n));
    std::iota(idx.begin(), idx.end(), 0);
    std::sort(idx.begin(), idx.end(), [&](int a, int b) {
        if (v[static_cast<std::size_t>(a)] != v[static_cast<std::size_t>(b)])
            return v[static_cast<std::size_t>(a)] < v[static_cast<std::size_t>(b)];
        return a < b;
    });
    std::vector<long double> rank(static_cast<std::size_t>(n), 0);
    int i = 0;
    while (i < n) {
        int j = i + 1;
        while (j < n && v[static_cast<std::size_t>(idx[static_cast<std::size_t>(j)])] ==
                            v[static_cast<std::size_t>(idx[static_cast<std::size_t>(i)])])
            ++j;
        const long double avg = (static_cast<long double>(i + 1) + static_cast<long double>(j)) / 2.0L;
        for (int k = i; k < j; ++k) rank[static_cast<std::size_t>(idx[static_cast<std::size_t>(k)])] = avg;
        i = j;
    }
    return rank;
}

inline long double cross_corr(const std::vector<long double>& a, const std::vector<long double>& b) noexcept {
    const int n = static_cast<int>(a.size());
    if (n < 2) return 0;
    long double ma = 0, mb = 0;
    for (int i = 0; i < n; ++i) {
        ma += a[static_cast<std::size_t>(i)];
        mb += b[static_cast<std::size_t>(i)];
    }
    ma /= n;
    mb /= n;
    long double cov = 0, va = 0, vb = 0;
    for (int i = 0; i < n; ++i) {
        const long double da = a[static_cast<std::size_t>(i)] - ma;
        const long double db = b[static_cast<std::size_t>(i)] - mb;
        cov += da * db;
        va += da * da;
        vb += db * db;
    }
    if (va <= 0 || vb <= 0) return 0;
    return cov / std::sqrt(static_cast<double>(va * vb));
}

// Applies the preprocessing chain to one cross-section in place.
inline void cross_preprocess(std::vector<long double>& f, const std::vector<int16_t>& industry,
                             const std::vector<int16_t>& size_bucket, const CrossSpec& spec) noexcept {
    const int n = static_cast<int>(f.size());
    if (n <= 0) return;
    if (spec.preprocess & kCrossWinsor) {
        std::vector<long double> tmp = f;
        std::sort(tmp.begin(), tmp.end());
        const long double med = tmp[static_cast<std::size_t>(n / 2)];
        for (int i = 0; i < n; ++i) tmp[static_cast<std::size_t>(i)] = std::fabs(f[static_cast<std::size_t>(i)] - med);
        std::sort(tmp.begin(), tmp.end());
        const long double mad = tmp[static_cast<std::size_t>(n / 2)];
        if (mad > 0 && spec.winsor_k > 0) {
            const long double lim = mad * static_cast<long double>(spec.winsor_k);
            for (int i = 0; i < n; ++i) {
                if (f[static_cast<std::size_t>(i)] > med + lim) f[static_cast<std::size_t>(i)] = med + lim;
                else if (f[static_cast<std::size_t>(i)] < med - lim) f[static_cast<std::size_t>(i)] = med - lim;
            }
        }
    }
    auto neutralize = [&](const std::vector<int16_t>& bucket) {
        if (n <= 1) return;
        for (int base = 0; base < n; ++base) {
            const int16_t g = bucket[static_cast<std::size_t>(base)];
            if (g < 0) continue;
            long double sum = 0;
            int cnt = 0;
            for (int i = 0; i < n; ++i) {
                if (bucket[static_cast<std::size_t>(i)] != g) continue;
                sum += f[static_cast<std::size_t>(i)];
                ++cnt;
            }
            if (cnt <= 1) continue;
            const long double mean = sum / cnt;
            for (int i = 0; i < n; ++i) {
                if (bucket[static_cast<std::size_t>(i)] == g) f[static_cast<std::size_t>(i)] -= mean;
            }
            (void)base;
        }
    };
    if (spec.preprocess & kCrossNeutralIndustry) neutralize(industry);
    if (spec.preprocess & kCrossNeutralSize) neutralize(size_bucket);
    if (spec.preprocess & kCrossZScore) {
        long double mean = 0, sq = 0;
        for (long double x : f) mean += x;
        mean /= n;
        for (long double x : f) sq += (x - mean) * (x - mean);
        const long double sd = std::sqrt(static_cast<double>(sq / n));
        if (sd > 0) {
            for (long double& x : f) x = (x - mean) / sd;
        }
    }
}

inline int64_t cross_comp(const std::vector<int64_t>& rets) noexcept {
    long double eq = 1000000.0L;
    for (int64_t r : rets) eq *= (1.0L + static_cast<long double>(r) / 1000000.0L);
    return static_cast<int64_t>(std::llround(eq - 1000000.0L));
}

inline bool run_cross_section(const std::vector<PanelRow>& rows, const CrossSpec& spec, CrossResult& out) noexcept {
    out = CrossResult{};
    if (rows.empty()) return false;
    out.groups = spec.groups < 2 ? 2 : (spec.groups > 10 ? 10 : spec.groups);
    out.long_groups = spec.long_groups < 1 ? 1 : (spec.long_groups > out.groups ? out.groups : spec.long_groups);
    out.short_groups = spec.short_groups < 1 ? 1 : (spec.short_groups > out.groups ? out.groups : spec.short_groups);
    if (static_cast<int>(out.long_groups) + static_cast<int>(out.short_groups) > out.groups) return false;
    out.top_k = spec.top_k > 16 ? 16 : spec.top_k;
    out.preprocess = spec.preprocess;
    out.fee_ppm = spec.fee_ppm;
    if (out.fee_ppm < 0) return false;

    std::vector<PanelRow> sorted = rows;
    std::sort(sorted.begin(), sorted.end(), [](const PanelRow& a, const PanelRow& b) {
        if (a.ts_us != b.ts_us) return a.ts_us < b.ts_us;
        return a.name < b.name;
    });

    std::vector<int64_t> ts_list;
    std::vector<int64_t> eq_list;
    std::vector<int64_t> ls_net_rets;
    std::vector<int64_t> long_rets;
    long double ic_sum = 0;
    int64_t ic_hits = 0;
    std::vector<long double> ic_list;
    int64_t group_sum[10]{};
    int64_t periods = 0;
    int64_t periods_long = 0;
    int64_t rows_used = 0;
    std::vector<long double> last_factor;
    std::vector<PanelRow> last_rows;
    std::vector<CrossWeight> prev_long, prev_short;
    int64_t long_turn_sum = 0, short_turn_sum = 0, turn_trans = 0;
    bool have_prev = false;

    std::size_t pos = 0;
    while (pos < sorted.size()) {
        std::size_t end = pos + 1;
        while (end < sorted.size() && sorted[end].ts_us == sorted[pos].ts_us) ++end;
        const int n = static_cast<int>(end - pos);
        if (n >= 3) {
            std::vector<long double> fac(static_cast<std::size_t>(n));
            std::vector<long double> ret(static_cast<std::size_t>(n));
            std::vector<int16_t> ind(static_cast<std::size_t>(n));
            std::vector<int16_t> sz(static_cast<std::size_t>(n));
            for (int i = 0; i < n; ++i) {
                const PanelRow& r = sorted[pos + static_cast<std::size_t>(i)];
                fac[static_cast<std::size_t>(i)] = static_cast<long double>(r.factor);
                ret[static_cast<std::size_t>(i)] = static_cast<long double>(r.fwd_ret_ppm);
                ind[static_cast<std::size_t>(i)] = r.industry;
                sz[static_cast<std::size_t>(i)] = r.size_bucket;
            }
            cross_preprocess(fac, ind, sz, spec);
            const std::vector<long double> rf = cross_ranks(fac);
            const std::vector<long double> rr = cross_ranks(ret);
            const long double ic = cross_corr(rf, rr);
            ic_sum += ic;
            ic_list.push_back(ic);
            if (ic > 0) ++ic_hits;

            std::vector<int> order(static_cast<std::size_t>(n));
            std::iota(order.begin(), order.end(), 0);
            std::sort(order.begin(), order.end(), [&](int a, int b) {
                const long double fa = fac[static_cast<std::size_t>(a)];
                const long double fb = fac[static_cast<std::size_t>(b)];
                if (fa != fb) return fa < fb;
                return sorted[pos + static_cast<std::size_t>(a)].name <
                       sorted[pos + static_cast<std::size_t>(b)].name;
            });
            int64_t gsum[10]{};
            int64_t gcnt[10]{};
            for (int i = 0; i < n; ++i) {
                const int g = i * static_cast<int>(out.groups) / n;
                const int idx = order[static_cast<std::size_t>(i)];
                gsum[g] += sorted[pos + static_cast<std::size_t>(idx)].fwd_ret_ppm;
                gcnt[g] += 1;
            }
            int64_t grets[10]{};
            for (int g = 0; g < out.groups; ++g) {
                grets[g] = gcnt[g] > 0 ? gsum[g] / gcnt[g] : 0;
                group_sum[g] += grets[g];
                out.group_last_ppm[g] = grets[g];
            }
            int64_t lsum = 0, lcnt = 0, ssum = 0, scnt = 0;
            for (int g = static_cast<int>(out.groups) - static_cast<int>(out.long_groups); g < out.groups; ++g) {
                lsum += gsum[g];
                lcnt += gcnt[g];
            }
            for (int g = 0; g < out.short_groups; ++g) {
                ssum += gsum[g];
                scnt += gcnt[g];
            }
            const int64_t long_ret = lcnt > 0 ? lsum / lcnt : 0;
            const int64_t short_ret = scnt > 0 ? ssum / scnt : 0;
            const int64_t cost = out.fee_ppm;
            const int64_t ls_net = long_ret - short_ret - cost;
            ls_net_rets.push_back(ls_net);
            long_rets.push_back(long_ret);
            ts_list.push_back(sorted[pos].ts_us);
            ++periods;
            ++periods_long;
            rows_used += n;
            last_factor = fac;
            last_rows.assign(sorted.begin() + static_cast<std::ptrdiff_t>(pos),
                             sorted.begin() + static_cast<std::ptrdiff_t>(end));

            // Latest target basket (computed every period so it tracks the last).
            out.target_ts_us = sorted[pos].ts_us;
            out.long_n = 0;
            out.short_n = 0;
            auto add_target = [&](CrossTarget* arr, int32_t& cnt, int idx, int64_t weight_ppm) {
                if (cnt >= 16) return;
                arr[cnt].name = sorted[pos + static_cast<std::size_t>(idx)].name;
                arr[cnt].weight_ppm = weight_ppm;
                ++cnt;
            };
            auto collect = [&](CrossTarget* arr, int32_t& cnt, bool long_side,
                               std::vector<CrossWeight>& weights) {
                std::vector<int> picks;
                if (out.top_k > 0) {
                    if (long_side) {
                        for (int i = n - 1; i >= 0 && static_cast<int>(picks.size()) < out.top_k; --i) picks.push_back(order[static_cast<std::size_t>(i)]);
                    } else {
                        for (int i = 0; i < n && static_cast<int>(picks.size()) < out.top_k; ++i) picks.push_back(order[static_cast<std::size_t>(i)]);
                    }
                } else if (long_side) {
                    const int g0 = static_cast<int>(out.groups) - static_cast<int>(out.long_groups);
                    const int start_i = (g0 * n + static_cast<int>(out.groups) - 1) / static_cast<int>(out.groups);
                    for (int i = n - 1; i >= start_i; --i) picks.push_back(order[static_cast<std::size_t>(i)]);
                } else {
                    const int end_i = (static_cast<int>(out.short_groups) * n + static_cast<int>(out.groups) - 1) /
                                      static_cast<int>(out.groups);
                    for (int i = 0; i < end_i; ++i) picks.push_back(order[static_cast<std::size_t>(i)]);
                }
                if (picks.empty()) return;
                weights.clear();
                const int64_t base_w = 1000000 / static_cast<int64_t>(picks.size());
                const int64_t rem = 1000000 - base_w * static_cast<int64_t>(picks.size());
                for (std::size_t pi = 0; pi < picks.size(); ++pi) {
                    const int idx = picks[pi];
                    const int64_t w = base_w + (pi + 1 == picks.size() ? rem : 0);
                    const uint32_t nm = sorted[pos + static_cast<std::size_t>(idx)].name;
                    weights.push_back(CrossWeight{nm, w});
                    add_target(arr, cnt, idx, w);
                }
            };
            std::vector<CrossWeight> cur_long, cur_short;
            collect(out.long_targets, out.long_n, true, cur_long);
            collect(out.short_targets, out.short_n, false, cur_short);
            if (have_prev) {
                long_turn_sum += cross_turnover(prev_long, cur_long);
                short_turn_sum += cross_turnover(prev_short, cur_short);
                ++turn_trans;
            }
            prev_long.swap(cur_long);
            prev_short.swap(cur_short);
            have_prev = true;
        }
        pos = end;
    }
    if (periods == 0) return false;
    out.periods = periods;
    out.rows = rows_used;
    out.rank_ic_ppm = static_cast<int64_t>(std::llround(ic_sum / periods * 1000000.0L));
    out.hit_ppm = ic_hits * 1000000 / periods;
    {
        const long double mean = ic_sum / static_cast<long double>(periods);
        long double var = 0;
        for (long double x : ic_list) var += (x - mean) * (x - mean);
        var /= static_cast<long double>(periods);
        const long double sd = var > 0 ? std::sqrt(static_cast<double>(var)) : 0.0L;
        out.ic_std_ppm = static_cast<int64_t>(std::llround(sd * 1000000.0L));
        out.ic_ir_milli = sd > 1e-9L ? static_cast<int64_t>(std::llround(mean / sd * 1000.0L)) : 0;
    }
    {
        int64_t wins = 0;
        int64_t gross_profit = 0, gross_loss = 0;
        for (int64_t r : ls_net_rets) {
            if (r > 0) {
                ++wins;
                gross_profit += r;
            } else if (r < 0) {
                gross_loss += -r;
            }
        }
        out.win_ppm = wins * 1000000 / periods;
        out.pnl_ratio_milli = gross_loss > 0 ? gross_profit * 1000 / gross_loss : 0;
    }
    if (turn_trans > 0) {
        out.long_turnover_ppm = long_turn_sum / turn_trans;
        out.short_turnover_ppm = short_turn_sum / turn_trans;
        out.ls_turnover_ppm = (out.long_turnover_ppm + out.short_turnover_ppm) / 2;
    }
    for (int g = 0; g < out.groups; ++g) out.group_mean_ppm[g] = group_sum[g] / periods;
    int64_t ls_gross_mean = 0;
    for (int64_t r : ls_net_rets) ls_gross_mean += r + out.fee_ppm;
    ls_gross_mean /= periods;
    int64_t lg_sum = 0, sg_sum = 0;
    for (int g = static_cast<int>(out.groups) - static_cast<int>(out.long_groups); g < out.groups; ++g)
        lg_sum += out.group_mean_ppm[g];
    for (int g = 0; g < out.short_groups; ++g) sg_sum += out.group_mean_ppm[g];
    out.long_mean_ppm = lg_sum / out.long_groups;
    out.short_mean_ppm = sg_sum / out.short_groups;
    out.ls_mean_ppm = ls_gross_mean - out.fee_ppm;
    out.long_total_ppm = cross_comp(long_rets);
    std::vector<int64_t> ls_gross_rets;
    ls_gross_rets.reserve(ls_net_rets.size());
    for (int64_t r : ls_net_rets) ls_gross_rets.push_back(r + out.fee_ppm);
    out.ls_total_ppm = cross_comp(ls_gross_rets);
    out.ls_net_total_ppm = cross_comp(ls_net_rets);
    out.cost_total_ppm = out.fee_ppm * periods;

    std::vector<int64_t> eq_track;
    std::vector<int64_t> curve_ts;
    eq_track.reserve(ls_net_rets.size());
    long double eq = 1000000.0L;
    for (std::size_t i = 0; i < ls_net_rets.size(); ++i) {
        eq *= (1.0L + static_cast<long double>(ls_net_rets[i]) / 1000000.0L);
        const int64_t e = static_cast<int64_t>(std::llround(eq));
        eq_track.push_back(e);
        curve_ts.push_back(ts_list[i]);
    }
    if (!eq_track.empty()) {
        std::vector<int64_t> bench(eq_track.size(), 1000000);
        std::vector<int64_t> ts_arr = curve_ts;
        (void)summarize(ts_arr.data(), eq_track.data(), bench.data(), static_cast<int>(eq_track.size()), 1000000,
                        out.report);
        const int total = static_cast<int>(eq_track.size());
        out.curve_n = total < 512 ? total : 512;
        int64_t peak = 1000000;
        for (int k = 0; k < out.curve_n; ++k) {
            const int idx = out.curve_n > 1 ? static_cast<int>((static_cast<int64_t>(k) * (total - 1)) / (out.curve_n - 1)) : 0;
            const int64_t e = eq_track[static_cast<std::size_t>(idx)];
            if (e > peak) peak = e;
            out.curve[k].ts_us = curve_ts[static_cast<std::size_t>(idx)];
            out.curve[k].equity = e;
            out.curve[k].benchmark = 1000000;
            out.curve[k].dd_ppm = peak > 0 && e < peak ? (peak - e) * 1000000 / peak : 0;
        }
    }
    out.ok = true;
    std::snprintf(out.note, sizeof out.note, "cross-section periods=%lld rows=%lld groups=%u",
                  static_cast<long long>(periods), static_cast<long long>(rows_used),
                  static_cast<unsigned>(out.groups));
    return true;
}

// Loads a panel CSV with a header. Required columns: ts_us, name, factor,
// fwd_ret_ppm; optional: industry, size_bucket. Rows are returned sorted by
// (ts_us, name). Bounded to max_rows.
inline bool load_panel_csv(const char* path, std::vector<PanelRow>& out, char* err, int err_cap,
                           std::size_t max_rows = 200000) noexcept {
    out.clear();
    if (!path || !path[0]) return false;
    std::FILE* f = std::fopen(path, "r");
    if (!f) {
        if (err && err_cap > 0) std::snprintf(err, static_cast<std::size_t>(err_cap), "panel open failed");
        return false;
    }
    char line[1024];
    int col_ts = -1, col_name = -1, col_fac = -1, col_fwd = -1, col_ind = -1, col_sz = -1;
    bool header = false;
    while (std::fgets(line, sizeof line, f)) {
        const char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == 0 || *p == '\n' || *p == '\r' || *p == '#') continue;
        auto split = [](const char* s) {
            std::vector<std::string> cols;
            while (true) {
                const char* comma = std::strchr(s, ',');
                const char* e = comma ? comma : s + std::strlen(s);
                while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) --e;
                cols.emplace_back(s, static_cast<std::size_t>(e > s ? e - s : 0));
                if (!comma) break;
                s = comma + 1;
            }
            return cols;
        };
        std::vector<std::string> cols = split(line);
        if (!header) {
            header = true;
            for (int i = 0; i < static_cast<int>(cols.size()); ++i) {
                const std::string& c = cols[static_cast<std::size_t>(i)];
                if (c == "ts_us" || c == "ts") col_ts = i;
                else if (c == "name" || c == "symbol") col_name = i;
                else if (c == "factor" || c == "value") col_fac = i;
                else if (c == "fwd_ret_ppm" || c == "forward_ret_ppm" || c == "fwd_ret") col_fwd = i;
                else if (c == "industry") col_ind = i;
                else if (c == "size_bucket" || c == "size") col_sz = i;
            }
            if (col_ts < 0 || col_name < 0 || col_fac < 0 || col_fwd < 0) {
                std::fclose(f);
                if (err && err_cap > 0) std::snprintf(err, static_cast<std::size_t>(err_cap), "panel missing columns");
                return false;
            }
            continue;
        }
        if (col_ts >= static_cast<int>(cols.size()) || col_fac >= static_cast<int>(cols.size()) ||
            col_fwd >= static_cast<int>(cols.size()))
            continue;
        bool ok = false;
        PanelRow r{};
        r.ts_us = ref_split_i64(cols[static_cast<std::size_t>(col_ts)], ok);
        if (!ok) continue;
        r.name = static_cast<uint32_t>(ref_split_i64(cols[static_cast<std::size_t>(col_name)], ok));
        if (!ok) continue;
        r.factor = ref_split_i64(cols[static_cast<std::size_t>(col_fac)], ok);
        if (!ok) continue;
        r.fwd_ret_ppm = ref_split_i64(cols[static_cast<std::size_t>(col_fwd)], ok);
        if (!ok) continue;
        if (col_ind >= 0 && col_ind < static_cast<int>(cols.size()))
            r.industry = static_cast<int16_t>(ref_split_i64(cols[static_cast<std::size_t>(col_ind)], ok));
        if (col_sz >= 0 && col_sz < static_cast<int>(cols.size()))
            r.size_bucket = static_cast<int16_t>(ref_split_i64(cols[static_cast<std::size_t>(col_sz)], ok));
        out.push_back(r);
        if (out.size() >= max_rows) break;
    }
    std::fclose(f);
    if (out.empty()) {
        if (err && err_cap > 0) std::snprintf(err, static_cast<std::size_t>(err_cap), "panel empty");
        return false;
    }
    std::sort(out.begin(), out.end(), [](const PanelRow& a, const PanelRow& b) {
        if (a.ts_us != b.ts_us) return a.ts_us < b.ts_us;
        return a.name < b.name;
    });
    return true;
}

}  // namespace trading_study
