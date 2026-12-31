// Deterministic MBO replay and L3 order-book mutation/query benchmark.
//
// The default source is the fixed equity_mbo_v1 replay profile (seeded, fixed
// add/cancel/modify/trade mix, bursty arrivals, geometric touch depth). A real
// exchange capture in the native .mbo tape format can be replayed with
// --mbo-tape; the same mutation/query mix and latency accounting are used.

#include "pitlane/book/orderbook.hpp"
#include "pitlane/book/replay_profile.hpp"
#include "pitlane/study/mbo_tape.hpp"
#include "pitlane/study/samepath.hpp"
#include "pitlane/time/cycle.hpp"
#include "pitlane/time/mag.hpp"
#include "pitlane/util/hint.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

volatile uint64_t g_bench_sink = 0;

struct Options {
    std::string tape_path;
    std::string json_path;
    uint32_t instrument{0};
    int64_t events{-1};
    int64_t tick{-1};
    uint64_t seed{pitlane::ReplayProfile::kDefaultSeed};
    int query_per_mut{2};
    int warmup{5000};
    bool allow_rejects{false};
    bool no_gate{false};
    bool tape_roundtrip{true};
    bool quiet{false};
};

void usage() {
    std::printf(
        "usage: pitlane_book_bench [options]\n"
        "  --events N              replay length (default 100000; tape: 0=all)\n"
        "  --seed S                deterministic seed (default 0x7069746c616e6531)\n"
        "  --query-per-mutation Q  query ops per applied mutation (default 2)\n"
        "  --warmup N              untimed prefix (default 5000)\n"
        "  --mbo-tape PATH         replay a native .mbo tape instead of the profile\n"
        "  --instrument N          tape instrument name (0 = first seen)\n"
        "  --tick N                tape tick size in price units (default auto)\n"
        "  --json PATH             write machine-readable results\n"
        "  --allow-rejects         tolerate tape messages rejected by the book\n"
        "  --no-gate               report latency without baseline bounds\n"
        "  --no-tape-roundtrip     skip the synthetic tape write/read self-check\n"
        "  --quiet                 print only the final summary line\n");
}

bool parse_i64(const char* s, int64_t& out) {
    if (!s || !s[0]) return false;
    char* end = nullptr;
    errno = 0;
    const long long v = std::strtoll(s, &end, 0);
    if (errno != 0 || !end || *end != '\0') return false;
    out = static_cast<int64_t>(v);
    return true;
}

bool parse_u64(const char* s, uint64_t& out) {
    if (!s || !s[0]) return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s, &end, 0);
    if (errno != 0 || !end || *end != '\0') return false;
    out = static_cast<uint64_t>(v);
    return true;
}

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto need = [&](const char*& val) {
            if (i + 1 >= argc) return false;
            val = argv[++i];
            return true;
        };
        if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            usage();
            std::exit(0);
        } else if (std::strcmp(a, "--events") == 0) {
            const char* v = nullptr;
            if (!need(v) || !parse_i64(v, o.events)) return false;
        } else if (std::strcmp(a, "--seed") == 0) {
            const char* v = nullptr;
            if (!need(v) || !parse_u64(v, o.seed)) return false;
        } else if (std::strcmp(a, "--query-per-mutation") == 0) {
            const char* v = nullptr;
            int64_t q = 0;
            if (!need(v) || !parse_i64(v, q) || q < 0 || q > 32) return false;
            o.query_per_mut = static_cast<int>(q);
        } else if (std::strcmp(a, "--warmup") == 0) {
            const char* v = nullptr;
            int64_t w = 0;
            if (!need(v) || !parse_i64(v, w) || w < 0) return false;
            o.warmup = static_cast<int>(w > 1000000 ? 1000000 : w);
        } else if (std::strcmp(a, "--mbo-tape") == 0) {
            const char* v = nullptr;
            if (!need(v)) return false;
            o.tape_path = v;
        } else if (std::strcmp(a, "--json") == 0) {
            const char* v = nullptr;
            if (!need(v)) return false;
            o.json_path = v;
        } else if (std::strcmp(a, "--instrument") == 0) {
            const char* v = nullptr;
            uint64_t n = 0;
            if (!need(v) || !parse_u64(v, n)) return false;
            o.instrument = static_cast<uint32_t>(n);
        } else if (std::strcmp(a, "--tick") == 0) {
            const char* v = nullptr;
            if (!need(v) || !parse_i64(v, o.tick) || o.tick <= 0) return false;
        } else if (std::strcmp(a, "--allow-rejects") == 0) {
            o.allow_rejects = true;
        } else if (std::strcmp(a, "--no-gate") == 0) {
            o.no_gate = true;
        } else if (std::strcmp(a, "--no-tape-roundtrip") == 0) {
            o.tape_roundtrip = false;
        } else if (std::strcmp(a, "--quiet") == 0) {
            o.quiet = true;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", a);
            return false;
        }
    }
    return true;
}

