// Tick-to-trade check for the standalone multi-process supervisor topology:
// MD gateway shard -> engine role (flow/risk/OMS) -> TD gateway shard.
// All probe code is compiled only with PITLANE_LATENCY_PROBES.

#include "pitlane/time/cycle.hpp"
#include "pitlane/time/t2t_stats.hpp"
#include "t2t_probe.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sched.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

bool write_file(const std::string& path, const std::string& text) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f)
        return false;
    std::fputs(text.c_str(), f);
    std::fclose(f);
    return true;
}

void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

uint64_t median_of(std::vector<uint64_t> vals) {
    if (vals.empty())
        return 0;
    std::sort(vals.begin(), vals.end());
    return vals[vals.size() / 2];
}

int read_cpu_int(const char* pattern, int cpu) {
    char path[160];
    std::snprintf(path, sizeof path, pattern, cpu);
    std::FILE* f = std::fopen(path, "r");
    if (!f)
        return -1;
    int v = -1;
    if (std::fscanf(f, "%d", &v) != 1)
        v = -1;
    std::fclose(f);
    return v;
}

// Keep the supervisor and all role processes on one physical package so the
// shared rings and probe stay on a single NUMA node. All role processes share
// the mask: on a shared host, letting the scheduler place/migrate busy roles
// across package cores is faster than pinning each role to a single core.
std::string pin_to_one_package() {
    const long ncpu = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 3)
        return {};
    cpu_set_t set;
    CPU_ZERO(&set);
    int cores[64];
    int ncores = 0;
    int added = 0;
    std::string picked;
    for (int cpu = 0; cpu < ncpu && cpu < 256 && added < 16; ++cpu) {
        const int pkg = read_cpu_int("/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
        const int core = read_cpu_int("/sys/devices/system/cpu/cpu%d/topology/core_id", cpu);
        if (pkg != 0 || core < 0)
            continue;
        bool seen = false;
        for (int i = 0; i < ncores; ++i) {
            if (cores[i] == core) {
                seen = true;
                break;
            }
        }
        if (seen)
            continue;
        if (ncores < 64)
            cores[ncores++] = core;
        CPU_SET(static_cast<size_t>(cpu), &set);
        if (!picked.empty())
            picked += ",";
        picked += std::to_string(cpu);
        ++added;
    }
    if (added < 3) {
        // Virtualized hosts often expose each vCPU as its own fake package, so
        // the package filter above finds fewer than three cores. Use every
        // online CPU in that case instead of an arbitrary four-CPU subset, so
        // busy roles and background work are not forced onto the same vCPUs.
        CPU_ZERO(&set);
        picked.clear();
        const int limit = ncpu < 16 ? static_cast<int>(ncpu) : 16;
        for (int cpu = 0; cpu < limit; ++cpu) {
            CPU_SET(static_cast<size_t>(cpu), &set);
            if (!picked.empty())
                picked += ",";
            picked += std::to_string(cpu);
        }
        added = limit;
    }
    if (added >= 3)
        (void)::sched_setaffinity(0, sizeof set, &set);
    return picked;
}

