// Deterministic tickcol columnar market-data benchmark.
//
// The default source is the fixed equity_mbo_v1 replay profile projected into
// canonical quote rows (equity exchange timestamps preserved, local stamp +3us),
// so price paths, bursty gaps, spread and imbalance follow the same fixed
// market pattern used by the order-book benchmark. A real raw quote file can
// be replayed with --raw-file. The run covers a mixed write/query workload
// (default 1 write : 2 queries) over the in-memory columnar engine, zstd
// columnar store roundtrip/projection/range reads, and zero-copy raw ingest.

#include "pitlane/book/orderbook.hpp"
#include "pitlane/book/replay_profile.hpp"
#include "pitlane/host/affinity.hpp"
#include "pitlane/time/cycle.hpp"
#include "pitlane/time/mag.hpp"
#include "pitlane/tickcol/engine.hpp"
#include "pitlane/tickcol/ops.hpp"
#include "pitlane/tickcol/raw_ingest.hpp"
#include "pitlane/tickcol/store.hpp"
#include "pitlane/tickcol/tensor.hpp"
#include "pitlane/util/hint.hpp"
#include "pitlane/util/wirelog.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>

using namespace pitlane;

namespace {

volatile uint64_t g_bench_sink = 0;

struct Options {
    std::string raw_file;
    std::string json_path;
    int64_t events{50000};
    int query_per_write{2};
    int window{512};
    int pin_cpu{-1};
    bool no_gate{false};
    bool quiet{false};
};

void usage() {
    std::printf(
        "usage: pitlane_tickcol_bench [options]\n"
        "  --events N              synthetic MBO events (default 50000)\n"
        "  --query-per-write Q     query ops per mutation (default 2)\n"
        "  --window W              rolling query window rows (default 512)\n"
        "  --raw-file PATH         replay a raw quote file instead of the profile\n"
        "  --pin-cpu N             pin process to CPU N (default: no pin)\n"
        "  --json PATH             write machine-readable results\n"
        "  --no-gate               report latency without gate bounds\n"
        "  --quiet                 only print the final summary line\n");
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

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto need = [&](const char*& val) {
            if (i + 1 >= argc) return false;
            val = argv[++i];
            return true;
        };
        const char* v = nullptr;
        if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            usage();
            std::exit(0);
        } else if (std::strcmp(a, "--raw-file") == 0) {
            if (!need(v)) return false;
            o.raw_file = v;
        } else if (std::strcmp(a, "--json") == 0) {
            if (!need(v)) return false;
            o.json_path = v;
        } else if (std::strcmp(a, "--events") == 0) {
            if (!need(v) || !parse_i64(v, o.events)) return false;
        } else if (std::strcmp(a, "--query-per-write") == 0) {
            int64_t x = 0;
            if (!need(v) || !parse_i64(v, x) || x < 0 || x > 16) return false;
            o.query_per_write = static_cast<int>(x);
        } else if (std::strcmp(a, "--window") == 0) {
            int64_t x = 0;
            if (!need(v) || !parse_i64(v, x) || x <= 0 || x > 8192) return false;
            o.window = static_cast<int>(x);
        } else if (std::strcmp(a, "--pin-cpu") == 0) {
            int64_t x = -1;
            if (!need(v) || !parse_i64(v, x) || x < -1) return false;
            o.pin_cpu = static_cast<int>(x);
        } else if (std::strcmp(a, "--quiet") == 0) {
            o.quiet = true;
        } else if (std::strcmp(a, "--no-gate") == 0) {
            o.no_gate = true;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", a);
            return false;
        }
    }
    return o.events > 0 || !o.raw_file.empty();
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
    std::printf("tickcol_op kind=%s n=%llu p50_ns=%llu p99_ns=%llu p999_ns=%llu max_ns=%llu\n", name,
                static_cast<unsigned long long>(l.n), static_cast<unsigned long long>(l.p50),
                static_cast<unsigned long long>(l.p99), static_cast<unsigned long long>(l.p999),
                static_cast<unsigned long long>(l.max));
}