struct TapeStats {
    uint64_t ignored_rows{0};
    uint64_t snap_rows{0};
    uint64_t skipped_snaps{0};
    int32_t initial_snap_rows{0};
};

bool load_mbo_tape(const Options& o, std::vector<pitlane::BookEvent>& out, pitlane::ReplaySummary& sum,
                   std::vector<pitlane::BookSnapRow>& initial_snap, uint32_t& instrument, int64_t& tick,
                   TapeStats& ts) {
    pitlane::MboTapeReader reader;
    if (!reader.open(o.tape_path.c_str())) return false;
    pitlane::MboTapeMeta meta{};
    if (!reader.meta(meta) || meta.versions == 0) {
        reader.close();
        return false;
    }
    uint32_t ver = meta.versions;
    uint64_t off = 0;
    pitlane::SameEvent rows[512];
    std::vector<pitlane::BookSnapRow> snap_group;
    uint32_t chosen = o.instrument;
    uint64_t h = 1469598103934665603ull;
    bool first = true;
    int64_t last_ts = 0;
    uint64_t requested = o.events >= 0 ? static_cast<uint64_t>(o.events) : 0;
    while (true) {
        uint32_t got = 0;
        if (!reader.rows(ver, static_cast<uint32_t>(off), 512, rows, 512, got) || got == 0) break;
        off += got;
        for (uint32_t i = 0; i < got; ++i) {
            const pitlane::SameEvent& r = rows[i];
            if (r.kind == static_cast<uint8_t>(pitlane::SameKind::Snap)) {
                if (chosen == 0 && r.name != 0) chosen = r.name;
                if (chosen != 0 && r.name != chosen) continue;
                ++ts.snap_rows;
                if (out.empty() && initial_snap.empty()) {
                    if (r.id == 0 || r.px <= 0 || r.qty <= 0 || (r.side != 1 && r.side != 2)) {
                        // Ignore malformed snapshot rows; the book fails closed.
                    } else {
                        pitlane::BookSnapRow sr{};
                        sr.id = r.id;
                        sr.px = r.px;
                        sr.qty = r.qty;
                        sr.side = r.side;
                        snap_group.push_back(sr);
                    }
                    if (r.last) {
                        initial_snap = snap_group;
                        snap_group.clear();
                    }
                } else if (r.last) {
                    ++ts.skipped_snaps;
                    snap_group.clear();
                }
                continue;
            }
            if (r.kind != static_cast<uint8_t>(pitlane::SameKind::Mbo)) {
                ++ts.ignored_rows;
                continue;
            }
            if (chosen == 0 && r.name != 0) chosen = r.name;
            if (chosen != 0 && r.name != chosen) continue;
            if (requested > 0 && out.size() >= requested) continue;
            if (r.id == 0 || r.px <= 0 || r.qty <= 0 || (r.side != 1 && r.side != 2) || r.act < 1 || r.act > 4) {
                ++ts.ignored_rows;
                continue;
            }
            pitlane::BookEvent e{};
            e.id = r.id;
            e.px = r.px;
            e.qty = r.qty;
            e.ts_us = r.local_us > 0 ? r.local_us : r.exch_us;
            e.side = r.side;
            e.act = r.act;
            out.push_back(e);
            h = pitlane::replay_hash_u64(h, e.id);
            h = pitlane::replay_hash_u64(h, static_cast<uint64_t>(e.px));
            h = pitlane::replay_hash_u64(h, static_cast<uint64_t>(e.qty));
            h = pitlane::replay_hash_u64(h, static_cast<uint64_t>(e.ts_us));
            h = pitlane::replay_hash_u64(h, static_cast<uint64_t>(e.side));
            h = pitlane::replay_hash_u64(h, static_cast<uint64_t>(e.act));
            if (first) {
                sum.first_ts_us = e.ts_us;
                sum.min_px = e.px;
                sum.max_px = e.px;
                first = false;
            }
            if (e.px < sum.min_px) sum.min_px = e.px;
            if (e.px > sum.max_px) sum.max_px = e.px;
            last_ts = e.ts_us;
            switch (e.act) {
            case static_cast<uint8_t>(pitlane::BookAct::Add):
                ++sum.add;
                if (e.side == 1)
                    ++sum.add_bid;
                else
                    ++sum.add_ask;
                break;
            case static_cast<uint8_t>(pitlane::BookAct::Cancel): ++sum.cancel; break;
            case static_cast<uint8_t>(pitlane::BookAct::Modify): ++sum.modify; break;
            case static_cast<uint8_t>(pitlane::BookAct::Trade): ++sum.trade; break;
            default: break;
            }
        }
    }
    reader.close();
    if (chosen == 0) chosen = 1;
    instrument = chosen;
    tick = o.tick > 0 ? o.tick : 1;
    if (o.tick <= 0) {
        int64_t g = 0;
        for (const auto& e : out) {
            const int64_t d = e.px - sum.min_px;
            int64_t a = d >= 0 ? d : -d;
            int64_t b = g;
            while (b) {
                const int64_t t = a % b;
                a = b;
                b = t;
            }
            g = a;
        }
        if (g > 0) tick = g;
    }
    if (out.empty()) return false;
    if (out.size() > 1 && sum.max_px - sum.min_px + 1 > 4096 * tick) {
        std::fprintf(stderr, "tape price span exceeds 4096 ticks at tick=%lld (span=%lld..%lld)\n",
                     static_cast<long long>(tick), static_cast<long long>(sum.min_px),
                     static_cast<long long>(sum.max_px));
        return false;
    }
    sum.events = out.size();
    sum.last_ts_us = last_ts;
    sum.duration_us = sum.last_ts_us - sum.first_ts_us;
    sum.stream_checksum = h;
    sum.final_state_checksum = 0;
    ts.initial_snap_rows = static_cast<int32_t>(initial_snap.size());
    return true;
}