std::string tail_file(const std::string& path, size_t max_bytes) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        return {};
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    const long start = sz > static_cast<long>(max_bytes) ? sz - static_cast<long>(max_bytes) : 0;
    std::fseek(f, start, SEEK_SET);
    std::string out(static_cast<size_t>(sz - start), '\0');
    if (!out.empty())
        (void)std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <pitlane_trading binary>\n", argv[0]);
        return 2;
    }
    const char* bin = argv[1];

    char dir[] = "/tmp/pitlane_t2t_mp_XXXXXX";
    if (!::mkdtemp(dir)) {
        std::fprintf(stderr, "mkdtemp failed: %s\n", std::strerror(errno));
        return 1;
    }
    const std::string root = dir;
    (void)::mkdir((root + "/work").c_str(), 0755);
    const std::string probe_path = root + "/probe.bin";
    const std::string log_path = root + "/run.log";
    const std::string ops_path = root + "/ops.conf";
    const std::string gw_path = root + "/gateways.conf";
    const std::string acc_path = root + "/accounts.conf";
    const std::string inst_path = root + "/instruments.conf";
    const std::string conf_path = root + "/t2t.conf";

    const int pfd = ::open(probe_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (pfd < 0)
        return 1;
    if (::ftruncate(pfd, static_cast<off_t>(sizeof(trading_t2t::Probe))) != 0) {
        ::close(pfd);
        return 1;
    }
    void* pmem = ::mmap(nullptr, sizeof(trading_t2t::Probe), PROT_READ | PROT_WRITE, MAP_SHARED, pfd, 0);
    ::close(pfd);
    if (pmem == MAP_FAILED)
        return 1;
    std::memset(pmem, 0, sizeof(trading_t2t::Probe));
    auto* probe = static_cast<trading_t2t::Probe*>(pmem);
    probe->magic = trading_t2t::kProbeMagic;
    probe->version = trading_t2t::kProbeVersion;
    probe->sample_cap = trading_t2t::kProbeSamples;

    const bool wrote = write_file(ops_path, "port = 0\n") &&
                       write_file(gw_path, "gateway = t2t-md md paper t2t-live 1 live\n"
                                           "gateway = t2t-td td paper t2t-live 1 live\n") &&
                       write_file(acc_path, "account = t2t-live T2T astock CNY 1000000000 live\n") &&
                       write_file(inst_path, "instrument = T2T astock CNY 1 1 0 0 lot=1 min_qty=1 gw=t2t-td\n") &&
                       write_file(conf_path, "mode = live\n"
                                             "instruments = T2T\n"
                                             "gateway_processes = 1\n"
                                             "strategy_spawn = 0\n"
                                             "strategy = remote\n"
                                             "work_dir = " +
                                                 root +
                                                 "/work\n"
                                                 "order_qty = 1\n"
                                                 "strategy_qty = 1\n"
                                                 "buy_px_x10000 = 999999999\n"
                                                 "max_spread_x10000 = 500\n"
                                                 "min_order_gap_us = 0\n"
                                                 "max_live_orders = 64\n"
                                                 "connect_timeout_s = 5\n"
                                                 "cash = 1000000000\n"
                                                 "capital = 1000000000\n");
    if (!wrote) {
        std::fprintf(stderr, "failed to write config under %s\n", root.c_str());
        return 1;
    }

    const std::string pin_cpus = pin_to_one_package();
    const pid_t child = ::fork();
    if (child < 0) {
        std::fprintf(stderr, "fork failed: %s\n", std::strerror(errno));
        return 1;
    }
    if (child == 0) {
        (void)::setpgid(0, 0);
        ::setenv("PITLANE_T2T_PROBE_FILE", probe_path.c_str(), 1);
        ::setenv("PITLANE_T2T_ORDER_ON_QUOTE", "1", 1);
        ::setenv("PITLANE_T2T_QUOTE_GAP_US", "200", 1);
        (void)std::freopen(log_path.c_str(), "w", stdout);
        (void)std::freopen(log_path.c_str(), "w", stderr);
        char* const args[] = {
            const_cast<char*>(bin),
            const_cast<char*>("--mp"),
            const_cast<char*>("--restart"),
            const_cast<char*>("--reset-desk"),
            const_cast<char*>("--ops-conf"),
            const_cast<char*>(ops_path.c_str()),
            const_cast<char*>(conf_path.c_str()),
            nullptr,
        };
        ::execv(bin, args);
        _exit(127);
    }
    (void)::setpgid(child, child);

    constexpr uint32_t kBatches = 5;
    constexpr uint32_t kSamplesPerBatch = 2000;
    constexpr uint32_t kTarget = kBatches * kSamplesPerBatch;
    constexpr uint32_t kWarmup = 10000;
    std::printf("t2t_meta scenario=t2t pinned_cpus=%s\n", pin_cpus.c_str());
    bool reached = false;
    bool child_exited = false;
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    while (std::chrono::steady_clock::now() < deadline) {
        const uint32_t n = probe->sample_count.load(std::memory_order_acquire);
        if (n >= kTarget + kWarmup) {
            reached = true;
            break;
        }
        const pid_t wr = ::waitpid(child, &status, WNOHANG);
        if (wr == child || (wr < 0 && errno == ECHILD)) {
            child_exited = true;
            break;
        }
        sleep_ms(20);
    }

    if (!child_exited) {
        (void)::kill(-child, SIGINT);
        const auto stop_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < stop_deadline) {
            const pid_t wr = ::waitpid(child, &status, WNOHANG);
            if (wr == child || (wr < 0 && errno == ECHILD)) {
                child_exited = true;
                break;
            }
            sleep_ms(20);
        }
        if (!child_exited) {
            (void)::kill(-child, SIGKILL);
            (void)::waitpid(child, &status, 0);
            child_exited = true;
        }
    }

    const uint32_t raw_count = probe->sample_count.load(std::memory_order_acquire);
    const uint32_t stored = std::min(raw_count, trading_t2t::kProbeSamples);
    const uint32_t first = stored > kWarmup ? kWarmup : stored;
    const uint32_t sends = probe->send_count.load(std::memory_order_acquire);
    const uint32_t fails = probe->fail_count.load(std::memory_order_acquire);
    const uint32_t quotes = probe->quote_count.load(std::memory_order_acquire);

    pitlane::CycleScale scale{};
    (void)pitlane::cycle_warm(scale, 50);
    std::vector<uint64_t> samples;
    samples.reserve(stored > first ? stored - first : 0);
    for (uint32_t i = first; i < stored; ++i) {
        const uint64_t cyc = probe->samples[i].load(std::memory_order_relaxed);
        uint64_t ns = 0;
        if (pitlane::scale_ns(scale, cyc, ns) && ns > 0)
            samples.push_back(ns);
    }

    if (samples.size() < kTarget) {
        std::fprintf(stderr,
                     "fail: insufficient measured samples (%zu/%u, raw=%u warmup=%u quotes=%u sends=%u fails=%u "
                     "status=%d)\n",
                     samples.size(), kTarget, raw_count, kWarmup, quotes, sends, fails,
                     WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        const std::string t = tail_file(log_path, 4000);
        if (!t.empty())
            std::fprintf(stderr, "%s\n", t.c_str());
        return 1;
    }

    std::vector<pitlane::T2TStats> batches;
    batches.reserve(kBatches);
    std::vector<uint64_t> p50s, p90s, p99s, p999s, raw_p999s, maxs, stalls;
    size_t total_body = 0;
    bool ordered = true;
    for (uint32_t b = 0; b < kBatches; ++b) {
        const uint32_t begin = b * kSamplesPerBatch;
        std::vector<uint64_t> part(samples.begin() + begin, samples.begin() + begin + kSamplesPerBatch);
        pitlane::T2TStats st = pitlane::t2t_stats(part.data(), part.size());
        std::printf("t2t_report scenario=t2t stage=batch batch=%u n=%zu body=%zu p50=%llu p90=%llu "
                    "p99=%llu p999=%llu raw_p999=%llu max=%llu stalls=%llu\n",
                    b, st.n, st.body, static_cast<unsigned long long>(st.p50),
                    static_cast<unsigned long long>(st.p90), static_cast<unsigned long long>(st.p99),
                    static_cast<unsigned long long>(st.p999), static_cast<unsigned long long>(st.raw_p999),
                    static_cast<unsigned long long>(st.max), static_cast<unsigned long long>(st.stalls));
        p50s.push_back(st.p50);
        p90s.push_back(st.p90);
        p99s.push_back(st.p99);
        p999s.push_back(st.p999);
        raw_p999s.push_back(st.raw_p999);
        maxs.push_back(st.max);
        stalls.push_back(st.stalls);
        total_body += st.body;
        if (!st.ordered)
            ordered = false;
        batches.push_back(st);
    }
    const uint64_t p50 = median_of(p50s);
    const uint64_t p90 = median_of(p90s);
    const uint64_t p99 = median_of(p99s);
    const uint64_t p999 = median_of(p999s);
    const uint64_t raw_p999 = median_of(raw_p999s);
    const uint64_t max_ns = median_of(maxs);
    const uint64_t stalls_med = median_of(stalls);
    const uint64_t stalls_all = samples.size() - total_body;

    std::printf(
        "t2t_report scenario=t2t stage=summary n=%u body=%zu p50=%llu p90=%llu p99=%llu p999=%llu "
        "raw_p999=%llu max=%llu stalls=%llu samples=%u warmup=%u batches=%u quotes=%u sends=%u fails=%u "
        "stall_samples=%llu\n",
        kTarget, total_body, static_cast<unsigned long long>(p50), static_cast<unsigned long long>(p90),
        static_cast<unsigned long long>(p99), static_cast<unsigned long long>(p999),
        static_cast<unsigned long long>(raw_p999), static_cast<unsigned long long>(max_ns),
        static_cast<unsigned long long>(stalls_med), kTarget, kWarmup, kBatches, quotes, sends, fails,
        static_cast<unsigned long long>(stalls_all));
    std::fflush(stdout);

    bool ok = true;
    if (!reached) {
        std::fprintf(stderr, "fail: probe did not reach %u samples\n", kTarget + kWarmup);
        ok = false;
    }
    if (total_body * 100 < samples.size() * 75) {
        std::fprintf(stderr, "fail: too many stalls (%llu of %zu)\n", static_cast<unsigned long long>(stalls_all),
                     samples.size());
        ok = false;
    }
    if (!(p50 <= p90 && p90 <= p99 && p99 <= p999 && p999 <= max_ns) || !ordered) {
        std::fprintf(stderr, "fail: percentile ordering\n");
        ok = false;
    }
#ifdef PITLANE_RELAX_LATENCY
    constexpr uint64_t kP99Limit = 50000000;
    constexpr uint64_t kP999Limit = 100000000;
#elif defined(__SANITIZE_ADDRESS__)
    constexpr uint64_t kP99Limit = 50000000;
    constexpr uint64_t kP999Limit = 100000000;
#else
    constexpr uint64_t kP99Limit = 2000;
    constexpr uint64_t kP999Limit = 5000;
#endif
    if (p99 > kP99Limit || p999 > kP999Limit) {
        std::fprintf(stderr, "fail: multiprocess T2T p99=%llu p999=%llu exceeds %llu/%llu ns\n",
                     static_cast<unsigned long long>(p99), static_cast<unsigned long long>(p999),
                     static_cast<unsigned long long>(kP99Limit), static_cast<unsigned long long>(kP999Limit));
        ok = false;
    }
    if (total_body < 500) {
        std::fprintf(stderr, "fail: too few body samples (%zu)\n", total_body);
        ok = false;
    }

    if (!ok) {
        const std::string t = tail_file(log_path, 4000);
        if (!t.empty())
            std::fprintf(stderr, "%s\n", t.c_str());
    }
    ::munmap(pmem, sizeof(trading_t2t::Probe));
    const std::string cmd = "rm -rf '" + root + "'";
    (void)std::system(cmd.c_str());
    return ok ? 0 : 1;
}
