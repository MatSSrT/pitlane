// Model checks for cold-path bar indicators: OHLC volatility estimators,
// Amihud illiquidity, Corwin-Schultz spread, volatility cone percentiles and
// CSV loading.

#include "study/bar_indicators.hpp"

#include <cmath>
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
bool near(long double a, long double b, long double tol) { return std::fabs(a - b) <= tol; }

std::vector<trading_study::BarRow> make_series(const char* sym, int n, long double base) {
    using namespace trading_study;
    std::vector<BarRow> rows;
    const int64_t t0 = bar_date_to_us("20240102", false);
    long double px = base;
    for (int i = 0; i < n; ++i) {
        BarRow r{};
        r.ts_us = t0 + static_cast<int64_t>(i) * 86400000000ll;
        std::snprintf(r.symbol, sizeof r.symbol, "%s", sym);
        const long double ret = 0.01L * std::sin(static_cast<long double>(i) * 0.7L) +
                                (i % 5 == 0 ? 0.008L : -0.004L);
        const long double o = px;
        const long double c = px * (1.0L + ret);
        r.open = o;
        r.close = c;
        r.high = (o > c ? o : c) * (1.01L + 0.002L * std::fabs(std::sin(static_cast<long double>(i) * 0.3L)));
        r.low = (o < c ? o : c) * (0.99L - 0.002L * std::fabs(std::cos(static_cast<long double>(i) * 0.4L)));
        r.volume = 1000.0L + static_cast<long double>(i) * 10.0L;
        r.amount = 1000000.0L + static_cast<long double>(i) * 1000.0L;
        r.has_amount = true;
        rows.push_back(r);
        px = c;
    }
    return rows;
}

void test_dates() {
    using namespace trading_study;
    const int64_t a = bar_date_to_us("20240102", false);
    check(a == 1704153600000000ll, "date yyyymmdd");
    check(bar_date_to_us("2024-01-02", false) == a, "date iso");
    check(bar_date_to_us("1704153600000000", true) == a, "timestamp passthrough");
    check(bar_date_to_us("bad", false) == 0, "date invalid rejected");
}

