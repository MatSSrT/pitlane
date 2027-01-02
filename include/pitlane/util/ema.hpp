#pragma once

#include "pitlane/util/hint.hpp"
#include "pitlane/util/numeric.hpp"

#include <climits>
#include <cstdint>

namespace pitlane {

// Integer EMA with Q16 alpha = 2/(period+1) * 65536, rounded. Fail closed on overflow.

struct IntEma {
    int64_t v{0};
    uint32_t a_q16{0};
    uint8_t primed{0};
};

PITLANE_INLINE bool ema_open(IntEma& e, unsigned period, int64_t seed) noexcept {
    if (unlikely(period == 0)) return false;
    const uint64_t num = 2ull * 65536ull;
    const uint64_t den = static_cast<uint64_t>(period) + 1ull;
    const uint64_t a = (num + den / 2ull) / den;
    if (a == 0 || a > 65536ull) return false;
    e.a_q16 = static_cast<uint32_t>(a);
    e.v = seed;
    e.primed = 1;
    return true;
}

PITLANE_INLINE bool ema_push(IntEma& e, int64_t x) noexcept {
    if (unlikely(!e.primed)) return false;
    // v' = v + trunc(a*(x-v)/65536). Keep the common small-step case on one
    // signed 64-bit multiply with truncation toward zero folded into the
    // shift bias, and fall back to 128-bit only for extreme deltas. This
    // shortens the recurrence's dependency chain without changing any bit.
    const int64_t d = x - e.v;
    const int64_t a = static_cast<int64_t>(e.a_q16);
    int64_t step = 0;
    if (likely(d >= -2147483648ll && d <= 2147483647ll)) {
        const int64_t prod = d * a;
        step = (prod + (prod < 0 ? 65535ll : 0ll)) >> 16;
    } else {
#if defined(__SIZEOF_INT128__)
        __extension__ using I128 = __int128;
        const I128 prod = static_cast<I128>(d) * a;
        const I128 q = (prod + (prod < 0 ? 65535 : 0)) >> 16;
        if (unlikely(q > static_cast<I128>(INT64_MAX) || q < -static_cast<I128>(INT64_MAX))) return false;
        step = static_cast<int64_t>(q);
#else
        const uint64_t ad = d < 0 ? (0ull - static_cast<uint64_t>(d)) : static_cast<uint64_t>(d);
        const Wide prod = mul_wide(ad, e.a_q16);
        uint64_t q = 0;
        if (!div_wide(prod, 65536ull, q)) return false;
        if (unlikely(q > static_cast<uint64_t>(INT64_MAX))) return false;
        const int64_t mag = static_cast<int64_t>(q);
        step = d < 0 ? -mag : mag;
#endif
    }
    int64_t nv = 0;
    if (unlikely(__builtin_add_overflow(e.v, step, &nv))) return false;
    e.v = nv;
    return true;
}
// EMA of mean and of squared deviation proxy. std_out is abs(x - mean) smoothed.
struct IntEmaDev {
    IntEma mean{};
    IntEma absdev{};
};

PITLANE_INLINE bool ema_dev_open(IntEmaDev& d, unsigned period, int64_t seed) noexcept {
    return ema_open(d.mean, period, seed) && ema_open(d.absdev, period, 0);
}

PITLANE_INLINE bool ema_dev_push(IntEmaDev& d, int64_t x, int64_t& std_out) noexcept {
    if (!ema_push(d.mean, x)) return false;
    const int64_t abs_d = x >= d.mean.v ? x - d.mean.v : d.mean.v - x;
    if (!ema_push(d.absdev, abs_d)) return false;
    std_out = d.absdev.v;
    return true;
}

}  // namespace pitlane
