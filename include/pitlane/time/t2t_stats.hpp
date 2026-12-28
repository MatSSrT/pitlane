#pragma once

// Standard tick-to-trade sample summary shared by every T2T measurement path
// (core benchmark, multi-process console benchmark, single-process hot path,
// paper center). Percentiles are nearest-rank on the trimmed body; stalls are
// samples above max(2000 ns, 8 * raw p50).
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace pitlane {

struct T2TStats {
    size_t n{0};
    size_t body{0};
    uint64_t p50{0};
    uint64_t p90{0};
    uint64_t p99{0};
    uint64_t p999{0};
    uint64_t raw_p999{0};
    uint64_t max{0};
    uint64_t stalls{0};
    bool ordered{false};
};

// Nearest-rank percentile on a sorted array: the ceil(numer/denom * n)-th
// smallest sample (1-based), clamped to the end.
inline uint64_t t2t_percentile(const uint64_t* sorted, size_t n, uint64_t numer, uint64_t denom) noexcept {
    if (!sorted || n == 0 || denom == 0) return 0;
    const uint64_t count = static_cast<uint64_t>(n);
    uint64_t need = (count * numer + denom - 1) / denom;
    if (need == 0) need = 1;
    if (need > count) need = count;
    return sorted[static_cast<size_t>(need - 1)];
}

inline uint64_t t2t_stall_cutoff(uint64_t raw_p50) noexcept {
    const uint64_t eight = raw_p50 > UINT64_MAX / 8 ? UINT64_MAX : raw_p50 * 8;
    return std::max<uint64_t>(2000, eight);
}

// Fill metrics from an already sorted body prefix. raw_n is the pre-trim
// sample count and raw_p999 the untrimmed 99.9th percentile.
inline T2TStats t2t_body_stats(const uint64_t* sorted, size_t body, uint64_t raw_p999, size_t raw_n) noexcept {
    T2TStats out;
    out.n = raw_n;
    out.body = body;
    out.stalls = raw_n >= body ? static_cast<uint64_t>(raw_n - body) : 0;
    out.raw_p999 = raw_p999;
    if (!sorted || body == 0) return out;
    out.p50 = t2t_percentile(sorted, body, 1, 2);
    out.p90 = t2t_percentile(sorted, body, 9, 10);
    out.p99 = t2t_percentile(sorted, body, 99, 100);
    out.p999 = t2t_percentile(sorted, body, 999, 1000);
    out.max = sorted[body - 1];
    out.ordered = out.p50 <= out.p90 && out.p90 <= out.p99 && out.p99 <= out.p999 && out.p999 <= out.max;
    return out;
}

// Sort samples in place, trim stalls, and compute the standard metrics.
inline T2TStats t2t_stats(uint64_t* samples, size_t n) noexcept {
    if (!samples || n == 0) return T2TStats{};
    std::sort(samples, samples + n);
    const uint64_t raw_p50 = t2t_percentile(samples, n, 1, 2);
    const uint64_t raw_p999 = t2t_percentile(samples, n, 999, 1000);
    const uint64_t cutoff = t2t_stall_cutoff(raw_p50);
    size_t body = 0;
    for (size_t i = 0; i < n; ++i) {
        if (samples[i] <= cutoff) samples[body++] = samples[i];
    }
    return t2t_body_stats(samples, body, raw_p999, n);
}

}  // namespace pitlane