void test_indicators() {
    using namespace trading_study;
    std::vector<BarRow> rows = make_series("A", 40, 100.0L);
    const std::vector<BarRow> b = make_series("B", 26, 50.0L);
    rows.insert(rows.end(), b.begin(), b.end());

    BarIndicatorSpec spec{};
    spec.window = 10;
    spec.n_horizons = 3;
    spec.horizons[0] = 5;
    spec.horizons[1] = 10;
    spec.horizons[2] = 20;
    BarIndicatorResult out{};
    check(bar_indicators_compute(rows, spec, out) && out.ok, "compute ok");
    check(out.rows == 66 && out.symbols_total == 2 && out.n_symbols == 2, "compute counts");
    check(std::strcmp(out.syms[0].symbol, "A") == 0 && out.syms[0].bars == 40, "compute first symbol sorted");
    const SymbolIndicators& s = out.syms[0];
    check(s.c2c_vol > 0 && s.parkinson_vol > 0 && s.garman_klass_vol > 0 && s.rogers_satchell_vol > 0 &&
              s.yang_zhang_vol > 0,
          "vol estimators positive");
    check(s.vol_rank_ppm >= 0 && s.vol_rank_ppm <= 1000000, "vol rank bounded");

    // Independent reference for Parkinson, Garman-Klass, RS and Yang-Zhang.
    const int n = 40;
    const int w = spec.window;
    const int start = n - w;
    const long double ln2 = std::log(2.0L);
    long double pk_sum = 0, gk_sum = 0, rs_sum = 0;
    long double y_xs = 0, y_ys = 0, y_xs2 = 0, y_ys2 = 0, y_rs = 0;
    int yx = 0, yy = 0;
    for (int i = start; i < n; ++i) {
        const auto& r = rows[static_cast<std::size_t>(i)];
        const long double hl = std::log(r.high / r.low);
        const long double co = std::log(r.close / r.open);
        pk_sum += hl * hl / (4.0L * ln2);
        gk_sum += 0.5L * hl * hl - (2.0L * ln2 - 1.0L) * co * co;
        rs_sum += std::log(r.high / r.close) * std::log(r.high / r.open) +
                  std::log(r.low / r.close) * std::log(r.low / r.open);
        if (i > 0) {
            const auto& pr = rows[static_cast<std::size_t>(i - 1)];
            const long double x = std::log(r.open / pr.close);
            y_xs += x;
            y_xs2 += x * x;
            ++yx;
        }
        const long double y = std::log(r.close / r.open);
        y_ys += y;
        y_ys2 += y * y;
        ++yy;
        y_rs += std::log(r.high / r.close) * std::log(r.high / r.open) +
                std::log(r.low / r.close) * std::log(r.low / r.open);
    }
    const long double ppy = spec.periods_per_year;
    check(near(s.parkinson_vol, std::sqrt(pk_sum / w * ppy), 1e-9L), "parkinson formula");
    check(near(s.garman_klass_vol, std::sqrt(gk_sum / w * ppy), 1e-9L), "garman-klass formula");
    check(near(s.rogers_satchell_vol, std::sqrt(rs_sum / w * ppy), 1e-9L), "rogers-satchell formula");
    const long double var_x = (y_xs2 - y_xs * y_xs / yx) / (yx - 1);
    const long double var_y = (y_ys2 - y_ys * y_ys / yy) / (yy - 1);
    const long double k = spec.alpha / (1.0L + spec.alpha + (w + 1.0L) / (w - 1.0L));
    const long double yz = std::sqrt((var_x + k * var_y + (1.0L - k) * (y_rs / w)) * ppy);
    check(near(s.yang_zhang_vol, yz, 1e-9L), "yang-zhang formula");

    // Amihud reference over the last window returns.
    long double am_sum = 0;
    int am_n = 0;
    for (int i = start; i < n; ++i) {
        const auto& r = rows[static_cast<std::size_t>(i)];
        const auto& pr = rows[static_cast<std::size_t>(i - 1)];
        const long double lr = std::log(r.close / pr.close);
        am_sum += std::fabs(lr) / r.amount;
        ++am_n;
    }
    check(s.amihud_basis == 1 && near(s.amihud, am_sum / am_n * 1000000.0L, 1e-9L), "amihud formula");
    const auto& last = rows[static_cast<std::size_t>(n - 1)];
    check(near(s.amplitude_ppm, (last.high - last.low) / last.low * 1000000.0L, 1e-6L), "amplitude");
    check(s.corwin_schultz_ppm >= 0 && s.corwin_schultz_ppm <= 1000000.0L, "corwin-schultz bounded");

    check(s.n_cone == 3, "cone count");
    for (int i = 0; i < s.n_cone; ++i) {
        const auto& c = s.cone[i];
        check(c.horizon == spec.horizons[i] && c.current >= c.min - 1e-12L && c.current <= c.max + 1e-12L &&
                  c.min <= c.p25 && c.p25 <= c.median && c.median <= c.p75 && c.p75 <= c.max &&
                  c.percentile_ppm >= 0 && c.percentile_ppm <= 1000000,
              "cone bounds/order");
    }

    // Symbol filter and max-symbol truncation.
    BarIndicatorSpec filt = spec;
    std::snprintf(filt.symbol_filter, sizeof filt.symbol_filter, "B");
    BarIndicatorResult fout{};
    check(bar_indicators_compute(rows, filt, fout) && fout.ok && fout.n_symbols == 1 &&
              std::strcmp(fout.syms[0].symbol, "B") == 0 && fout.syms[0].bars == 26,
          "symbol filter");
    BarIndicatorSpec cap = spec;
    cap.max_symbols = 1;
    BarIndicatorResult cout{};
    check(bar_indicators_compute(rows, cap, cout) && cout.n_symbols == 1 && cout.symbols_total == 2 &&
              std::strstr(cout.note, "truncated") != nullptr,
          "max symbols cap");
    BarIndicatorSpec bad = spec;
    bad.window = 1;
    BarIndicatorResult bout{};
    check(!bar_indicators_compute(rows, bad, bout), "invalid window rejected");
    bad = spec;
    bad.horizons[0] = 1;
    check(!bar_indicators_compute(rows, bad, bout), "invalid horizon rejected");
    bad = spec;
    std::snprintf(bad.symbol_filter, sizeof bad.symbol_filter, "ZZZ");
    check(!bar_indicators_compute(rows, bad, bout), "missing filter rejected");
}

void test_loader() {
    using namespace trading_study;
    const char* path = "bar_indicator_test.csv";
    std::FILE* f = std::fopen(path, "w");
    check(f != nullptr, "tmp csv open");
    if (!f) return;
    std::fputs("date,symbol,open,high,low,close,volume,amount\n"
               "20240102,ABC,10.0,10.5,9.8,10.2,1000,10200\n"
               "badrow,ABC,10,10,9,10,1,1\n"
               "20240103,ABC,10.2,10.8,10.0,10.6,1200,12720\n",
               f);
    std::fclose(f);
    std::vector<BarRow> rows;
    int64_t skipped = 0;
    char err[64]{};
    check(load_bar_csv(path, rows, err, sizeof err, 100, &skipped) && rows.size() == 2 && skipped == 1,
          "bar csv loader rows");
    if (rows.size() == 2) {
        check(std::strcmp(rows[0].symbol, "ABC") == 0 && rows[0].ts_us == 1704153600000000ll &&
                  near(rows[0].close, 10.2L, 1e-9L) && rows[0].has_amount && near(rows[0].amount, 10200.0L, 1e-6L),
              "bar csv first row");
        check(rows[1].ts_us > rows[0].ts_us && near(rows[1].open, 10.2L, 1e-9L), "bar csv second row");
    }
    f = std::fopen(path, "w");
    if (f) {
        std::fputs("date,symbol,open,high,low\n20240102,ABC,10,11,9\n", f);
        std::fclose(f);
    }
    check(!load_bar_csv(path, rows, err, sizeof err), "bar csv missing columns rejected");
    std::remove(path);
}

}  // namespace

int main() {
    test_dates();
    test_indicators();
    test_loader();
    if (g_fails != 0) {
        std::fprintf(stderr, "bar indicator checks failed: %d\n", g_fails);
        return 1;
    }
    std::printf("bar indicator checks ok\n");
    return 0;
}
