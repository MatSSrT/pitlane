// Cold-path option analytics: generalized Black-Scholes-Merton pricing and
// Greeks, implied volatility, and synthetic forward / implied carry from
// put-call parity. No live trading or matching code uses this module.

#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>

namespace trading_study {

struct OptionInputs {
    bool call{true};
    long double spot{0};
    long double strike{0};
    long double ttm_years{0};
    long double rate{0};   // continuous risk-free rate
    long double carry{0};  // continuous dividend / cost-of-carry yield
    long double vol{0};
};

struct OptionOutputs {
    bool ok{false};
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

// Evaluates price, Greeks, and model synthetic forward for a European option
// with continuous carry q (set spot=forward, carry=rate for futures options).
inline bool option_eval(const OptionInputs& in, OptionOutputs& out) noexcept {
    out = OptionOutputs{};
    if (!option_valid(in)) return false;
    const long double S = in.spot;
    const long double K = in.strike;
    const long double T = in.ttm_years;
    const long double r = in.rate;
    const long double q = in.carry;
    const long double df_r = std::exp(-r * T);
    const long double df_q = std::exp(-q * T);
    const long double sqrtT = std::sqrt(T);
    out.synthetic_fwd = S * std::exp((r - q) * T);
    out.intrinsic = in.call ? (S * df_q - K * df_r > 0 ? S * df_q - K * df_r : 0.0L)
                            : (K * df_r - S * df_q > 0 ? K * df_r - S * df_q : 0.0L);
    if (in.vol <= 0) {
        out.price = out.intrinsic;
        out.time_value = 0;
        out.delta = in.call ? (S * df_q > K * df_r ? df_q : 0.0L) : (S * df_q < K * df_r ? -df_q : 0.0L);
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
    if (in.call) {
        out.price = disc_s * nd1 - disc_k * nd2;
        out.delta = df_q * nd1;
        out.theta = -(disc_s * pdf1 * v) / (2.0L * sqrtT) - r * disc_k * nd2 + q * disc_s * nd1;
        out.rho = K * T * df_r * nd2;
    } else {
        out.price = disc_k * option_norm_cdf(-d2) - disc_s * option_norm_cdf(-d1);
        out.delta = df_q * (nd1 - 1.0L);
        out.theta = -(disc_s * pdf1 * v) / (2.0L * sqrtT) + r * disc_k * option_norm_cdf(-d2) -
                    q * disc_s * option_norm_cdf(-d1);
        out.rho = -K * T * df_r * option_norm_cdf(-d2);
    }
    out.gamma = df_q * pdf1 / (S * vst);
    out.vega = disc_s * pdf1 * sqrtT;
    out.time_value = out.price - out.intrinsic;
    out.iv = v;
    out.ok = std::isfinite(static_cast<double>(out.price));
    return out.ok;
}

// Solves implied volatility for a European option price using bisection on a
// bounded vol grid. Returns price/IV/Greeks with ok=false if outside bounds.
inline bool option_implied(const OptionInputs& in, long double market_price, OptionOutputs& out) noexcept {
    out = OptionOutputs{};
    if (!option_valid(in) || market_price < 0 || !std::isfinite(static_cast<double>(market_price))) return false;
    const long double S = in.spot, K = in.strike, T = in.ttm_years, r = in.rate, q = in.carry;
    const long double df_r = std::exp(-r * T);
    const long double df_q = std::exp(-q * T);
    const long double intrinsic = in.call ? (S * df_q - K * df_r > 0 ? S * df_q - K * df_r : 0.0L)
                                          : (K * df_r - S * df_q > 0 ? K * df_r - S * df_q : 0.0L);
    const long double upper = in.call ? S * df_q : K * df_r;
    if (market_price + 1e-12L < intrinsic || market_price > upper + 1e-9L) {
        std::snprintf(out.note, sizeof out.note, "price outside no-arbitrage bounds");
        return false;
    }
    long double lo = 1e-4L, hi = 5.0L;
    bool below_lower = false;
    OptionInputs probe = in;
    OptionOutputs po{};
    probe.vol = hi;
    if (!option_eval(probe, po)) return false;
    if (market_price > po.price) {
        std::snprintf(out.note, sizeof out.note, "implied vol above 500%%");
        return false;
    }
    probe.vol = lo;
    option_eval(probe, po);
    if (market_price <= po.price) {
        hi = lo;
        below_lower = market_price < po.price;
    }
    for (int i = 0; i < 100 && hi > lo; ++i) {
        const long double mid = 0.5L * (lo + hi);
        probe.vol = mid;
        if (!option_eval(probe, po)) return false;
        if (po.price < market_price) lo = mid;
        else hi = mid;
    }
    probe.vol = 0.5L * (lo + hi);
    if (!option_eval(probe, out)) return false;
    if (below_lower) std::snprintf(out.note, sizeof out.note, "implied vol below 0.01%%");
    out.price = market_price;
    out.iv = probe.vol;
    out.time_value = market_price - intrinsic;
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
