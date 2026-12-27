// Cold-path bar indicator analytics: OHLC volatility estimators (close-to-close,
// Parkinson, Garman-Klass, Rogers-Satchell, Yang-Zhang), Amihud illiquidity,
// Corwin-Schultz high-low spread, amplitude and volatility cone percentiles.
// Deterministic, bounded and never called from live trading threads.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace trading_study {

struct BarRow {
    int64_t ts_us{0};
    char symbol[32]{};
    long double open{0};
    long double high{0};
    long double low{0};
    long double close{0};
    long double prev_close{0};
    long double volume{0};
    long double amount{0};
    bool has_prev{false};
    bool has_amount{false};
};

struct BarIndicatorSpec {
    int window{20};
    long double alpha{0.34L};
    long double periods_per_year{252.0L};
    int horizons[8]{5, 10, 20, 60, 120, 0, 0, 0};
    int n_horizons{5};
    char symbol_filter[32]{};
    int max_symbols{32};
};

struct VolConePoint {
    int horizon{0};
    long double current{0};
    long double min{0};
    long double p25{0};
    long double median{0};
    long double p75{0};
    long double max{0};
    int64_t percentile_ppm{0};
};

struct SymbolIndicators {
    char symbol[32]{};
    int64_t bars{0};
    int64_t first_ts_us{0};
    int64_t last_ts_us{0};
    long double c2c_vol{0};
    long double parkinson_vol{0};
    long double garman_klass_vol{0};
    long double rogers_satchell_vol{0};
    long double yang_zhang_vol{0};
    int64_t vol_rank_ppm{0};
    long double amihud{0};
    uint8_t amihud_basis{0};  // 1 = amount, 2 = volume
    long double corwin_schultz_ppm{0};
    long double amplitude_ppm{0};
    VolConePoint cone[8]{};
    int n_cone{0};
};

struct BarIndicatorResult {
    bool ok{false};
    int64_t rows{0};
    int64_t skipped{0};
    int64_t symbols_total{0};
    int n_symbols{0};
    SymbolIndicators syms[32]{};
    char note[96]{};
};

inline long double bar_nan() noexcept {
    return std::numeric_limits<long double>::quiet_NaN();
}

inline bool bar_is_finite(long double v) noexcept {
    return std::isfinite(static_cast<double>(v));
}

