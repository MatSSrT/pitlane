#include "tickcol_research.hpp"

#include "pitlane/tickcol/raw_ingest.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

using namespace pitlane;

namespace {

int g_fails = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        ++g_fails;
        std::fprintf(stderr, "FAIL %s\n", what);
    }
}

DepthSnap make_snap(int i) {
    DepthSnap s{};
    s.name = 1;
    s.seq = static_cast<uint32_t>(i);
    s.status = kBookTrading;
    s.n_bid = 1;
    s.n_ask = 1;
    s.exch_us = 1700000000000000ll + static_cast<int64_t>(i) * 10000;
    s.local_us = s.exch_us + 3;
    const int64_t bid = 10000 + (i % 50);
    const int64_t ask = bid + 5 + (i % 3);
    s.bid[0] = BookLevel{bid, 10 + (i % 7)};
    s.ask[0] = BookLevel{ask, 20 + (i % 5)};
    s.last_px = bid + (i % 2);
    s.last_qty = 1 + (i % 4);
    return s;
}

void test_conversion() {
    const DepthSnap s = make_snap(7);
    int64_t row[kTickQuoteColumns];
    expect(trading_study::tickcol_quote_from_depth_snap(s, row), "depth snap converts");
    expect(row[kTickQuoteExch] == s.exch_us && row[kTickQuoteLocal] == s.local_us &&
               row[kTickQuoteBidPx] == s.bid[0].px && row[kTickQuoteAskPx] == s.ask[0].px &&
               row[kTickQuoteLastPx] == s.last_px && row[kTickQuoteBidQty] == s.bid[0].qty &&
               row[kTickQuoteAskQty] == s.ask[0].qty && row[kTickQuoteLastQty] == s.last_qty,
           "depth snap row values");
    DepthSnap bad = s;
    bad.n_ask = 0;
    expect(!trading_study::tickcol_quote_from_depth_snap(bad, row), "depth rejects empty ask");
    bad = s;
    bad.ask[0].px = bad.bid[0].px - 1;
    expect(!trading_study::tickcol_quote_from_depth_snap(bad, row), "depth rejects crossed book");
    bad = s;
    bad.exch_us = 0;
    expect(!trading_study::tickcol_quote_from_depth_snap(bad, row), "depth rejects missing timestamp");

    RawFrame raw{};
    std::memcpy(raw.instrument, "600000", 7);
    std::memcpy(raw.update_time, "09:30:00", 9);
    raw.update_ms = 500;
    raw.bid_px[0] = 100.5;
    raw.bid_qty[0] = 12.0;
    raw.ask_px[0] = 101.0;
    raw.ask_qty[0] = 15.0;
    raw.last_px = 100.75;
    expect(trading_study::tickcol_quote_from_raw_frame(raw, 0, row), "raw frame converts");
    expect(row[kTickQuoteExch] == 34200500000ll && row[kTickQuoteLocal] == 34200500000ll &&
               row[kTickQuoteBidPx] == 1005000 && row[kTickQuoteAskPx] == 1010000 &&
               row[kTickQuoteLastPx] == 1007500 && row[kTickQuoteBidQty] == 12 &&
               row[kTickQuoteAskQty] == 15 && row[kTickQuoteLastQty] == 0,
           "raw frame row values");
    RawFrame badraw = raw;
    badraw.bid_px[0] = 0.0;
    expect(!trading_study::tickcol_quote_from_raw_frame(badraw, 0, row), "raw rejects invalid bid");
    expect(!trading_study::tickcol_quote_from_raw_frame(raw, INT64_MAX - 100, row), "raw rejects timestamp overflow");
}