template <class Fn>
inline uint64_t measure_cycles(Fn&& fn) noexcept {
    uint64_t t0 = 0;
    uint64_t t1 = 0;
    const bool ok0 = pitlane::cycles_ordered(t0);
    fn();
    const bool ok1 = pitlane::cycles_ordered(t1);
    if (ok0 && ok1 && t1 >= t0) return t1 - t0;
    return 0;
}

bool calibrate(pitlane::CycleScale& scale) {
    uint64_t c0 = 0;
    uint64_t c1 = 0;
    timespec a{};
    timespec b{};
    if (!pitlane::cycles_ordered(c0) || clock_gettime(CLOCK_MONOTONIC, &a) != 0) return false;
    timespec deadline = a;
    deadline.tv_nsec += 5000000;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    for (;;) {
        timespec now{};
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return false;
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec))
            break;
        pitlane::cpu_relax();
    }
    if (clock_gettime(CLOCK_MONOTONIC, &b) != 0 || !pitlane::cycles_ordered(c1) || c1 <= c0) return false;
    uint64_t ns = 0;
    if (b.tv_nsec >= a.tv_nsec) {
        ns = static_cast<uint64_t>(b.tv_sec - a.tv_sec) * 1000000000ull +
             static_cast<uint64_t>(b.tv_nsec - a.tv_nsec);
    } else {
        ns = static_cast<uint64_t>(b.tv_sec - a.tv_sec - 1) * 1000000000ull +
             static_cast<uint64_t>(1000000000L + b.tv_nsec - a.tv_nsec);
    }
    return pitlane::scale_set(scale, c1 - c0, ns);
}

struct Lat {
    uint64_t n{0};
    uint64_t p50{0};
    uint64_t p99{0};
    uint64_t p999{0};
    uint64_t max{0};
    bool ok{false};
};

void fill_lat(const pitlane::MagHist& h, const pitlane::CycleScale& scale, Lat& out) noexcept {
    pitlane::LatReport r{};
    if (!pitlane::mag_report(h, r)) return;
    out.n = r.n;
    out.ok = pitlane::scale_ns(scale, r.p50, out.p50) && pitlane::scale_ns(scale, r.p99, out.p99) &&
             pitlane::scale_ns(scale, r.p999, out.p999) && pitlane::scale_ns(scale, r.max, out.max);
}

void print_lat(const char* name, const Lat& l, bool quiet) {
    if (quiet) return;
    std::printf("book_op kind=%s n=%llu p50_ns=%llu p99_ns=%llu p999_ns=%llu max_ns=%llu\n", name,
                static_cast<unsigned long long>(l.n), static_cast<unsigned long long>(l.p50),
                static_cast<unsigned long long>(l.p99), static_cast<unsigned long long>(l.p999),
                static_cast<unsigned long long>(l.max));
}

void write_lat_json(std::FILE* f, const char* name, const Lat& l, bool comma) {
    std::fprintf(f, "    \"%s\": {\"n\": %llu, \"p50\": %llu, \"p99\": %llu, \"p999\": %llu, \"max\": %llu}%s\n",
                 name, static_cast<unsigned long long>(l.n), static_cast<unsigned long long>(l.p50),
                 static_cast<unsigned long long>(l.p99), static_cast<unsigned long long>(l.p999),
                 static_cast<unsigned long long>(l.max), comma ? "," : "");
}