inline int64_t bar_days_from_civil(int y, int m, int d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = static_cast<unsigned>((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

// Converts YYYYMMDD / YYYY-MM-DD to microseconds at UTC midnight. Raw
// microsecond timestamps (>= 12 digits) pass through unchanged.
inline int64_t bar_date_to_us(const char* raw, bool raw_is_ts) noexcept {
    if (!raw) return 0;
    while (*raw == ' ' || *raw == '\t' || *raw == '"') ++raw;
    char buf[40]{};
    std::size_t n = 0;
    while (raw[n] && n + 1 < sizeof buf) {
        buf[n] = raw[n];
        ++n;
    }
    while (n > 0 && (buf[n - 1] == ' ' || buf[n - 1] == '\t' || buf[n - 1] == '"' || buf[n - 1] == '\r' ||
                     buf[n - 1] == '\n'))
        buf[--n] = 0;
    if (n == 0) return 0;
    if (raw_is_ts) {
        char* end = nullptr;
        const long long v = std::strtoll(buf, &end, 10);
        if (end != buf && v > 0) return static_cast<int64_t>(v);
    }
    bool digits = true;
    for (std::size_t i = 0; i < n; ++i) {
        if (buf[i] < '0' || buf[i] > '9') {
            digits = false;
            break;
        }
    }
    if (digits && n >= 12) {
        char* end = nullptr;
        const long long v = std::strtoll(buf, &end, 10);
        return end != buf && v > 0 ? static_cast<int64_t>(v) : 0;
    }
    int y = 0, mo = 0, d = 0;
    if (digits && n == 8) {
        y = (buf[0] - '0') * 1000 + (buf[1] - '0') * 100 + (buf[2] - '0') * 10 + (buf[3] - '0');
        mo = (buf[4] - '0') * 10 + (buf[5] - '0');
        d = (buf[6] - '0') * 10 + (buf[7] - '0');
    } else if (n >= 10 && buf[4] == '-' && buf[7] == '-') {
        auto num = [&](int a, int b) {
            int v = 0;
            for (int i = a; i < b; ++i) {
                if (buf[i] < '0' || buf[i] > '9') return -1;
                v = v * 10 + (buf[i] - '0');
            }
            return v;
        };
        y = num(0, 4);
        mo = num(5, 7);
        d = num(8, 10);
    } else if (n >= 10 && buf[4] == '/' && buf[7] == '/') {
        auto num = [&](int a, int b) {
            int v = 0;
            for (int i = a; i < b; ++i) {
                if (buf[i] < '0' || buf[i] > '9') return -1;
                v = v * 10 + (buf[i] - '0');
            }
            return v;
        };
        y = num(0, 4);
        mo = num(5, 7);
        d = num(8, 10);
    }
    if (y < 1900 || y > 3000 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    return bar_days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400000000ll;
}

inline bool bar_parse_ld(const char* s, long double& out) noexcept {
    if (!s) return false;
    while (*s == ' ' || *s == '\t') ++s;
    if (!*s) return false;
    char* end = nullptr;
    const long double v = std::strtold(s, &end);
    if (end == s || !std::isfinite(static_cast<double>(v))) return false;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
    if (*end != 0) return false;
    out = v;
    return true;
}

inline std::string bar_trim_cell(const char* s, const char* e) noexcept {
    while (s < e && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || *s == '"')) ++s;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n' || e[-1] == '"')) --e;
    return std::string(s, static_cast<std::size_t>(e - s));
}

inline std::string bar_lower(std::string s) noexcept {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// Loads a bar CSV with header. Required columns: symbol/name/code, date/ts_us,
// open, high, low, close; optional prev_close, volume, amount/turnover.
inline bool load_bar_csv(const char* path, std::vector<BarRow>& out, char* err, int err_cap,
                         std::size_t max_rows = 20000, int64_t* skipped_out = nullptr) noexcept {
    out.clear();
    if (skipped_out) *skipped_out = 0;
    if (!path || !path[0]) {
        if (err && err_cap > 0) std::snprintf(err, static_cast<std::size_t>(err_cap), "bar csv path empty");
        return false;
    }
    std::FILE* f = std::fopen(path, "r");
    if (!f) {
        if (err && err_cap > 0) std::snprintf(err, static_cast<std::size_t>(err_cap), "bar csv open failed");
        return false;
    }
    char line[1024];
    int col_sym = -1, col_date = -1, col_open = -1, col_high = -1, col_low = -1, col_close = -1;
    int col_prev = -1, col_vol = -1, col_amt = -1;
    bool header = false;
    bool date_is_ts = false;
    int64_t skipped = 0;
    while (std::fgets(line, sizeof line, f)) {
        const char* p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == 0 || *p == '\n' || *p == '\r' || *p == '#') continue;
        std::vector<std::string> cols;
        const char* s = line;
        while (true) {
            const char* comma = std::strchr(s, ',');
            const char* e = comma ? comma : s + std::strlen(s);
            cols.push_back(bar_trim_cell(s, e));
            if (!comma) break;
            s = comma + 1;
        }
        if (!header) {
            header = true;
            for (int i = 0; i < static_cast<int>(cols.size()); ++i) {
                std::string c = bar_lower(cols[static_cast<std::size_t>(i)]);
                if (i == 0 && c.size() >= 3 && static_cast<unsigned char>(c[0]) == 0xef) c = c.substr(3);
                if (c == "symbol" || c == "name" || c == "code" || c == "ticker" || c == "instrument")
                    col_sym = i;
                else if (c == "ts_us" || c == "ts" || c == "timestamp") {
                    if (col_date < 0) {
                        col_date = i;
                        date_is_ts = true;
                    }
                } else if (c == "date" || c == "day" || c == "trade_date" || c == "tradedate" || c == "datetime") {
                    if (col_date < 0) col_date = i;
                } else if (c == "open") col_open = i;
                else if (c == "high") col_high = i;
                else if (c == "low") col_low = i;
                else if (c == "close") col_close = i;
                else if (c == "prev_close" || c == "preclose" || c == "pre_close" || c == "prevclose") col_prev = i;
                else if (c == "volume" || c == "vol" || c == "qty") col_vol = i;
                else if (c == "amount" || c == "amt" || c == "value") col_amt = i;
                else if (c == "turnover" && col_amt < 0) col_amt = i;
            }
            if (col_sym < 0 || col_date < 0 || col_open < 0 || col_high < 0 || col_low < 0 || col_close < 0) {
                std::fclose(f);
                if (err && err_cap > 0)
                    std::snprintf(err, static_cast<std::size_t>(err_cap), "bar csv missing columns");
                return false;
            }
            continue;
        }
        auto at = [&](int c) -> const char* {
            if (c < 0 || c >= static_cast<int>(cols.size())) return "";
            return cols[static_cast<std::size_t>(c)].c_str();
        };
        BarRow r{};
        const std::string sym = cols[static_cast<std::size_t>(col_sym)];
        if (sym.empty() || sym.size() >= sizeof r.symbol) {
            ++skipped;
            continue;
        }
        std::snprintf(r.symbol, sizeof r.symbol, "%s", sym.c_str());
        r.ts_us = bar_date_to_us(at(col_date), date_is_ts);
        long double o = 0, h = 0, l = 0, c = 0;
        const bool ok = r.ts_us > 0 && bar_parse_ld(at(col_open), o) && bar_parse_ld(at(col_high), h) &&
                        bar_parse_ld(at(col_low), l) && bar_parse_ld(at(col_close), c) && o > 0 && h > 0 &&
                        l > 0 && c > 0 && h >= l;
        if (!ok) {
            ++skipped;
            continue;
        }
        r.open = o;
        r.high = h;
        r.low = l;
        r.close = c;
        long double v = 0;
        if (col_prev >= 0 && bar_parse_ld(at(col_prev), v) && v > 0) {
            r.prev_close = v;
            r.has_prev = true;
        }
        if (col_vol >= 0 && bar_parse_ld(at(col_vol), v) && v >= 0) r.volume = v;
        if (col_amt >= 0 && bar_parse_ld(at(col_amt), v) && v > 0) {
            r.amount = v;
            r.has_amount = true;
        }
        out.push_back(r);
        if (out.size() >= max_rows) break;
    }
    std::fclose(f);
    if (skipped_out) *skipped_out = skipped;
    if (out.empty()) {
        if (err && err_cap > 0) std::snprintf(err, static_cast<std::size_t>(err_cap), "bar csv empty");
        return false;
    }
    return true;
}

// Rolling Yang-Zhang variance series over `horizon` bars using prefix sums.
// Entries with fewer than `horizon` bars are NaN.
inline void bar_yz_series(const std::vector<BarRow>& bars, int horizon, long double alpha,
                          long double periods_per_year, std::vector<long double>& out) noexcept {
    const int n = static_cast<int>(bars.size());
    out.assign(static_cast<std::size_t>(n), bar_nan());
    if (n <= 0 || horizon < 2 || horizon > n) return;
    std::vector<long double> sx(static_cast<std::size_t>(n + 1), 0), sx2(static_cast<std::size_t>(n + 1), 0);
    std::vector<long double> sy(static_cast<std::size_t>(n + 1), 0), sy2(static_cast<std::size_t>(n + 1), 0);
    std::vector<long double> srs(static_cast<std::size_t>(n + 1), 0);
    std::vector<int> cx(static_cast<std::size_t>(n + 1), 0);
    for (int i = 0; i < n; ++i) {
        const BarRow& b = bars[static_cast<std::size_t>(i)];
        long double prev = 0;
        if (i > 0) prev = bars[static_cast<std::size_t>(i - 1)].close;
        else if (b.has_prev) prev = b.prev_close;
        const long double x = (prev > 0 && b.open > 0) ? std::log(b.open / prev) : 0.0L;
        const int hasx = (prev > 0 && b.open > 0) ? 1 : 0;
        const long double y = (b.open > 0 && b.close > 0) ? std::log(b.close / b.open) : 0.0L;
        const long double rs = std::log(b.high / b.close) * std::log(b.high / b.open) +
                               std::log(b.low / b.close) * std::log(b.low / b.open);
        sx[static_cast<std::size_t>(i + 1)] = sx[static_cast<std::size_t>(i)] + (hasx ? x : 0);
        sx2[static_cast<std::size_t>(i + 1)] = sx2[static_cast<std::size_t>(i)] + (hasx ? x * x : 0);
        cx[static_cast<std::size_t>(i + 1)] = cx[static_cast<std::size_t>(i)] + hasx;
        sy[static_cast<std::size_t>(i + 1)] = sy[static_cast<std::size_t>(i)] + y;
        sy2[static_cast<std::size_t>(i + 1)] = sy2[static_cast<std::size_t>(i)] + y * y;
        srs[static_cast<std::size_t>(i + 1)] = srs[static_cast<std::size_t>(i)] + rs;
    }
    const long double h = static_cast<long double>(horizon);
    const long double k =
        horizon > 1 ? alpha / (1.0L + alpha + (h + 1.0L) / (h - 1.0L)) : 0.0L;
    for (int t = horizon - 1; t < n; ++t) {
        const int lo = t + 1 - horizon;
        const int hi = t + 1;
        const int nx = cx[static_cast<std::size_t>(hi)] - cx[static_cast<std::size_t>(lo)];
        const long double wx = sx[static_cast<std::size_t>(hi)] - sx[static_cast<std::size_t>(lo)];
        const long double wx2 = sx2[static_cast<std::size_t>(hi)] - sx2[static_cast<std::size_t>(lo)];
        const long double wy = sy[static_cast<std::size_t>(hi)] - sy[static_cast<std::size_t>(lo)];
        const long double wy2 = sy2[static_cast<std::size_t>(hi)] - sy2[static_cast<std::size_t>(lo)];
        const long double wrs = srs[static_cast<std::size_t>(hi)] - srs[static_cast<std::size_t>(lo)];
        long double var_x = 0;
        if (nx >= 2) {
            var_x = (wx2 - wx * wx / static_cast<long double>(nx)) / static_cast<long double>(nx - 1);
            if (var_x < 0) var_x = 0;
        }
        const long double var_y = (wy2 - wy * wy / h) / (h - 1.0L);
        const long double rs_mean = wrs / h;
        long double var = var_x + k * (var_y > 0 ? var_y : 0.0L) + (1.0L - k) * (rs_mean > 0 ? rs_mean : 0.0L);
        if (var < 0) var = 0;
        out[static_cast<std::size_t>(t)] = std::sqrt(var * periods_per_year);
    }
}

inline int64_t bar_percentile_ppm(const std::vector<long double>& sorted, long double current) noexcept {
    if (sorted.empty()) return 0;
    const std::size_t le =
        static_cast<std::size_t>(std::upper_bound(sorted.begin(), sorted.end(), current) - sorted.begin());
    return static_cast<int64_t>(le) * 1000000 / static_cast<int64_t>(sorted.size());
}

inline long double bar_last_finite(const std::vector<long double>& v) noexcept {
    for (std::size_t i = v.size(); i > 0; --i) {
        if (bar_is_finite(v[i - 1])) return v[i - 1];
    }
    return bar_nan();
}

inline bool bar_indicators_compute(const std::vector<BarRow>& rows, const BarIndicatorSpec& spec,
                                   BarIndicatorResult& out) noexcept {
    out = BarIndicatorResult{};
    const int window = spec.window;
    if (window < 2 || window > 1024 || !(spec.alpha > 0 && spec.alpha <= 1.0L) ||
        !(spec.periods_per_year > 0 && spec.periods_per_year <= 10000.0L) || spec.n_horizons < 0 ||
        spec.n_horizons > 8 || spec.max_symbols < 1 || spec.max_symbols > 32) {
        std::snprintf(out.note, sizeof out.note, "invalid indicator params");
        return false;
    }
    for (int i = 0; i < spec.n_horizons; ++i) {
        if (spec.horizons[i] < 2 || spec.horizons[i] > 512) {
            std::snprintf(out.note, sizeof out.note, "invalid horizon");
            return false;
        }
    }
    if (rows.empty()) {
        std::snprintf(out.note, sizeof out.note, "bar rows empty");
        return false;
    }
    std::vector<BarRow> sorted = rows;
    std::sort(sorted.begin(), sorted.end(), [](const BarRow& a, const BarRow& b) {
        const int c = std::strcmp(a.symbol, b.symbol);
        if (c != 0) return c < 0;
        return a.ts_us < b.ts_us;
    });
    out.rows = static_cast<int64_t>(rows.size());

    const long double ppy = spec.periods_per_year;
    const long double ln2 = std::log(2.0L);
    const long double cs_den = 3.0L - 2.0L * std::sqrt(2.0L);
    bool truncated = false;
    std::size_t pos = 0;
    int64_t distinct = 0;
    while (pos < sorted.size()) {
        std::size_t end = pos + 1;
        while (end < sorted.size() && std::strcmp(sorted[end].symbol, sorted[pos].symbol) == 0) ++end;
        ++distinct;
        const bool want = !spec.symbol_filter[0] || std::strcmp(sorted[pos].symbol, spec.symbol_filter) == 0;
        if (want && out.n_symbols < spec.max_symbols) {
            std::vector<BarRow> group;
            group.reserve(end - pos);
            for (std::size_t i = pos; i < end; ++i) {
                if (!group.empty() && group.back().ts_us == sorted[i].ts_us) group.back() = sorted[i];
                else group.push_back(sorted[i]);
            }
            const int n = static_cast<int>(group.size());
            SymbolIndicators si{};
            std::snprintf(si.symbol, sizeof si.symbol, "%s", group[0].symbol);
            si.bars = n;
            si.first_ts_us = group.front().ts_us;
            si.last_ts_us = group.back().ts_us;

            std::vector<long double> rets(static_cast<std::size_t>(n), bar_nan());
            std::vector<long double> park(static_cast<std::size_t>(n), 0);
            std::vector<long double> gk(static_cast<std::size_t>(n), 0);
            std::vector<long double> rs(static_cast<std::size_t>(n), 0);
            for (int i = 0; i < n; ++i) {
                const BarRow& b = group[static_cast<std::size_t>(i)];
                long double prev = 0;
                if (i > 0) prev = group[static_cast<std::size_t>(i - 1)].close;
                else if (b.has_prev) prev = b.prev_close;
                if (prev > 0) rets[static_cast<std::size_t>(i)] = std::log(b.close / prev);
                const long double hl = std::log(b.high / b.low);
                park[static_cast<std::size_t>(i)] = (hl * hl) / (4.0L * ln2);
                const long double co = std::log(b.close / b.open);
                gk[static_cast<std::size_t>(i)] = 0.5L * hl * hl - (2.0L * ln2 - 1.0L) * co * co;
                rs[static_cast<std::size_t>(i)] =
                    std::log(b.high / b.close) * std::log(b.high / b.open) +
                    std::log(b.low / b.close) * std::log(b.low / b.open);
            }
            const int start = n > window ? n - window : 0;
            // Close-to-close sample volatility over the last `window` returns.
            {
                long double sum = 0, sum2 = 0;
                int cnt = 0;
                for (int i = start; i < n; ++i) {
                    const long double r = rets[static_cast<std::size_t>(i)];
                    if (!bar_is_finite(r)) continue;
                    sum += r;
                    sum2 += r * r;
                    ++cnt;
                }
                if (cnt >= 2) {
                    const long double var =
                        (sum2 - sum * sum / static_cast<long double>(cnt)) / static_cast<long double>(cnt - 1);
                    si.c2c_vol = var > 0 ? std::sqrt(var * ppy) : 0;
                }
            }
            auto mean_range = [&](const std::vector<long double>& v, bool clamp_nonneg) {
                long double sum = 0;
                int cnt = 0;
                for (int i = start; i < n; ++i) {
                    sum += v[static_cast<std::size_t>(i)];
                    ++cnt;
                }
                long double m = cnt > 0 ? sum / cnt : 0;
                if (clamp_nonneg && m < 0) m = 0;
                return m;
            };
            const long double pk = mean_range(park, true);
            const long double g = mean_range(gk, true);
            const long double rsv = mean_range(rs, true);
            si.parkinson_vol = pk > 0 ? std::sqrt(pk * ppy) : 0;
            si.garman_klass_vol = g > 0 ? std::sqrt(g * ppy) : 0;
            si.rogers_satchell_vol = rsv > 0 ? std::sqrt(rsv * ppy) : 0;

            std::vector<long double> yz_win;
            bar_yz_series(group, window, spec.alpha, ppy, yz_win);
            const long double yz_last = bar_last_finite(yz_win);
            si.yang_zhang_vol = bar_is_finite(yz_last) ? yz_last : 0;
            if (bar_is_finite(yz_last)) {
                std::vector<long double> hist;
                hist.reserve(yz_win.size());
                for (long double x : yz_win) {
                    if (bar_is_finite(x)) hist.push_back(x);
                }
                std::sort(hist.begin(), hist.end());
                si.vol_rank_ppm = bar_percentile_ppm(hist, yz_last);
            }

            // Amihud illiquidity: mean(|log return| / amount) * 1e6, falling
            // back to volume when no amount column is available.
            {
                bool has_amt = false, has_vol = false;
                for (int i = start; i < n; ++i) {
                    const BarRow& b = group[static_cast<std::size_t>(i)];
                    if (b.has_amount && b.amount > 0) has_amt = true;
                    if (b.volume > 0) has_vol = true;
                }
                si.amihud_basis = has_amt ? 1 : (has_vol ? 2 : 0);
                long double sum = 0;
                int cnt = 0;
                for (int i = start; i < n; ++i) {
                    const BarRow& b = group[static_cast<std::size_t>(i)];
                    const long double r = rets[static_cast<std::size_t>(i)];
                    if (!bar_is_finite(r)) continue;
                    const long double qty = has_amt ? b.amount : b.volume;
                    if (qty <= 0) continue;
                    sum += std::fabs(r) / qty;
                    ++cnt;
                }
                if (cnt > 0) si.amihud = sum / static_cast<long double>(cnt) * 1000000.0L;
            }

            // Corwin-Schultz two-bar high-low spread estimator, averaged over
            // the last `window` valid observations.
            {
                std::vector<long double> css;
                css.reserve(static_cast<std::size_t>(n));
                for (int i = 1; i < n; ++i) {
                    const BarRow& cur = group[static_cast<std::size_t>(i)];
                    const BarRow& prv = group[static_cast<std::size_t>(i - 1)];
                    const long double hi_cur = std::log(cur.high / cur.low);
                    const long double hi_prv = std::log(prv.high / prv.low);
                    const long double beta = hi_cur * hi_cur + hi_prv * hi_prv;
                    const long double hh = cur.high > prv.high ? cur.high : prv.high;
                    const long double ll = cur.low < prv.low ? cur.low : prv.low;
                    const long double gg = std::log(hh / ll);
                    const long double gamma = gg * gg;
                    const long double alpha_cs =
                        (std::sqrt(2.0L * beta) - std::sqrt(beta)) / cs_den - std::sqrt(gamma / cs_den);
                    long double s_val = 0;
                    const long double e = std::exp(alpha_cs);
                    if (std::isfinite(static_cast<double>(e))) s_val = 2.0L * (e - 1.0L) / (1.0L + e);
                    if (s_val < 0) s_val = 0;
                    if (s_val > 1) s_val = 1;
                    css.push_back(s_val);
                }
                const int cs_start = static_cast<int>(css.size()) > window
                                         ? static_cast<int>(css.size()) - window : 0;
                long double sum = 0;
                int cnt = 0;
                for (int i = cs_start; i < static_cast<int>(css.size()); ++i) {
                    sum += css[static_cast<std::size_t>(i)];
                    ++cnt;
                }
                if (cnt > 0) si.corwin_schultz_ppm = sum / cnt * 1000000.0L;
            }

            {
                const BarRow& last = group.back();
                si.amplitude_ppm = last.low > 0 ? (last.high - last.low) / last.low * 1000000.0L : 0;
            }

            // Volatility cone: rolling Yang-Zhang volatility distribution at
            // each requested horizon, plus the latest percentile rank.
            si.n_cone = 0;
            for (int hi = 0; hi < spec.n_horizons; ++hi) {
                const int horizon = spec.horizons[hi];
                if (horizon > n) continue;
                std::vector<long double> series;
                bar_yz_series(group, horizon, spec.alpha, ppy, series);
                std::vector<long double> hist;
                hist.reserve(series.size());
                for (long double x : series) {
                    if (bar_is_finite(x)) hist.push_back(x);
                }
                const long double cur = bar_last_finite(series);
                if (hist.empty() || !bar_is_finite(cur)) continue;
                std::sort(hist.begin(), hist.end());
                VolConePoint cp{};
                cp.horizon = horizon;
                cp.current = cur;
                const std::size_t m = hist.size();
                cp.min = hist.front();
                cp.max = hist.back();
                cp.p25 = hist[(m - 1) * 25 / 100];
                cp.median = hist[(m - 1) * 50 / 100];
                cp.p75 = hist[(m - 1) * 75 / 100];
                cp.percentile_ppm = bar_percentile_ppm(hist, cur);
                si.cone[si.n_cone++] = cp;
            }
            out.syms[out.n_symbols++] = si;
        } else if (want) {
            truncated = true;
        }
        pos = end;
    }
    out.symbols_total = distinct;
    out.ok = out.n_symbols > 0;
    if (!out.ok) {
        std::snprintf(out.note, sizeof out.note, spec.symbol_filter[0] ? "symbol not found" : "bar rows empty");
        return false;
    }
    if (truncated) std::snprintf(out.note, sizeof out.note, "symbols truncated to %d", spec.max_symbols);
    else
        std::snprintf(out.note, sizeof out.note, "bar indicators window=%d symbols=%d horizons=%d", window,
                      out.n_symbols, spec.n_horizons);
    return true;
}

}  // namespace trading_study
