// Cold-path option analytics: generalized Black-Scholes-Merton and CRR
// binomial pricing (European and American exercise), Greeks, implied
// volatility, and synthetic forward / implied carry from put-call parity.
// No live trading or matching code uses this module.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

namespace trading_study {

struct OptionInputs {
    bool call{true};
    long double spot{0};
    long double strike{0};
    long double ttm_years{0};
    long double rate{0};   // continuous risk-free rate
    long double carry{0};  // continuous dividend / cost-of-carry yield
    long double vol{0};
    bool american{false};  // true: CRR binomial tree with early exercise
    int steps{200};        // binomial steps (clamped to 16..1024)
};

struct OptionOutputs {
    bool ok{false};
    bool american{false};
    int steps{0};
    long double price{0};
    long double intrinsic{0};
    long double time_value{0};
    long double iv{0};
    long double delta{0};
    long double gamma{0};
    long double vega{0};   // per 1.0 change in volatility
    long double theta{0};  // per year
    long double rho{0};    // per 1.0 change in rate
    long double synthetic_fwd{0};
    long double implied_carry{0};
    long double implied_carry_ok{0};
    long double early_exercise_premium{0};
    char note[48]{};
};

inline long double option_norm_cdf(long double x) noexcept {
    return 0.5L * std::erfc(-x / std::sqrt(2.0L));
}
inline long double option_norm_pdf(long double x) noexcept {
    static const long double kInvSqrt2Pi = 0.39894228040143267794L;
    return kInvSqrt2Pi * std::exp(-0.5L * x * x);
}

inline bool option_valid(const OptionInputs& in) noexcept {
    return in.spot > 0 && in.strike > 0 && in.ttm_years > 0 && in.ttm_years <= 200.0L &&
           std::isfinite(static_cast<double>(in.spot)) && std::isfinite(static_cast<double>(in.strike)) &&
           std::isfinite(static_cast<double>(in.rate)) && std::isfinite(static_cast<double>(in.carry)) &&
           in.rate > -1.0L && in.carry > -1.0L && std::fabs(in.rate) < 5.0L && std::fabs(in.carry) < 5.0L &&
           in.vol >= 0 && in.vol <= 10.0L;
}

inline int option_clamp_steps(int steps) noexcept {
    if (steps <= 0) return 200;
    if (steps < 16) return 16;
    if (steps > 1024) return 1024;
    return steps;
}

// Intrinsic value and no-arbitrage upper bound: immediate exercise value for
// American options, discounted forward intrinsic for European options.
inline void option_bounds(const OptionInputs& in, long double& intrinsic, long double& upper) noexcept {
    const long double S = in.spot;
    const long double K = in.strike;
    const long double T = in.ttm_years;
    const long double df_r = std::exp(-in.rate * T);
    const long double df_q = std::exp(-in.carry * T);
    if (in.american) {
        intrinsic = in.call ? std::max(0.0L, S - K) : std::max(0.0L, K - S);
        upper = in.call ? S : K;
    } else {
        const long double fwd_int = in.call ? S * df_q - K * df_r : K * df_r - S * df_q;
        intrinsic = fwd_int > 0 ? fwd_int : 0.0L;
        upper = in.call ? S * df_q : K * df_r;
    }
}

// Cox-Ross-Rubinstein binomial tree with continuous carry. Optionally returns
// tree-consistent delta and gamma from the first two levels.
inline bool option_binomial(const OptionInputs& in, int steps, long double& price, long double* delta,
                            long double* gamma) noexcept {
    price = 0;
    if (delta) *delta = 0;
    if (gamma) *gamma = 0;
    if (!option_valid(in) || in.vol <= 0) return false;
    const int N = option_clamp_steps(steps);
    const long double S = in.spot;
    const long double K = in.strike;
    const long double T = in.ttm_years;
    const long double r = in.rate;
    const long double q = in.carry;
    const long double v = in.vol;
    const long double dt = T / static_cast<long double>(N);
    const long double sq = std::sqrt(dt);
    long double u = std::exp(v * sq);
    long double d = 1.0L / u;
    long double p = (std::exp((r - q) * dt) - d) / (u - d);
    if (!(p > 0.0L && p < 1.0L) || !std::isfinite(static_cast<double>(p))) {
        // Jarrow-Rudd fallback: equal probabilities and drift-adjusted nodes
        // keep the tree valid when |r-q| dominates a small volatility.
        const long double drift = (r - q - 0.5L * v * v) * dt;
        u = std::exp(drift + v * sq);
        d = std::exp(drift - v * sq);
        p = 0.5L;
    }
    const long double log_u = std::log(u);
    const long double log_d = std::log(d);
    const long double step_ratio = u / d;
    const long double disc = std::exp(-r * dt);
    std::vector<long double> val(static_cast<std::size_t>(N + 1));
    {
        long double st = S * std::exp(static_cast<long double>(N) * log_d);
        for (int j = 0; j <= N; ++j) {
            val[static_cast<std::size_t>(j)] = in.call ? std::max(0.0L, st - K) : std::max(0.0L, K - st);
            st *= step_ratio;
        }
    }
    long double f_dd = 0, f_ud = 0, f_uu = 0, f_d = 0, f_u = 0;
    for (int i = N - 1; i >= 0; --i) {
        long double st = in.american ? S * std::exp(static_cast<long double>(i) * log_d) : 0.0L;
        for (int j = 0; j <= i; ++j) {
            const long double cont = disc * (p * val[static_cast<std::size_t>(j + 1)] +
                                             (1.0L - p) * val[static_cast<std::size_t>(j)]);
            if (in.american) {
                const long double ex = in.call ? std::max(0.0L, st - K) : std::max(0.0L, K - st);
                val[static_cast<std::size_t>(j)] = cont > ex ? cont : ex;
                st *= step_ratio;
            } else {
                val[static_cast<std::size_t>(j)] = cont;
            }
        }
        if (i == 2) {
            f_dd = val[0];
            f_ud = val[1];
            f_uu = val[2];
        } else if (i == 1) {
            f_d = val[0];
            f_u = val[1];
        }
    }
    price = val[0];
    if (delta) {
        const long double s_u = S * u;
        const long double s_d = S * d;
        *delta = (f_u - f_d) / (s_u - s_d);
        if (gamma) {
            const long double s_uu = S * u * u;
            const long double s_ud = S * u * d;
            const long double s_dd = S * d * d;
            const long double du = (f_uu - f_ud) / (s_uu - s_ud);
            const long double dd = (f_ud - f_dd) / (s_ud - s_dd);
            *gamma = (du - dd) / (s_u - s_d);
        }
    }
    return std::isfinite(static_cast<double>(price));
}

// Price-only evaluation used by the implied-volatility bisection.
inline bool option_price_only(const OptionInputs& in, long double& price, long double& intrinsic) noexcept {
    price = 0;
    intrinsic = 0;
    if (!option_valid(in)) return false;
    long double upper = 0;
    option_bounds(in, intrinsic, upper);
    (void)upper;
    if (in.vol <= 0) {
        price = intrinsic;
        return true;
    }
    if (in.american) return option_binomial(in, option_clamp_steps(in.steps), price, nullptr, nullptr);
    const long double S = in.spot;
    const long double K = in.strike;
    const long double T = in.ttm_years;
    const long double r = in.rate;
    const long double q = in.carry;
    const long double df_r = std::exp(-r * T);
    const long double df_q = std::exp(-q * T);
    const long double sqrtT = std::sqrt(T);
    const long double vst = in.vol * sqrtT;
    const long double d1 = (std::log(S / K) + (r - q + 0.5L * in.vol * in.vol) * T) / vst;
    const long double d2 = d1 - vst;
    const long double disc_s = S * df_q;
    const long double disc_k = K * df_r;
    if (in.call) price = disc_s * option_norm_cdf(d1) - disc_k * option_norm_cdf(d2);
    else price = disc_k * option_norm_cdf(-d2) - disc_s * option_norm_cdf(-d1);
    return std::isfinite(static_cast<double>(price));
}

// Evaluates price, Greeks, and model synthetic forward for a European or
// American option with continuous carry q (set spot=forward, carry=rate for
// futures options).
inline bool option_eval(const OptionInputs& in, OptionOutputs& out) noexcept {
    out = OptionOutputs{};
    if (!option_valid(in)) return false;
    const int steps = option_clamp_steps(in.steps);
    out.american = in.american;
    out.steps = in.american ? steps : 0;
    const long double S = in.spot;
    const long double K = in.strike;
    const long double T = in.ttm_years;
    const long double r = in.rate;
    const long double q = in.carry;
    const long double df_r = std::exp(-r * T);
    const long double df_q = std::exp(-q * T);
    const long double sqrtT = std::sqrt(T);
    out.synthetic_fwd = S * std::exp((r - q) * T);
    long double intrinsic = 0, upper = 0;
    option_bounds(in, intrinsic, upper);
    (void)upper;
    out.intrinsic = intrinsic;
    if (in.vol <= 0) {
        out.price = out.intrinsic;
        out.time_value = 0;
        if (in.american) {
            out.delta = in.call ? (S > K ? 1.0L : 0.0L) : (S < K ? -1.0L : 0.0L);
        } else {
            out.delta = in.call ? (S * df_q > K * df_r ? df_q : 0.0L) : (S * df_q < K * df_r ? -df_q : 0.0L);
        }
        out.ok = true;
        std::snprintf(out.note, sizeof out.note, "zero vol intrinsic");
        return true;
    }
    const long double v = in.vol;
    const long double vst = v * sqrtT;
    const long double d1 = (std::log(S / K) + (r - q + 0.5L * v * v) * T) / vst;
    const long double d2 = d1 - vst;
    const long double nd1 = option_norm_cdf(d1);
    const long double nd2 = option_norm_cdf(d2);
    const long double pdf1 = option_norm_pdf(d1);
    const long double disc_s = S * df_q;
    const long double disc_k = K * df_r;
    long double bsm_price = 0, bsm_delta = 0, bsm_theta = 0, bsm_rho = 0;
    if (in.call) {
        bsm_price = disc_s * nd1 - disc_k * nd2;
        bsm_delta = df_q * nd1;
        bsm_theta = -(disc_s * pdf1 * v) / (2.0L * sqrtT) - r * disc_k * nd2 + q * disc_s * nd1;
        bsm_rho = K * T * df_r * nd2;
    } else {
        bsm_price = disc_k * option_norm_cdf(-d2) - disc_s * option_norm_cdf(-d1);
        bsm_delta = df_q * (nd1 - 1.0L);
        bsm_theta = -(disc_s * pdf1 * v) / (2.0L * sqrtT) + r * disc_k * option_norm_cdf(-d2) -
                    q * disc_s * option_norm_cdf(-d1);
        bsm_rho = -K * T * df_r * option_norm_cdf(-d2);
    }
    const long double gamma = df_q * pdf1 / (S * vst);
    const long double vega = disc_s * pdf1 * sqrtT;
    if (!in.american) {
        out.price = bsm_price;
        out.delta = bsm_delta;
        out.gamma = gamma;
        out.vega = vega;
        out.theta = bsm_theta;
        out.rho = bsm_rho;
        out.time_value = out.price - out.intrinsic;
        out.iv = v;
        out.ok = std::isfinite(static_cast<double>(out.price));
        return out.ok;
    }

    long double amer_price = 0, tree_delta = 0, tree_gamma = 0;
    if (!option_binomial(in, steps, amer_price, &tree_delta, &tree_gamma)) {
        std::snprintf(out.note, sizeof out.note, "binomial tree failed");
        return false;
    }
    auto px_at = [&](long double s_, long double t_, long double r_, long double q_, long double v_) noexcept {
        OptionInputs p = in;
        p.spot = s_;
        p.ttm_years = t_;
        p.rate = r_;
        p.carry = q_;
        p.vol = v_;
        long double pr = 0;
        if (!option_binomial(p, steps, pr, nullptr, nullptr)) return 0.0L;
        return pr;
    };
    const long double hv = std::max(1e-4L, v * 1e-2L);
    long double v_lo = v - hv;
    if (v_lo < 1e-5L) v_lo = 1e-5L;
    const long double vega_a =
        (px_at(S, T, r, q, v + hv) - px_at(S, T, r, q, v_lo)) / (v + hv - v_lo);
    const long double ht = std::max(1e-5L, std::min(1e-3L, T * 1e-2L));
    long double theta_a = 0;
    if (T > ht * 2.0L) theta_a = -(px_at(S, T + ht, r, q, v) - px_at(S, T - ht, r, q, v)) / (2.0L * ht);
    else theta_a = -(px_at(S, T + ht, r, q, v) - amer_price) / ht;
    const long double hr = 1e-4L;
    const long double rho_a = (px_at(S, T, r + hr, q, v) - px_at(S, T, r - hr, q, v)) / (2.0L * hr);

    out.price = amer_price;
    out.delta = tree_delta;
    out.gamma = tree_gamma;
    out.vega = vega_a;
    if (out.vega < 0 && out.vega > -1e-6L) out.vega = 0;
    out.theta = theta_a;
    out.rho = rho_a;
    out.time_value = amer_price - out.intrinsic;
    if (out.time_value < 0) out.time_value = 0;
    out.early_exercise_premium = amer_price > bsm_price ? amer_price - bsm_price : 0.0L;
    out.iv = v;
    out.ok = std::isfinite(static_cast<double>(out.price));
    return out.ok;
}

// Solves implied volatility for a European or American option price using
// bisection on a bounded vol grid. Returns price/IV/Greeks with ok=false if
// outside no-arbitrage bounds.
inline bool option_implied(const OptionInputs& in, long double market_price, OptionOutputs& out) noexcept {
    out = OptionOutputs{};
    if (!option_valid(in) || market_price < 0 || !std::isfinite(static_cast<double>(market_price))) return false;
    long double intrinsic = 0, upper = 0;
    option_bounds(in, intrinsic, upper);
    if (market_price + 1e-12L < intrinsic || market_price > upper + 1e-9L) {
        std::snprintf(out.note, sizeof out.note, "price outside no-arbitrage bounds");
        return false;
    }
    long double lo = 1e-4L, hi = 5.0L;
    bool below_lower = false;
    OptionInputs probe = in;
    long double p_hi = 0, p_lo = 0, intr = 0;
    probe.vol = hi;
    if (!option_price_only(probe, p_hi, intr)) return false;
    if (market_price > p_hi) {
        std::snprintf(out.note, sizeof out.note, "implied vol above 500%%");
        return false;
    }
    probe.vol = lo;
    if (!option_price_only(probe, p_lo, intr)) return false;
    if (market_price <= p_lo) {
        hi = lo;
        below_lower = market_price < p_lo;
    }
    for (int i = 0; i < 100 && hi > lo; ++i) {
        const long double mid = 0.5L * (lo + hi);
        probe.vol = mid;
        long double pm = 0;
        if (!option_price_only(probe, pm, intr)) return false;
        if (pm < market_price) lo = mid;
        else hi = mid;
    }
    probe.vol = 0.5L * (lo + hi);
    if (!option_eval(probe, out)) return false;
    if (below_lower) std::snprintf(out.note, sizeof out.note, "implied vol below 0.01%%");
    out.price = market_price;
    out.iv = probe.vol;
    out.time_value = market_price - out.intrinsic;
    return true;
}

// Synthetic forward and implied carry from call/put parity:
//   C - P = e^{-rT} (F - K)  =>  F = K + (C - P) e^{rT}
//   q = r - ln(F / spot) / T when spot > 0.
inline bool option_parity_forward(long double call_px, long double put_px, long double strike, long double rate,
                                  long double ttm_years, long double spot, long double& forward,
                                  long double& implied_carry, char* note, int note_cap) noexcept {
    forward = 0;
    implied_carry = 0;
    if (call_px < 0 || put_px < 0 || strike <= 0 || ttm_years <= 0 || ttm_years > 200.0L ||
        !std::isfinite(static_cast<double>(call_px)) || !std::isfinite(static_cast<double>(put_px))) {
        if (note && note_cap > 0) std::snprintf(note, static_cast<std::size_t>(note_cap), "invalid parity inputs");
        return false;
    }
    forward = strike + (call_px - put_px) * std::exp(rate * ttm_years);
    if (forward <= 0) {
        if (note && note_cap > 0) std::snprintf(note, static_cast<std::size_t>(note_cap), "non-positive forward");
        return false;
    }
    if (spot > 0) implied_carry = rate - std::log(forward / spot) / ttm_years;
    return true;
}

// ATM implied volatility from nearest-strike call/put prices when both IV are
// available; returns average of nearest OTM/ATM leg IVs in the vector.
inline bool option_atm_iv(const long double* strikes, const long double* ivs, int n, long double forward,
                          long double& atm_iv) noexcept {
    atm_iv = 0;
    if (!strikes || !ivs || n <= 0 || forward <= 0) return false;
    int best = -1;
    long double best_dist = std::numeric_limits<long double>::max();
    for (int i = 0; i < n; ++i) {
        if (!std::isfinite(static_cast<double>(ivs[i])) || ivs[i] <= 0) continue;
        const long double d = std::fabs(strikes[i] - forward);
        if (d < best_dist) {
            best_dist = d;
            best = i;
        }
    }
    if (best < 0) return false;
    // Average the two closest strikes around the forward when available.
    int second = -1;
    long double second_dist = std::numeric_limits<long double>::max();
    for (int i = 0; i < n; ++i) {
        if (i == best || !std::isfinite(static_cast<double>(ivs[i])) || ivs[i] <= 0) continue;
        const long double d = std::fabs(strikes[i] - forward);
        if (d < second_dist) {
            second_dist = d;
            second = i;
        }
    }
    if (second >= 0 && strikes[best] != strikes[second]) atm_iv = 0.5L * (ivs[best] + ivs[second]);
    else atm_iv = ivs[best];
    return true;
}

}  // namespace trading_study
