// Model checks for cold-path option pricing, Greeks, implied volatility,
// put-call parity forward and ATM IV aggregation.

#include "study/option_analytics.hpp"

#include <cmath>
#include <cstdio>

namespace {
int g_fails = 0;
void check(bool cond, const char* what) {
    if (cond) return;
    std::fprintf(stderr, "fail: %s\n", what);
    ++g_fails;
}
bool near(long double a, long double b, long double tol) { return std::fabs(a - b) <= tol; }

trading_study::OptionInputs base(bool call) {
    trading_study::OptionInputs in{};
    in.call = call;
    in.spot = 100;
    in.strike = 100;
    in.ttm_years = 1.0L;
    in.rate = 0.05L;
    in.carry = 0.02L;
    in.vol = 0.2L;
    return in;
}

void test_pricing_and_greeks() {
    using namespace trading_study;
    OptionOutputs c{}, p{};
    check(option_eval(base(true), c) && c.ok, "call price");
    check(option_eval(base(false), p) && p.ok, "put price");
    const long double parity = base(true).spot * std::exp(-base(true).carry * base(true).ttm_years) -
                               base(true).strike * std::exp(-base(true).rate * base(true).ttm_years);
    check(near(c.price - p.price, parity, 1e-8L), "put-call parity");
    check(c.price > 0 && p.price > 0 && c.delta > 0 && c.delta < 1 && p.delta < 0 && p.delta > -1,
          "call/put delta bounds");
    check(c.gamma > 0 && p.gamma > 0 && c.vega > 0 && p.vega > 0, "gamma/vega positive");
    check(near(c.gamma, p.gamma, 1e-12L) && near(c.vega, p.vega, 1e-10L), "gamma/vega parity");
    check(c.time_value > 0 && p.time_value > 0, "time value positive");
    OptionOutputs invalid{};
    check(!option_eval(OptionInputs{}, invalid), "invalid input rejected");

    // Finite-difference checks for the main Greeks.
    const long double hs = 0.01L;
    OptionInputs up = base(true), dn = base(true);
    up.spot += hs;
    dn.spot -= hs;
    OptionOutputs cu{}, cd{};
    option_eval(up, cu);
    option_eval(dn, cd);
    const long double fd_delta = (cu.price - cd.price) / (2 * hs);
    check(near(c.delta, fd_delta, 1e-4L), "delta finite difference");
    const long double fd_gamma = (cu.price - 2 * c.price + cd.price) / (hs * hs);
    check(near(c.gamma, fd_gamma, 1e-4L), "gamma finite difference");

    OptionInputs vu = base(true), vd = base(true);
    vu.vol += 1e-4L;
    vd.vol -= 1e-4L;
    OptionOutputs cvu{}, cvd{};
    option_eval(vu, cvu);
    option_eval(vd, cvd);
    const long double fd_vega = (cvu.price - cvd.price) / 2e-4L;
    check(near(c.vega, fd_vega, 1e-2L), "vega finite difference");

    OptionInputs tu = base(true), td = base(true);
    tu.ttm_years += 1e-4L;
    td.ttm_years -= 1e-4L;
    OptionOutputs ctu{}, ctd{};
    option_eval(tu, ctu);
    option_eval(td, ctd);
    const long double fd_theta = -(ctu.price - ctd.price) / 2e-4L;
    check(near(c.theta, fd_theta, 1e-2L), "theta finite difference");

    OptionInputs ru = base(true), rd = base(true);
    ru.rate += 1e-4L;
    rd.rate -= 1e-4L;
    OptionOutputs cru{}, crd{};
    option_eval(ru, cru);
    option_eval(rd, crd);
    const long double fd_rho = (cru.price - crd.price) / 2e-4L;
    check(near(c.rho, fd_rho, 1e-2L), "rho finite difference");

    // Zero-vol edge returns discounted intrinsic.
    OptionInputs z = base(true);
    z.vol = 0;
    OptionOutputs cz{};
    check(option_eval(z, cz) && near(cz.price, cz.intrinsic, 1e-12L), "zero vol intrinsic");
}

void test_implied_and_parity() {
    using namespace trading_study;
    const long double vols[] = {0.08L, 0.2L, 0.55L};
    const long double strikes[] = {80, 100, 125};
    for (int ci = 0; ci < 2; ++ci) {
        for (long double k : strikes) {
            for (long double v : vols) {
                OptionInputs in = base(ci == 0);
                in.strike = k;
                in.vol = v;
                OptionOutputs po{}, io{};
                check(option_eval(in, po), "iv base eval");
                check(option_implied(in, po.price, io), "implied solve");
                check(io.ok && near(io.iv, v, 2e-4L), "implied vol roundtrip");
                check(near(io.delta, po.delta, 1e-4L) && near(io.gamma, po.gamma, 1e-6L), "implied greeks");
            }
        }
    }
    // Out-of-bounds prices are rejected.
    OptionOutputs bad{};
    OptionInputs in = base(true);
    in.vol = 0.2L;
    OptionOutputs po{};
    option_eval(in, po);
    check(!option_implied(in, -1, bad), "negative price rejected");
    check(!option_implied(in, po.price * 20.0L, bad), "price above upper bound rejected");

    // Put-call parity recovers the synthetic forward and carry.
    OptionInputs c = base(true), p = base(false);
    OptionOutputs co{}, po2{};
    option_eval(c, co);
    option_eval(p, po2);
    long double fwd = 0, carry = 0;
    char note[64]{};
    check(option_parity_forward(co.price, po2.price, c.strike, c.rate, c.ttm_years, c.spot, fwd, carry, note,
                                sizeof note),
          "parity forward");
    const long double model_fwd = c.spot * std::exp((c.rate - c.carry) * c.ttm_years);
    check(near(fwd, model_fwd, 1e-6L), "parity forward equals model forward");
    check(near(carry, c.carry, 1e-6L), "parity implied carry");
    check(!option_parity_forward(-1, 1, 100, 0.02L, 1, 100, fwd, carry, note, sizeof note), "parity invalid");

    long double atm = 0;
    const long double ks[] = {95, 100, 105};
    const long double ivs[] = {0.25L, 0.20L, 0.22L};
    check(option_atm_iv(ks, ivs, 3, 101.0L, atm) && near(atm, 0.21L, 1e-9L), "atm iv nearest average");
    check(!option_atm_iv(ks, ivs, 0, 100, atm), "atm iv empty");
}

}  // namespace

int main() {
    test_pricing_and_greeks();
    test_implied_and_parity();
    if (g_fails != 0) {
        std::fprintf(stderr, "option model checks failed: %d\n", g_fails);
        return 1;
    }
    std::printf("option model checks ok\n");
    return 0;
}