void test_pipeline() {
    char path[160];
    std::snprintf(path, sizeof path, "/tmp/pitlane_trading_tickcol_%d.tkc", static_cast<int>(::getpid()));
    ::unlink(path);

    trading_study::TickResearchPipeline p;
    expect(p.init(1000), "pipeline init");
    expect(p.open_store(path), "pipeline open store");
    const int n = 600;
    for (int i = 0; i < n; ++i) expect(p.ingest_depth(make_snap(i)), "pipeline ingest depth");
    expect(p.rows() == static_cast<uint64_t>(n) && p.rejected() == 0 && p.errors() == 0,
           "pipeline ingest counters");
    expect(p.engine().published() == n && p.first_exch_us() == make_snap(0).exch_us &&
               p.last_exch_us() == make_snap(n - 1).exch_us,
           "pipeline engine state");
    expect(p.commit_store(), "pipeline commit store");
    p.close_store();

    TickStoreReader sr;
    expect(sr.open(path), "pipeline store reopen");
    TickStoreMeta meta{};
    expect(sr.meta(meta) && meta.rows == static_cast<uint64_t>(n) && meta.versions == 1,
           "pipeline store meta");
    TickFrame stored;
    expect(sr.read_all(0, stored) && tickcol_frame_checksum(stored.view()) == p.engine().checksum(),
           "pipeline store matches engine");
    const uint32_t proj[2] = {0, 4};
    TickFrame pout;
    expect(sr.read_range(1, make_snap(100).exch_us, make_snap(149).exch_us, pout, proj, 2) &&
               pout.rows == 50 && pout.cols[1].data()[0] == make_snap(100).last_px,
           "pipeline store range projection");
    sr.close();

    TickBarConfig bc;
    bc.time_col = kTickQuoteExch;
    bc.price_col = kTickQuoteLastPx;
    bc.qty_col = kTickQuoteLastQty;
    bc.span_us = 1000000;
    TickFrame bars;
    expect(p.build_bars(bc, INT64_MIN, INT64_MAX, bars) && bars.rows == 6 && bars.rows > 0,
           "pipeline bars");
    TickQuoteStatsCfg qc;
    TickFrame stats;
    expect(p.build_quote_stats(qc, stats) && stats.rows == n && stats.cols[0].data()[0] > 0,
           "pipeline quote stats");

    TickFeatureBuilder fb;
    expect(fb.add("last_px", TickFeatureKind::Raw, kTickQuoteLastPx), "pipeline feature raw");
    expect(fb.add("spread", TickFeatureKind::Spread), "pipeline feature spread");
    expect(fb.add("imb", TickFeatureKind::Imbalance), "pipeline feature imbalance");
    expect(fb.add("ret", TickFeatureKind::ReturnPpm, kTickQuoteLastPx, 1), "pipeline feature return");
    expect(fb.add("sma8", TickFeatureKind::Sma, kTickQuoteLastPx, 8), "pipeline feature sma");
    expect(fb.add("ema8", TickFeatureKind::Ema, kTickQuoteLastPx, 8), "pipeline feature ema");
    TickTensor tensor;
    float* scratch = static_cast<float*>(tickcol_aligned_alloc(static_cast<std::size_t>(n) * sizeof(float)));
    expect(scratch != nullptr && p.build_features(fb, tensor, scratch, n), "pipeline features");
    std::free(scratch);
    expect(tensor.rows() == n && tensor.cols() == 6 && !std::isnan(tensor.at(n - 1, 4)),
           "pipeline tensor shape/values");

    char npy[160];
    std::snprintf(npy, sizeof npy, "/tmp/pitlane_trading_tickcol_%d.npy", static_cast<int>(::getpid()));
    ::unlink(npy);
    char err[128];
    expect(tensor.write_npy(npy, err, sizeof err), "pipeline tensor npy write");
    std::FILE* nf = std::fopen(npy, "rb");
    expect(nf != nullptr, "pipeline npy open");
    if (nf) {
        unsigned char hdr[10];
        expect(std::fread(hdr, 1, sizeof hdr, nf) == sizeof hdr && std::memcmp(hdr, "\x93NUMPY\x01\x00", 8) == 0,
               "pipeline npy header");
        std::fclose(nf);
    }
    ::unlink(npy);

    // Append to the existing store version and verify v1 stays immutable.
    trading_study::TickResearchPipeline p2;
    expect(p2.init(200), "pipeline2 init");
    expect(p2.open_store(path, true), "pipeline2 open append");
    for (int i = n; i < n + 100; ++i) expect(p2.ingest_depth(make_snap(i)), "pipeline2 ingest");
    expect(p2.commit_store(), "pipeline2 commit");
    p2.close_store();
    TickStoreReader sr2;
    expect(sr2.open(path), "pipeline2 store reopen");
    TickFrame v1;
    TickFrame v2;
    expect(sr2.read_all(1, v1) && v1.rows == n, "pipeline store v1 immutable");
    expect(sr2.read_all(2, v2) && v2.rows == n + 100, "pipeline store v2 appends");
    sr2.close();
    ::unlink(path);

    // Raw frame path, rejection counters, timestamp monotonicity and capacity.
    trading_study::TickResearchPipeline pr;
    expect(pr.init(4), "raw pipeline init");
    RawFrame raw{};
    std::memcpy(raw.instrument, "600000", 7);
    std::memcpy(raw.update_time, "09:30:00", 9);
    raw.update_ms = 500;
    raw.bid_px[0] = 100.5;
    raw.bid_qty[0] = 12.0;
    raw.ask_px[0] = 101.0;
    raw.ask_qty[0] = 15.0;
    raw.last_px = 100.75;
    expect(pr.ingest_raw(raw, 1699000000ll * 1000000ll), "raw pipeline ingest");
    expect(pr.rows() == 1 && pr.engine().view().cols[kTickQuoteBidPx][0] == 1005000, "raw pipeline value");
    DepthSnap bad = make_snap(0);
    bad.n_ask = 0;
    expect(!pr.ingest_depth(bad) && pr.rejected() == 1, "pipeline counts invalid quote");
    DepthSnap older = make_snap(0);
    older.exch_us = 1699000000000000ll;
    expect(!pr.ingest_depth(older) && pr.errors() == 1 && pr.rows() == 1, "pipeline rejects timestamp regression");
    for (int i = 0; i < 10; ++i) {
        DepthSnap s = make_snap(100 + i);
        if (i < 3) expect(pr.ingest_depth(s), "pipeline fill capacity");
        else {
            expect(!pr.ingest_depth(s), "pipeline stops at capacity");
            break;
        }
    }
    expect(pr.rows() == 4 && pr.engine().published() == 4, "pipeline capacity bound");
}

} // namespace

int main() {
    test_conversion();
    test_pipeline();
    if (g_fails) {
        std::fprintf(stderr, "%d trading ts research check(s) failed\n", g_fails);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