uint64_t wall_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint64_t float_checksum(const float* p, int64_t n) noexcept {
    // Sink digest over the tensor bytes. Four interleaved CRC32C streams (the
    // table fallback computes the same values) keep the per-query verification
    // cost small relative to the feature operator under test while still
    // covering every byte.
    const auto* b = reinterpret_cast<const unsigned char*>(p);
    std::size_t left = static_cast<std::size_t>(n) * sizeof(float);
    uint32_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;
#if defined(__SSE4_2__) && defined(__x86_64__)
    while (left >= 32) {
        uint64_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        std::memcpy(&v0, b, 8);
        std::memcpy(&v1, b + 8, 8);
        std::memcpy(&v2, b + 16, 8);
        std::memcpy(&v3, b + 24, 8);
        c0 = static_cast<uint32_t>(_mm_crc32_u64(c0, v0));
        c1 = static_cast<uint32_t>(_mm_crc32_u64(c1, v1));
        c2 = static_cast<uint32_t>(_mm_crc32_u64(c2, v2));
        c3 = static_cast<uint32_t>(_mm_crc32_u64(c3, v3));
        b += 32;
        left -= 32;
    }
#endif
    uint32_t tail = 0;
    const uint8_t* t = b;
    std::size_t tl = left;
    while (tl > 0) {
        tail = pitlane::kWireCrcTable.t[(tail ^ *t++) & 0xFFu] ^ (tail >> 8);
        --tl;
    }
    uint64_t h = static_cast<uint64_t>(c0) | (static_cast<uint64_t>(c1) << 32);
    h ^= static_cast<uint64_t>(c2) * 0x9E3779B97F4A7C15ull;
    h = (h ^ static_cast<uint64_t>(c3)) * 0xC2B2AE3D27D4EB4Full;
    h ^= static_cast<uint64_t>(tail) * 0x9E3779B185EBCA87ull;
    h ^= static_cast<uint64_t>(n) * sizeof(float);
    return h;
}

bool copy_view_to_frame(const pitlane::TickFrameView& v, pitlane::TickFrame& out) noexcept {
    if (!v.valid()) return false;
    if (!out.init(*v.schema)) return false;
    if (!out.resize_rows(v.rows)) return false;
    if (v.rows > 0) {
        for (uint16_t c = 0; c < v.schema->ncols; ++c) {
            std::memcpy(out.cols[c].data(), v.cols[c], static_cast<std::size_t>(v.rows) * sizeof(int64_t));
        }
    }
    return true;
}

bool build_quotes_from_profile(int64_t events_n, pitlane::TickFrame& quotes, uint64_t& applied,
                               uint64_t& rejects, uint64_t& profile_stream, int64_t& profile_rows,
                               uint64_t& profile_add, uint64_t& profile_cancel, uint64_t& profile_modify,
                               uint64_t& profile_trade) {
    pitlane::ReplayProfile prof;
    prof.events = static_cast<int>(events_n);
    std::vector<pitlane::BookEvent> events;
    pitlane::ReplaySummary sum{};
    if (!pitlane::replay_generate(prof, events, sum)) return false;
    const pitlane::TickSchema qs = pitlane::tickcol_quote_schema();
    if (!quotes.init(qs) || !quotes.reserve(static_cast<int64_t>(events.size()))) return false;
    pitlane::OrderBook<> book;
    if (!book.set_tick(prof.tick)) return false;
    applied = 0;
    rejects = 0;
    int64_t last_px = 0;
    for (const pitlane::BookEvent& e : events) {
        if (!book.apply(e)) {
            ++rejects;
            continue;
        }
        ++applied;
        pitlane::BookMetrics m{};
        book.metrics(5, m);
        if (!m.has_bid || !m.has_ask || m.bid_px <= 0 || m.ask_px <= 0 || m.bid_qty < 0 || m.ask_qty < 0) continue;
        if (e.act == static_cast<uint8_t>(pitlane::BookAct::Trade) && e.px > 0) last_px = e.px;
        if (last_px <= 0) last_px = m.bid_px;
        const int64_t row[pitlane::kTickQuoteColumns] = {
            e.ts_us,
            e.ts_us + 3,
            m.bid_px,
            m.ask_px,
            last_px,
            m.bid_qty,
            m.ask_qty,
            e.act == static_cast<uint8_t>(pitlane::BookAct::Trade) ? e.qty : 0,
        };
        if (!quotes.push_row(row)) return false;
    }
    profile_stream = sum.stream_checksum;
    profile_rows = static_cast<int64_t>(sum.events);
    profile_add = sum.add;
    profile_cancel = sum.cancel;
    profile_modify = sum.modify;
    profile_trade = sum.trade;
    return book.invariant() && quotes.rows >= 4 && rejects == 0;
}