bool make_tape_roundtrip(const std::vector<pitlane::BookEvent>& events, uint32_t instrument, int64_t tick,
                         std::vector<pitlane::BookEvent>& loaded, pitlane::ReplaySummary& lsum,
                         std::vector<pitlane::BookSnapRow>& snap) {
    char path[160];
    std::snprintf(path, sizeof path, "/tmp/pitlane_book_bench_%d.mbo", static_cast<int>(::getpid()));
    ::unlink(path);
    pitlane::MboTapeWriter w;
    if (!w.open(path)) return false;
    uint64_t seq = 1;
    bool ok = true;
    for (const auto& e : events) {
        pitlane::MboNote n{};
        n.name = instrument;
        n.venue = 1;
        n.id = e.id;
        n.seq = seq++;
        n.px = e.px;
        n.qty = e.qty;
        n.side = e.side;
        n.act = e.act;
        n.stamp_us = e.ts_us;
        const pitlane::SameEvent se = pitlane::same_mbo(n, e.ts_us, e.ts_us);
        if (!w.append(&se, 1)) {
            ok = false;
            break;
        }
    }
    if (ok && !w.commit()) ok = false;
    w.close();
    if (ok) {
        Options o;
        o.tape_path = path;
        o.instrument = instrument;
        o.tick = tick;
        o.events = -1;
        TapeStats ts;
        lsum = pitlane::ReplaySummary{};
        ok = load_mbo_tape(o, loaded, lsum, snap, o.instrument, o.tick, ts);
    }
    ::unlink(path);
    return ok;
}