#if defined(PITLANE_RELAX_LATENCY) || defined(PITLANE_SANITIZE) || !defined(NDEBUG)
constexpr uint64_t kWriteP99LimitNs = 500000;
constexpr uint64_t kQueryP99LimitNs = 50000000;
#else
constexpr uint64_t kWriteP99LimitNs = 50000;
constexpr uint64_t kQueryP99LimitNs = 5000000;
#endif

} // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parse_args(argc, argv, o)) {
        usage();
        return 2;
    }
    bool pinned = false;
    if (o.pin_cpu >= 0) {
        pinned = pitlane::pin_process(o.pin_cpu);
        if (!pinned) {
            std::fprintf(stderr, "pin_process(%d) failed\n", o.pin_cpu);
            return 1;
        }
    }

    std::string source_kind = "profile";
    uint64_t profile_stream = 0;
    int64_t profile_rows = 0;
    uint64_t profile_add = 0;
    uint64_t profile_cancel = 0;
    uint64_t profile_modify = 0;
    uint64_t profile_trade = 0;
    uint64_t rejects = 0;
    uint64_t applied = 0;
    pitlane::TickFrame source;
    const pitlane::TickSchema qs = pitlane::tickcol_quote_schema();
    if (!o.raw_file.empty()) {
        source_kind = "raw";
        pitlane::TickRawQuoteReader rr;
        if (!rr.open(o.raw_file.c_str())) {
            std::fprintf(stderr, "raw open failed: %s\n", rr.error());
            return 1;
        }
        pitlane::TickEngine tmp;
        if (!tmp.init(qs, static_cast<int64_t>(rr.frames()))) {
            std::fprintf(stderr, "raw engine init failed\n");
            return 1;
        }
        if (!rr.pump(tmp)) {
            std::fprintf(stderr, "raw pump failed: %s\n", rr.error());
            return 1;
        }
        if (!copy_view_to_frame(tmp.view(), source)) {
            std::fprintf(stderr, "raw copy failed\n");
            return 1;
        }
        rr.close();
        applied = source.rows;
    } else {
        if (!build_quotes_from_profile(o.events, source, applied, rejects, profile_stream, profile_rows, profile_add,
                                       profile_cancel, profile_modify, profile_trade)) {
            std::fprintf(stderr, "profile quote generation failed\n");
            return 1;
        }
    }
    const int64_t rows = source.rows;
    if (rows < 4) {
        std::fprintf(stderr, "source has too few rows: %lld\n", static_cast<long long>(rows));
        return 1;
    }
    const uint64_t frame_checksum = pitlane::tickcol_frame_checksum(source.view());

    pitlane::CycleScale scale{};
    if (!calibrate(scale)) {
        std::fprintf(stderr, "cycle calibration failed\n");
        return 1;
    }
    using Hist = pitlane::MagHist;
    Hist write_hist;
    Hist q_hist[4];
    Hist q_all;
    uint64_t write_count = 0;
    uint64_t query_count = 0;
    uint64_t q_counts[4] = {};
    uint64_t sink = 1469598103934665603ull;
    bool gate_ok = true;
    std::vector<std::string> reasons;
    auto fail = [&](const char* why) {
        gate_ok = false;
        reasons.emplace_back(why);
    };

    // ---- mixed in-memory engine workload ----
    const int64_t prefill = rows / 2;
    const int64_t window = o.window < prefill ? o.window : prefill;
    pitlane::TickEngine eng;
    if (!eng.init(qs, rows)) {
        std::fprintf(stderr, "engine init failed\n");
        return 1;
    }
    if (!eng.append_frame(source.view().slice(0, prefill))) {
        std::fprintf(stderr, "engine prefill failed\n");
        return 1;
    }
    TickBarConfig bc;
    bc.time_col = pitlane::kTickQuoteExch;
    bc.price_col = pitlane::kTickQuoteLastPx;
    bc.qty_col = pitlane::kTickQuoteLastQty;
    bc.span_us = 10000;
    TickQuoteStatsCfg qc;
    TickFeatureBuilder fb;
    if (!fb.add("last_px", pitlane::TickFeatureKind::Raw, pitlane::kTickQuoteLastPx) ||
        !fb.add("spread", pitlane::TickFeatureKind::Spread) ||
        !fb.add("mid", pitlane::TickFeatureKind::Mid) ||
        !fb.add("imb", pitlane::TickFeatureKind::Imbalance) ||
        !fb.add("ret1", pitlane::TickFeatureKind::ReturnPpm, pitlane::kTickQuoteLastPx, 1) ||
        !fb.add("sma8", pitlane::TickFeatureKind::Sma, pitlane::kTickQuoteLastPx, 8) ||
        !fb.add("ema8", pitlane::TickFeatureKind::Ema, pitlane::kTickQuoteLastPx, 8)) {
        std::fprintf(stderr, "feature builder init failed\n");
        return 1;
    }
    pitlane::TickFrame q_bars;
    pitlane::TickFrame q_sma;
    pitlane::TickFrame q_stats;
    pitlane::TickTensor q_tensor;
    float* feature_scratch =
        static_cast<float*>(pitlane::tickcol_aligned_alloc(static_cast<std::size_t>(window) * sizeof(float)));
    if (!feature_scratch) {
        std::fprintf(stderr, "feature scratch alloc failed\n");
        return 1;
    }
    const uint64_t mix_begin = wall_ns();
    for (int64_t i = prefill; i < rows; ++i) {
        bool wok = true;
        const uint64_t wcyc = measure_cycles([&] {
            wok = eng.append_decoded([&](pitlane::TickBuffer* cols, uint16_t ncols, int64_t at) {
                if (ncols != pitlane::kTickQuoteColumns) return false;
                for (uint16_t c = 0; c < ncols; ++c) cols[c].data()[at] = source.cols[c].data()[i];
                return true;
            });
        });
        if (!wok) {
            fail("engine write failed");
            break;
        }
        ++write_count;
        if (wcyc) write_hist.add(wcyc);
        for (int qi = 0; qi < o.query_per_write; ++qi) {
            const int64_t pub = eng.published();
            const int64_t start = pub > window ? pub - window : 0;
            const pitlane::TickFrameView win = eng.slice(start, pub);
            const int kind = static_cast<int>(query_count & 3);
            bool qok = true;
            uint64_t qcyc = 0;
            qcyc = measure_cycles([&] {
                if (kind == 0) {
                    qok = pitlane::tickcol_bars(win, bc, INT64_MIN, INT64_MAX, q_bars);
                    if (qok) sink = pitlane::replay_hash_u64(sink, static_cast<uint64_t>(q_bars.rows));
                } else if (kind == 1) {
                    qok = pitlane::tickcol_sma(win, pitlane::kTickQuoteLastPx, 8, q_sma);
                    if (qok && q_sma.rows > 0) sink = pitlane::replay_hash_u64(sink, static_cast<uint64_t>(q_sma.cols[0].data()[q_sma.rows - 1]));
                } else if (kind == 2) {
                    qok = pitlane::tickcol_quote_stats(win, qc, q_stats);
                    if (qok && q_stats.rows > 0) {
                        sink = pitlane::replay_hash_u64(sink, static_cast<uint64_t>(q_stats.cols[0].data()[q_stats.rows - 1]));
                        sink = pitlane::replay_hash_u64(sink, static_cast<uint64_t>(q_stats.cols[2].data()[q_stats.rows - 1]));
                    }
                } else {
                    qok = pitlane::tickcol_build_features(win, fb, q_tensor, feature_scratch, window);
                    if (qok) {
                        sink = pitlane::replay_hash_u64(sink, static_cast<uint64_t>(q_tensor.rows()));
                        if (q_tensor.rows() > 0)
                            sink = pitlane::replay_hash_u64(
                                sink, float_checksum(q_tensor.data(), q_tensor.rows() * q_tensor.cols()));
                    }
                }
            });
            if (!qok) {
                fail("mixed query failed");
                break;
            }
            ++query_count;
            ++q_counts[kind];
            if (qcyc) {
                q_hist[kind].add(qcyc);
                q_all.add(qcyc);
            }
        }
        if (!gate_ok) break;
    }
    std::free(feature_scratch);
    const uint64_t mix_ns = wall_ns() - mix_begin;
    Lat write_lat{};
    Lat q_lat[4]{};
    Lat q_all_lat{};
    fill_lat(write_hist, scale, write_lat);
    for (int k = 0; k < 4; ++k) fill_lat(q_hist[k], scale, q_lat[k]);
    fill_lat(q_all, scale, q_all_lat);
    if (write_count == 0 || !write_lat.ok || !q_all_lat.ok) fail("mixed latency samples missing");
    for (int k = 0; k < 4; ++k) {
        if (q_lat[k].n == 0 || !q_lat[k].ok) fail("query category sample missing");
    }
    if (query_count != write_count * static_cast<uint64_t>(o.query_per_write)) fail("query/write ratio mismatch");
    uint64_t sink_final = sink;
    g_bench_sink = sink;

    // ---- columnar store roundtrip / projection / range ----
    char store_path[160];
    std::snprintf(store_path, sizeof store_path, "/tmp/pitlane_tickcol_bench_%d.tkc", static_cast<int>(::getpid()));
    ::unlink(store_path);
    pitlane::TickStoreWriter sw;
    pitlane::TickStoreOptions so;
    so.compression = pitlane::TickCompression::Zstd;
    so.level = 1;
    const uint64_t store_write_begin = wall_ns();
    bool store_ok = sw.open(store_path, qs, so) && sw.append_rows(source.view()) && sw.commit();
    const uint64_t store_write_ns = wall_ns() - store_write_begin;
    sw.close();
    uint64_t compressed_bytes = 0;
    uint64_t read_all_ns = 0;
    uint64_t read_proj_ns = 0;
    uint64_t read_range_ns = 0;
    uint64_t read_checksum = 0;
    uint64_t range_rows = 0;
    bool proj_match = false;
    bool range_match = false;
    if (store_ok) {
        pitlane::TickStoreReader sr;
        store_ok = sr.open(store_path);
        if (store_ok) {
            pitlane::TickStoreMeta sm{};
            store_ok = sr.meta(sm);
            compressed_bytes = sm.bytes;
            if (store_ok) {
                pitlane::TickFrame all;
                const uint64_t t0 = wall_ns();
                store_ok = sr.read_all(0, all);
                read_all_ns = wall_ns() - t0;
                if (store_ok) {
                    read_checksum = pitlane::tickcol_frame_checksum(all.view());
                    if (read_checksum != frame_checksum || all.rows != rows) fail("store roundtrip mismatch");
                }
            }
            if (store_ok) {
                const uint32_t proj[6] = {0, 2, 3, 4, 5, 6};
                pitlane::TickFrame pout;
                const uint64_t t0 = wall_ns();
                store_ok = sr.read_range(0, INT64_MIN, INT64_MAX, pout, proj, 6);
                read_proj_ns = wall_ns() - t0;
                if (store_ok && pout.rows == rows) {
                    proj_match = true;
                    for (int d = 0; d < 6 && proj_match; ++d) {
                        const uint32_t src = proj[d];
                        for (int64_t i = 0; i < rows; ++i) {
                            if (pout.cols[d].data()[i] != source.cols[src].data()[i]) {
                                proj_match = false;
                                break;
                            }
                        }
                    }
                } else {
                    store_ok = false;
                }
                if (!store_ok || !proj_match) fail("store projection mismatch");
            }
            if (store_ok) {
                const int64_t mid = rows / 2;
                const int64_t since = source.cols[0].data()[mid];
                const int64_t until = source.cols[0].data()[rows - 1];
                pitlane::TickFrame rout;
                const uint64_t t0 = wall_ns();
                store_ok = sr.read_range(0, since, until, rout);
                read_range_ns = wall_ns() - t0;
                range_rows = static_cast<uint64_t>(rout.rows);
                if (store_ok && rout.rows > 0) {
                    range_match = rout.cols[0].data()[0] >= since && rout.cols[0].data()[rout.rows - 1] <= until &&
                                  rout.cols[0].data()[0] == source.cols[0].data()[mid] &&
                                  rout.cols[0].data()[rout.rows - 1] == source.cols[0].data()[rows - 1];
                } else {
                    store_ok = false;
                }
                if (!store_ok || !range_match) fail("store range mismatch");
            }
            sr.close();
        } else {
            fail("store reader open failed");
        }
    } else {
        fail("store write failed");
    }
    ::unlink(store_path);
    const uint64_t raw_bytes = static_cast<uint64_t>(rows) * pitlane::kTickQuoteColumns * 8;
    const uint64_t ratio_ppm = raw_bytes ? compressed_bytes * 1000000ull / raw_bytes : 0;
    if (store_ok && compressed_bytes >= raw_bytes) fail("store did not compress");

    // ---- raw quote zero-copy ingest (FixedI64x8 layout) ----
    const int64_t raw_n = rows < 10000 ? rows : 10000;
    char raw_path[160];
    std::snprintf(raw_path, sizeof raw_path, "/tmp/pitlane_tickcol_bench_%d.rq", static_cast<int>(::getpid()));
    ::unlink(raw_path);
    bool raw_ok = true;
    uint64_t raw_ns = 0;
    uint64_t raw_checksum = 0;
    {
        pitlane::TickRawQuoteWriter rw;
        raw_ok = rw.open(raw_path, pitlane::TickRawLayout::I64x8, static_cast<uint64_t>(raw_n));
        for (int64_t i = 0; i < raw_n && raw_ok; ++i) {
            int64_t row[pitlane::kTickQuoteColumns];
            for (int c = 0; c < pitlane::kTickQuoteColumns; ++c) row[c] = source.cols[c].data()[i];
            raw_ok = rw.append(row);
        }
        raw_ok = raw_ok && rw.finish();
        rw.close();
    }
    if (raw_ok) {
        pitlane::TickRawQuoteReader rr;
        raw_ok = rr.open(raw_path);
        pitlane::TickEngine ren;
        raw_ok = raw_ok && ren.init(qs, raw_n);
        const uint64_t t0 = wall_ns();
        raw_ok = raw_ok && rr.pump(ren);
        raw_ns = wall_ns() - t0;
        if (raw_ok && rr.decoded() == static_cast<uint64_t>(raw_n)) {
            raw_checksum = ren.checksum();
            pitlane::TickFrame expect;
            raw_ok = expect.init(qs) && expect.resize_rows(raw_n);
            if (raw_ok && raw_n > 0) {
                for (uint16_t c = 0; c < qs.ncols; ++c) {
                    std::memcpy(expect.cols[c].data(), source.cols[c].data(), static_cast<std::size_t>(raw_n) * sizeof(int64_t));
                }
            }
            if (raw_ok && raw_checksum != pitlane::tickcol_frame_checksum(expect.view())) raw_ok = false;
        } else {
            raw_ok = false;
        }
        rr.close();
    }
    ::unlink(raw_path);
    if (!raw_ok) fail("raw ingest mismatch");

    if (!o.no_gate) {
        if (write_lat.p99 > kWriteP99LimitNs) fail("write p99 above gate");
        if (q_all_lat.p99 > kQueryP99LimitNs) fail("query p99 above gate");
    }

    const uint64_t total_ops = write_count + query_count;
    const double mix_s = mix_ns ? static_cast<double>(mix_ns) / 1e9 : 0.0;
    const double writes_per_s = mix_s > 0 ? static_cast<double>(write_count) / mix_s : 0.0;
    const double queries_per_s = mix_s > 0 ? static_cast<double>(query_count) / mix_s : 0.0;
    const double ops_per_s = mix_s > 0 ? static_cast<double>(total_ops) / mix_s : 0.0;
    const uint64_t mutation_ppm = total_ops ? write_count * 1000000ull / total_ops : 0;
    const uint64_t query_ppm = total_ops ? query_count * 1000000ull / total_ops : 0;

    if (!o.quiet) {
        if (!o.raw_file.empty()) {
            std::printf("pitlane_tickcol_bench source=raw rows=%lld events=%lld\n", static_cast<long long>(rows),
                        static_cast<long long>(applied));
        } else {
            std::printf("pitlane_tickcol_bench profile=%s events=%lld rows=%lld add=%llu modify=%llu cancel=%llu trade=%llu\n",
                        pitlane::ReplayProfile::kName, static_cast<long long>(profile_rows),
                        static_cast<long long>(rows), static_cast<unsigned long long>(profile_add),
                        static_cast<unsigned long long>(profile_modify),
                        static_cast<unsigned long long>(profile_cancel),
                        static_cast<unsigned long long>(profile_trade));
        }
        std::printf("tickcol_mix mutation=%llu query=%llu query_per_write=%d mutation_ppm=%llu query_ppm=%llu "
                    "query_bars=%llu query_sma=%llu query_quote_stats=%llu query_features=%llu\n",
                    static_cast<unsigned long long>(write_count), static_cast<unsigned long long>(query_count),
                    o.query_per_write, static_cast<unsigned long long>(mutation_ppm),
                    static_cast<unsigned long long>(query_ppm), static_cast<unsigned long long>(q_counts[0]),
                    static_cast<unsigned long long>(q_counts[1]), static_cast<unsigned long long>(q_counts[2]),
                    static_cast<unsigned long long>(q_counts[3]));
        print_lat("write", write_lat, false);
        print_lat("query_bars", q_lat[0], false);
        print_lat("query_sma", q_lat[1], false);
        print_lat("query_quote_stats", q_lat[2], false);
        print_lat("query_features", q_lat[3], false);
        print_lat("query_all", q_all_lat, false);
        std::printf("tickcol_store codec=zstd raw_bytes=%llu compressed_bytes=%llu ratio_ppm=%llu write_ns=%llu "
                    "read_all_ns=%llu read_proj_ns=%llu read_range_ns=%llu range_rows=%llu\n",
                    static_cast<unsigned long long>(raw_bytes), static_cast<unsigned long long>(compressed_bytes),
                    static_cast<unsigned long long>(ratio_ppm), static_cast<unsigned long long>(store_write_ns),
                    static_cast<unsigned long long>(read_all_ns), static_cast<unsigned long long>(read_proj_ns),
                    static_cast<unsigned long long>(read_range_ns), static_cast<unsigned long long>(range_rows));
        std::printf("tickcol_raw layout=i64x8 frames=%lld pump_ns=%llu\n", static_cast<long long>(raw_n),
                    static_cast<unsigned long long>(raw_ns));
    }

    if (!o.json_path.empty()) {
        std::FILE* f = std::fopen(o.json_path.c_str(), "wb");
        if (!f) {
            std::fprintf(stderr, "cannot write %s\n", o.json_path.c_str());
            return 1;
        }
        std::fprintf(f, "{\n");
        std::fprintf(f, "  \"schema\": \"pitlane-tickcol-bench/1\",\n");
        std::fprintf(f, "  \"profile\": \"%s\",\n", o.raw_file.empty() ? pitlane::ReplayProfile::kName : "raw");
        std::fprintf(f, "  \"source\": \"%s\",\n", source_kind.c_str());
        std::fprintf(f, "  \"events\": %lld,\n", static_cast<long long>(profile_rows));
        std::fprintf(f, "  \"rows\": %lld,\n", static_cast<long long>(rows));
        std::fprintf(f, "  \"applied\": %llu,\n", static_cast<unsigned long long>(applied));
        std::fprintf(f, "  \"rejected\": %llu,\n", static_cast<unsigned long long>(rejects));
        std::fprintf(f, "  \"window\": %d,\n", o.window);
        std::fprintf(f, "  \"stream_checksum\": %llu,\n", static_cast<unsigned long long>(profile_stream));
        std::fprintf(f, "  \"frame_checksum\": %llu,\n", static_cast<unsigned long long>(frame_checksum));
        std::fprintf(f, "  \"sink_checksum\": %llu,\n", static_cast<unsigned long long>(sink_final));
        std::fprintf(f, "  \"pinned_cpu\": %d,\n", o.pin_cpu);
        std::fprintf(f, "  \"pinned\": %s,\n", pinned ? "true" : "false");
        std::fprintf(f, "  \"mixed\": {\n");
        std::fprintf(f, "    \"writes\": %llu, \"queries\": %llu, \"query_per_write\": %d,\n",
                     static_cast<unsigned long long>(write_count), static_cast<unsigned long long>(query_count),
                     o.query_per_write);
        std::fprintf(f, "    \"mutation_ppm\": %llu, \"query_ppm\": %llu,\n",
                     static_cast<unsigned long long>(mutation_ppm), static_cast<unsigned long long>(query_ppm));
        std::fprintf(f, "    \"query_bars\": %llu, \"query_sma\": %llu, \"query_quote_stats\": %llu, \"query_features\": %llu,\n",
                     static_cast<unsigned long long>(q_counts[0]), static_cast<unsigned long long>(q_counts[1]),
                     static_cast<unsigned long long>(q_counts[2]), static_cast<unsigned long long>(q_counts[3]));
        std::fprintf(f, "    \"duration_ns\": %llu, \"writes_per_sec\": %.2f, \"queries_per_sec\": %.2f, \"ops_per_sec\": %.2f\n",
                     static_cast<unsigned long long>(mix_ns), writes_per_s, queries_per_s, ops_per_s);
        std::fprintf(f, "  },\n");
        std::fprintf(f, "  \"store\": {\n");
        std::fprintf(f, "    \"codec\": \"zstd\", \"raw_bytes\": %llu, \"compressed_bytes\": %llu, \"ratio_ppm\": %llu,\n",
                     static_cast<unsigned long long>(raw_bytes), static_cast<unsigned long long>(compressed_bytes),
                     static_cast<unsigned long long>(ratio_ppm));
        std::fprintf(f, "    \"write_ns\": %llu, \"read_all_ns\": %llu, \"read_proj_ns\": %llu, \"read_range_ns\": %llu,\n",
                     static_cast<unsigned long long>(store_write_ns), static_cast<unsigned long long>(read_all_ns),
                     static_cast<unsigned long long>(read_proj_ns), static_cast<unsigned long long>(read_range_ns));
        std::fprintf(f, "    \"range_rows\": %llu, \"read_checksum\": %llu, \"proj_match\": %s, \"range_match\": %s\n",
                     static_cast<unsigned long long>(range_rows), static_cast<unsigned long long>(read_checksum),
                     proj_match ? "true" : "false", range_match ? "true" : "false");
        std::fprintf(f, "  },\n");
        std::fprintf(f, "  \"raw\": {\"layout\": \"i64x8\", \"frames\": %lld, \"pump_ns\": %llu, \"checksum\": %llu, \"ok\": %s},\n",
                     static_cast<long long>(raw_n), static_cast<unsigned long long>(raw_ns),
                     static_cast<unsigned long long>(raw_checksum), raw_ok ? "true" : "false");
        std::fprintf(f, "  \"latency_ns\": {\n");
        auto wl = [&](const char* name, const Lat& l, bool comma) {
            std::fprintf(f,
                         "    \"%s\": {\"n\": %llu, \"p50\": %llu, \"p99\": %llu, \"p999\": %llu, \"max\": %llu}%s\n",
                         name, static_cast<unsigned long long>(l.n), static_cast<unsigned long long>(l.p50),
                         static_cast<unsigned long long>(l.p99), static_cast<unsigned long long>(l.p999),
                         static_cast<unsigned long long>(l.max), comma ? "," : "");
        };
        wl("write", write_lat, true);
        wl("query_bars", q_lat[0], true);
        wl("query_sma", q_lat[1], true);
        wl("query_quote_stats", q_lat[2], true);
        wl("query_features", q_lat[3], true);
        wl("query_all", q_all_lat, false);
        std::fprintf(f, "  },\n");
        std::fprintf(f, "  \"gate\": {\"ok\": %s, \"reasons\": [", gate_ok ? "true" : "false");
        for (std::size_t i = 0; i < reasons.size(); ++i) {
            std::fprintf(f, "%s\"%s\"", i ? ", " : "", reasons[i].c_str());
        }
        std::fprintf(f, "]}\n}\n");
        std::fclose(f);
    }

    if (!o.quiet) {
        std::printf("tickcol_bench gate=%s reasons=%zu\n", gate_ok ? "ok" : "FAIL", reasons.size());
    } else {
        std::printf("tickcol_bench source=%s rows=%lld mutation=%llu query=%llu ops_per_sec=%.2f "
                    "write_p99_ns=%llu query_p99_ns=%llu store_ratio_ppm=%llu gate=%s\n",
                    source_kind.c_str(), static_cast<long long>(rows), static_cast<unsigned long long>(write_count),
                    static_cast<unsigned long long>(query_count), ops_per_s,
                    static_cast<unsigned long long>(write_lat.p99), static_cast<unsigned long long>(q_all_lat.p99),
                    static_cast<unsigned long long>(ratio_ppm), gate_ok ? "ok" : "FAIL");
    }
    if (rejects != 0 && o.raw_file.empty()) {
        std::fprintf(stderr, "profile rejects=%llu\n", static_cast<unsigned long long>(rejects));
        return 1;
    }
    return gate_ok ? 0 : 1;
}