// Fixed profile baseline (strict release host). Relaxed/sanitizer runs keep
// the same correctness gates but use generous latency ceilings.
#if defined(PITLANE_RELAX_LATENCY) || defined(PITLANE_SANITIZE) || !defined(NDEBUG)
constexpr uint64_t kMutP99LimitNs = 20000000;
constexpr uint64_t kQueryP99LimitNs = 10000000;
#else
constexpr uint64_t kMutP99LimitNs = 1000;
constexpr uint64_t kQueryP99LimitNs = 500;
#endif

} // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parse_args(argc, argv, o)) {
        usage();
        return 2;
    }

    std::printf("pitlane_book_bench profile=%s\n", pitlane::ReplayProfile::kName);
    pitlane::ReplayProfile prof;
    prof.seed = o.seed;
    prof.events = static_cast<int>(o.events >= 0 ? o.events : 100000);
    if (o.tape_path.empty() && o.events < 0) prof.events = 100000;

    std::vector<pitlane::BookEvent> events;
    pitlane::ReplaySummary sum{};
    std::vector<pitlane::BookSnapRow> initial_snap;
    uint32_t instrument = o.instrument ? o.instrument : 1;
    int64_t tick = o.tick > 0 ? o.tick : 1;
    TapeStats ts{};
    bool synthetic = o.tape_path.empty();
    bool tape_roundtrip_ok = true;
    uint64_t tape_roundtrip_checksum = 0;

    if (synthetic) {
        if (!pitlane::replay_generate(prof, events, sum)) {
            std::fprintf(stderr, "replay profile generation failed\n");
            return 1;
        }
        tick = prof.tick;
        instrument = 1;
        if (!pitlane::replay_profile_valid(prof) || sum.events != static_cast<uint64_t>(prof.events)) {
            std::fprintf(stderr, "replay profile summary invalid\n");
            return 1;
        }
        const uint64_t recomputed = pitlane::replay_stream_checksum(events);
        if (recomputed != sum.stream_checksum) {
            std::fprintf(stderr, "stream checksum mismatch\n");
            return 1;
        }
        if (o.tape_roundtrip) {
            std::vector<pitlane::BookEvent> loaded;
            pitlane::ReplaySummary lsum{};
            std::vector<pitlane::BookSnapRow> snap;
            tape_roundtrip_ok = make_tape_roundtrip(events, instrument, tick, loaded, lsum, snap) &&
                                snap.empty() && loaded.size() == events.size() &&
                                lsum.stream_checksum == sum.stream_checksum &&
                                lsum.add == sum.add && lsum.cancel == sum.cancel &&
                                lsum.modify == sum.modify && lsum.trade == sum.trade;
            tape_roundtrip_checksum = lsum.stream_checksum;
            if (!tape_roundtrip_ok) {
                std::fprintf(stderr, "mbo tape roundtrip failed (loaded=%zu expected=%zu)\n", loaded.size(),
                             events.size());
                return 1;
            }
        }
    } else {
        if (!load_mbo_tape(o, events, sum, initial_snap, instrument, tick, ts)) {
            std::fprintf(stderr, "mbo tape load failed: %s\n", o.tape_path.c_str());
            return 1;
        }
        prof.events = static_cast<int>(events.size());
    }

    pitlane::CycleScale scale{};
    if (!calibrate(scale)) {
        std::fprintf(stderr, "cycle calibration failed\n");
        return 1;
    }

    using Hist = pitlane::MagHist;
    Hist mut_hist[4];
    Hist qry_hist[4];
    Hist mut_all;
    Hist qry_all;
    const char* mut_names[4] = {"add", "modify", "cancel", "trade"};
    const char* qry_names[4] = {"best", "depth", "metrics", "level"};
    uint64_t mut_counts[4] = {};
    uint64_t qry_counts[4] = {};
    uint64_t rejected = 0;
    uint64_t applied = 0;
    uint64_t sink = 1469598103934665603ull;

    pitlane::OrderBook<> book;

    auto run_queries = [&](const pitlane::BookEvent& e, pitlane::ReplayRng& qrng, bool timed, Hist* qh,
                           Hist* qall, uint64_t* counts, uint64_t& s) noexcept {
        for (int qi = 0; qi < o.query_per_mut; ++qi) {
            const uint32_t r = qrng.below(100);
            int kind = 0;
            if (r < 40)
                kind = 0;
            else if (r < 70)
                kind = 1;
            else if (r < 90)
                kind = 2;
            else
                kind = 3;
            const uint8_t side = qrng.below(2) == 0 ? 1 : 2;
            uint64_t cyc = 0;
            if (kind == 0) {
                int64_t px = 0, qty = 0;
                if (timed) {
                    cyc = measure_cycles([&] {
                        (void)book.best(side, px, qty);
                        s = pitlane::replay_hash_u64(s, static_cast<uint64_t>(px) ^ (static_cast<uint64_t>(qty) << 1));
                    });
                } else {
                    (void)book.best(side, px, qty);
                }
            } else if (kind == 1) {
                pitlane::BookLevelView lv[10];
                const int cap = qrng.below(2) == 0 ? 5 : 10;
                int n = 0;
                if (timed) {
                    cyc = measure_cycles([&] {
                        n = book.depth(side, lv, cap);
                        uint64_t h = static_cast<uint64_t>(n);
                        for (int i = 0; i < n; ++i) {
                            h = pitlane::replay_hash_u64(h, static_cast<uint64_t>(lv[i].px));
                            h = pitlane::replay_hash_u64(h, static_cast<uint64_t>(lv[i].qty));
                        }
                        s = pitlane::replay_hash_u64(s, h);
                    });
                } else {
                    n = book.depth(side, lv, cap);
                }
            } else if (kind == 2) {
                pitlane::BookMetrics m{};
                const int cap = qrng.below(2) == 0 ? 5 : 10;
                if (timed) {
                    cyc = measure_cycles([&] {
                        book.metrics(cap, m);
                        s = pitlane::replay_hash_u64(s, static_cast<uint64_t>(m.spread));
                        s = pitlane::replay_hash_u64(s, static_cast<uint64_t>(m.mid_x2));
                        s = pitlane::replay_hash_u64(s, static_cast<uint64_t>(m.imbalance_ppm));
                        s = pitlane::replay_hash_u64(s, static_cast<uint64_t>(m.bid_depth + m.ask_depth));
                    });
                } else {
                    book.metrics(cap, m);
                }
            } else {
                const int64_t off = static_cast<int64_t>(qrng.below(7)) - 3;
                int64_t px = e.px + off * tick;
                if (px <= tick) px = tick;
                int64_t q = 0;
                int32_t ord = 0;
                if (timed) {
                    cyc = measure_cycles([&] {
                        q = book.qty_at(side, px);
                        ord = book.orders_at(side, px);
                        s = pitlane::replay_hash_u64(s, static_cast<uint64_t>(q) ^ (static_cast<uint64_t>(ord) << 1));
                    });
                } else {
                    q = book.qty_at(side, px);
                    ord = book.orders_at(side, px);
                }
            }
            if (timed) {
                if (counts) ++counts[kind];
                if (cyc) {
                    if (qh) qh[kind].add(cyc);
                    if (qall) qall->add(cyc);
                }
            }
        }
    };

    auto setup_book = [&]() {
        book.reset();
        if (!book.set_tick(tick)) return false;
        if (!initial_snap.empty()) {
            if (!book.load(initial_snap.data(), static_cast<int>(initial_snap.size()), tick, 0)) return false;
        }
        return true;
    };

    // Warmup pass: untimed prefix with the same deterministic query stream.
    if (o.warmup > 0) {
        if (!setup_book()) {
            std::fprintf(stderr, "book setup failed during warmup\n");
            return 1;
        }
        pitlane::ReplayRng qrng(prof.seed ^ 0xa5a5a5a5a5a5a5a5ull);
        const int nwarm = o.warmup < static_cast<int>(events.size()) ? o.warmup : static_cast<int>(events.size());
        for (int i = 0; i < nwarm; ++i) {
            const pitlane::BookEvent& e = events[static_cast<std::size_t>(i)];
            (void)book.apply(e);
            run_queries(e, qrng, false, nullptr, nullptr, nullptr, sink);
        }
    }

    // Measured pass.
    if (!setup_book()) {
        std::fprintf(stderr, "book setup failed\n");
        return 1;
    }
    bool timed_ok = true;
    pitlane::ReplayRng qrng(prof.seed ^ 0xa5a5a5a5a5a5a5a5ull);
    const auto wall0 = std::chrono::steady_clock::now();
    for (const auto& e : events) {
        const int cat = static_cast<int>(e.act) - 1;
        bool ok = false;
        const uint64_t cyc = measure_cycles([&] { ok = book.apply(e); });
        if (!ok) {
            ++rejected;
            if (!o.allow_rejects && synthetic) {
                std::fprintf(stderr, "event rejected at apply\n");
                return 1;
            }
            continue;
        }
        ++applied;
        if (cat >= 0 && cat < 4) {
            ++mut_counts[cat];
            if (cyc) {
                mut_hist[cat].add(cyc);
                mut_all.add(cyc);
            }
        }
        run_queries(e, qrng, true, qry_hist, &qry_all, qry_counts, sink);
    }
    const auto wall1 = std::chrono::steady_clock::now();
    const uint64_t duration_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(wall1 - wall0).count());
    g_bench_sink = sink;
    const uint64_t state_checksum = synthetic ? pitlane::replay_state_checksum(book) : 0;
    const bool invariant = book.invariant();

    Lat mut_lat[4];
    Lat qry_lat[4];
    Lat mut_all_lat;
    Lat qry_all_lat;
    for (int i = 0; i < 4; ++i) {
        fill_lat(mut_hist[i], scale, mut_lat[i]);
        fill_lat(qry_hist[i], scale, qry_lat[i]);
    }
    fill_lat(mut_all, scale, mut_all_lat);
    fill_lat(qry_all, scale, qry_all_lat);

    uint64_t mut_total = 0;
    uint64_t qry_total = 0;
    for (int i = 0; i < 4; ++i) {
        mut_total += mut_counts[i];
        qry_total += qry_counts[i];
    }
    const uint64_t total_ops = mut_total + qry_total;
    const uint64_t mut_ppm = total_ops ? (mut_total * 1000000ull + total_ops / 2) / total_ops : 0;
    const uint64_t qry_ppm = total_ops ? 1000000ull - mut_ppm : 0;
    const double ops_per_sec = duration_ns ? static_cast<double>(total_ops) * 1e9 / static_cast<double>(duration_ns) : 0.0;
    const double ev_per_sec = duration_ns ? static_cast<double>(applied) * 1e9 / static_cast<double>(duration_ns) : 0.0;

    bool gate_ok = true;
    std::string reasons;
    auto fail_gate = [&](const char* why) {
        gate_ok = false;
        if (!reasons.empty()) reasons += ",";
        reasons += why;
    };
    if (!invariant) fail_gate("book_invariant");
    if (!timed_ok) fail_gate("cycle_probe");
    if (synthetic && rejected != 0) fail_gate("rejected_events");
    if (!o.allow_rejects && rejected != 0) fail_gate("rejected_events");
    if (synthetic) {
        if (sum.final_state_checksum != state_checksum) fail_gate("state_checksum");
        if (sum.stream_checksum == 0) fail_gate("stream_checksum");
        const uint64_t expected_q = applied * static_cast<uint64_t>(o.query_per_mut);
        if (qry_total != expected_q) fail_gate("query_mix");
        auto pct_ok = [&](uint64_t n, int pct) {
            const int64_t got = static_cast<int64_t>(n) * 100;
            const int64_t exp = static_cast<int64_t>(pct) * static_cast<int64_t>(sum.events);
            const int64_t diff = got - exp;
            return diff >= -3 * static_cast<int64_t>(sum.events) && diff <= 3 * static_cast<int64_t>(sum.events);
        };
        if (!pct_ok(sum.add, prof.add_pct) || !pct_ok(sum.cancel, prof.cancel_pct) ||
            !pct_ok(sum.modify, prof.modify_pct) || !pct_ok(sum.trade, prof.trade_pct)) {
            fail_gate("event_mix");
        }
        if (!pct_ok(mut_counts[0], prof.add_pct) || !pct_ok(mut_counts[2], prof.cancel_pct) ||
            !pct_ok(mut_counts[1], prof.modify_pct) || !pct_ok(mut_counts[3], prof.trade_pct)) {
            fail_gate("mutation_mix");
        }
        if (sum.burst_gaps == 0 || sum.quiet_gaps == 0 || sum.trade_full == 0 || sum.trade_partial == 0 ||
            sum.add_bid == 0 || sum.add_ask == 0 || sum.max_spread_ticks <= 0) {
            fail_gate("profile_shape");
        }
        if (tape_roundtrip_checksum != 0 && tape_roundtrip_checksum != sum.stream_checksum) {
            fail_gate("tape_roundtrip");
        }
    }
    if (!o.no_gate) {
        if (!mut_all_lat.ok || !qry_all_lat.ok) {
            fail_gate("latency_sample");
        } else {
            if (mut_all_lat.p99 > kMutP99LimitNs) fail_gate("mutation_p99");
            if (qry_all_lat.p99 > kQueryP99LimitNs) fail_gate("query_p99");
        }
    }

    if (!o.quiet) {
        std::printf("book_stream source=%s events=%llu applied=%llu rejected=%llu "
                    "first_ts_us=%lld last_ts_us=%lld duration_us=%lld avg_ev_per_s=%.1f\n",
                    synthetic ? "profile" : "mbo_tape", static_cast<unsigned long long>(sum.events),
                    static_cast<unsigned long long>(applied), static_cast<unsigned long long>(rejected),
                    static_cast<long long>(sum.first_ts_us), static_cast<long long>(sum.last_ts_us),
                    static_cast<long long>(sum.duration_us),
                    sum.duration_us > 0 ? static_cast<double>(sum.events) * 1e6 / static_cast<double>(sum.duration_us) : 0.0);
        std::printf("book_mix mutation=%llu query=%llu mutation_ppm=%llu query_ppm=%llu "
                    "add=%llu modify=%llu cancel=%llu trade=%llu "
                    "best=%llu depth=%llu metrics=%llu level=%llu\n",
                    static_cast<unsigned long long>(mut_total), static_cast<unsigned long long>(qry_total),
                    static_cast<unsigned long long>(mut_ppm), static_cast<unsigned long long>(qry_ppm),
                    static_cast<unsigned long long>(mut_counts[0]), static_cast<unsigned long long>(mut_counts[1]),
                    static_cast<unsigned long long>(mut_counts[2]), static_cast<unsigned long long>(mut_counts[3]),
                    static_cast<unsigned long long>(qry_counts[0]), static_cast<unsigned long long>(qry_counts[1]),
                    static_cast<unsigned long long>(qry_counts[2]), static_cast<unsigned long long>(qry_counts[3]));
        for (int i = 0; i < 4; ++i) print_lat(mut_names[i], mut_lat[i], o.quiet);
        for (int i = 0; i < 4; ++i) print_lat(qry_names[i], qry_lat[i], o.quiet);
        print_lat("mutation_all", mut_all_lat, o.quiet);
        print_lat("query_all", qry_all_lat, o.quiet);
    }
    std::printf("book_report profile=%s source=%s events=%llu applied=%llu rejected=%llu "
                "mut_total=%llu qry_total=%llu mut_ppm=%llu qry_ppm=%llu ops=%llu duration_ns=%llu "
                "ops_per_sec=%.2f ev_per_sec=%.2f stream_fnv=%llu state_fnv=%llu sink_fnv=%llu "
                "invariant=%d tape_roundtrip=%d gate=%s%s%s\n",
                pitlane::ReplayProfile::kName, synthetic ? "profile" : "mbo_tape",
                static_cast<unsigned long long>(sum.events), static_cast<unsigned long long>(applied),
                static_cast<unsigned long long>(rejected), static_cast<unsigned long long>(mut_total),
                static_cast<unsigned long long>(qry_total), static_cast<unsigned long long>(mut_ppm),
                static_cast<unsigned long long>(qry_ppm), static_cast<unsigned long long>(total_ops),
                static_cast<unsigned long long>(duration_ns), ops_per_sec, ev_per_sec,
                static_cast<unsigned long long>(sum.stream_checksum),
                static_cast<unsigned long long>(state_checksum), static_cast<unsigned long long>(sink),
                invariant ? 1 : 0, tape_roundtrip_ok ? 1 : 0, gate_ok ? "ok" : "fail",
                reasons.empty() ? "" : " reasons=", reasons.c_str());

    if (!o.json_path.empty()) {
        std::FILE* f = std::fopen(o.json_path.c_str(), "w");
        if (!f) {
            std::fprintf(stderr, "cannot write json: %s\n", o.json_path.c_str());
            return 1;
        }
        std::fprintf(f, "{\n");
        std::fprintf(f, "  \"schema\": \"pitlane-book-bench/1\",\n");
        std::fprintf(f, "  \"profile\": \"%s\",\n", pitlane::ReplayProfile::kName);
        std::fprintf(f, "  \"source\": \"%s\",\n", synthetic ? "profile" : "mbo_tape");
        std::fprintf(f, "  \"tape_path\": \"%s\",\n", o.tape_path.empty() ? "" : o.tape_path.c_str());
        std::fprintf(f, "  \"instrument\": %u,\n", instrument);
        std::fprintf(f, "  \"tick\": %lld,\n", static_cast<long long>(tick));
        std::fprintf(f, "  \"seed\": %llu,\n", static_cast<unsigned long long>(prof.seed));
        std::fprintf(f, "  \"events\": %llu,\n", static_cast<unsigned long long>(sum.events));
        std::fprintf(f, "  \"applied\": %llu,\n", static_cast<unsigned long long>(applied));
        std::fprintf(f, "  \"rejected\": %llu,\n", static_cast<unsigned long long>(rejected));
        std::fprintf(f, "  \"query_per_mutation\": %d,\n", o.query_per_mut);
        std::fprintf(f, "  \"warmup\": %d,\n", o.warmup);
        std::fprintf(f, "  \"stream_checksum\": %llu,\n", static_cast<unsigned long long>(sum.stream_checksum));
        std::fprintf(f, "  \"state_checksum\": %llu,\n", static_cast<unsigned long long>(state_checksum));
        std::fprintf(f, "  \"sink_checksum\": %llu,\n", static_cast<unsigned long long>(sink));
        std::fprintf(f, "  \"invariant\": %s,\n", invariant ? "true" : "false");
        std::fprintf(f, "  \"tape_roundtrip\": %s,\n", tape_roundtrip_ok ? "true" : "false");
        std::fprintf(f, "  \"initial_snapshot_rows\": %d,\n", ts.initial_snap_rows);
        std::fprintf(f, "  \"counts\": {\n");
        std::fprintf(f, "    \"mutation\": {\"add\": %llu, \"modify\": %llu, \"cancel\": %llu, \"trade\": %llu, \"total\": %llu},\n",
                     static_cast<unsigned long long>(mut_counts[0]), static_cast<unsigned long long>(mut_counts[1]),
                     static_cast<unsigned long long>(mut_counts[2]), static_cast<unsigned long long>(mut_counts[3]),
                     static_cast<unsigned long long>(mut_total));
        std::fprintf(f, "    \"query\": {\"best\": %llu, \"depth\": %llu, \"metrics\": %llu, \"level\": %llu, \"total\": %llu}\n",
                     static_cast<unsigned long long>(qry_counts[0]), static_cast<unsigned long long>(qry_counts[1]),
                     static_cast<unsigned long long>(qry_counts[2]), static_cast<unsigned long long>(qry_counts[3]),
                     static_cast<unsigned long long>(qry_total));
        std::fprintf(f, "  },\n");
        std::fprintf(f, "  \"mix\": {\"mutation_ppm\": %llu, \"query_ppm\": %llu},\n",
                     static_cast<unsigned long long>(mut_ppm), static_cast<unsigned long long>(qry_ppm));
        std::fprintf(f, "  \"profile_shape\": {\"add_bid\": %llu, \"add_ask\": %llu, \"trade_full\": %llu, \"trade_partial\": %llu, "
                        "\"burst_gaps\": %llu, \"quiet_gaps\": %llu, \"max_spread_ticks\": %lld, \"final_live\": %d, "
                        "\"final_bid_levels\": %u, \"final_ask_levels\": %u},\n",
                     static_cast<unsigned long long>(sum.add_bid), static_cast<unsigned long long>(sum.add_ask),
                     static_cast<unsigned long long>(sum.trade_full), static_cast<unsigned long long>(sum.trade_partial),
                     static_cast<unsigned long long>(sum.burst_gaps), static_cast<unsigned long long>(sum.quiet_gaps),
                     static_cast<long long>(sum.max_spread_ticks), sum.final_live, sum.final_bid_levels,
                     sum.final_ask_levels);
        std::fprintf(f, "  \"stream\": {\"first_ts_us\": %lld, \"last_ts_us\": %lld, \"duration_us\": %lld, "
                        "\"avg_events_per_sec\": %.2f},\n",
                     static_cast<long long>(sum.first_ts_us), static_cast<long long>(sum.last_ts_us),
                     static_cast<long long>(sum.duration_us),
                     sum.duration_us > 0 ? static_cast<double>(sum.events) * 1e6 / static_cast<double>(sum.duration_us) : 0.0);
        std::fprintf(f, "  \"throughput\": {\"duration_ns\": %llu, \"events_per_sec\": %.2f, \"ops_per_sec\": %.2f},\n",
                     static_cast<unsigned long long>(duration_ns), ev_per_sec, ops_per_sec);
        std::fprintf(f, "  \"latency_ns\": {\n");
        for (int i = 0; i < 4; ++i) {
            char n[32];
            std::snprintf(n, sizeof n, "mutation_%s", mut_names[i]);
            write_lat_json(f, n, mut_lat[i], true);
        }
        for (int i = 0; i < 4; ++i) {
            char n[32];
            std::snprintf(n, sizeof n, "query_%s", qry_names[i]);
            write_lat_json(f, n, qry_lat[i], true);
        }
        write_lat_json(f, "mutation_all", mut_all_lat, true);
        write_lat_json(f, "query_all", qry_all_lat, false);
        std::fprintf(f, "  },\n");
        std::fprintf(f, "  \"gate\": {\"ok\": %s, \"reasons\": \"%s\"}\n", gate_ok ? "true" : "false", reasons.c_str());
        std::fprintf(f, "}\n");
        std::fclose(f);
    }

    return gate_ok ? 0 : 1;
}
