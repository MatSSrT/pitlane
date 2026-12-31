#include "pitlane/tickcol/catalog.hpp"
#include "pitlane/tickcol/engine.hpp"
#include "pitlane/tickcol/ops.hpp"
#include "pitlane/tickcol/raw_ingest.hpp"
#include "pitlane/tickcol/replica.hpp"
#include "pitlane/tickcol/store.hpp"
#include "pitlane/tickcol/tensor.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <thread>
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

void cleanup(const char* path) { ::unlink(path); }

struct QuoteRow {
    int64_t v[kTickQuoteColumns];
};

QuoteRow fixed_quote(int r) {
    QuoteRow q{};
    const int64_t t = 1700000000000000ll + static_cast<int64_t>(r) * 1000;
    const int64_t bid = 10000 + ((r * 37) % 200);
    const int64_t ask = bid + 10 + (r % 5);
    q.v[kTickQuoteExch] = t;
    q.v[kTickQuoteLocal] = t + 5;
    q.v[kTickQuoteBidPx] = bid;
    q.v[kTickQuoteAskPx] = ask;
    q.v[kTickQuoteLastPx] = bid + (r % 7);
    q.v[kTickQuoteBidQty] = 10 + (r % 50);
    q.v[kTickQuoteAskQty] = 10 + ((r * 7) % 50);
    q.v[kTickQuoteLastQty] = (r % 3 == 0) ? 0 : 1 + (r % 9);
    return q;
}

bool decode_custom16(const uint8_t* f, uint32_t len, int64_t* const* out) noexcept {
    if (!f || !out || len != 16) return false;
    int64_t ts = 0;
    int32_t bid = 0;
    int32_t ask = 0;
    std::memcpy(&ts, f, 8);
    std::memcpy(&bid, f + 8, 4);
    std::memcpy(&ask, f + 12, 4);
    *out[kTickQuoteExch] = ts;
    *out[kTickQuoteLocal] = ts + 1;
    *out[kTickQuoteBidPx] = bid;
    *out[kTickQuoteAskPx] = ask;
    *out[kTickQuoteLastPx] = bid;
    *out[kTickQuoteBidQty] = 10;
    *out[kTickQuoteAskQty] = 20;
    *out[kTickQuoteLastQty] = 0;
    return true;
}

void check_ops() {
    TickSchema s = tickcol_quote_schema();
    expect(s.valid() && s.ncols == kTickQuoteColumns, "quote schema valid");
    expect(s.find("last_px") == kTickQuoteLastPx && s.find("missing") == -1, "schema find");
    expect(!s.add("exch_us") && !s.add(""), "schema reject duplicate/empty");
    TickSchema bad;
    expect(!bad.valid(), "empty schema invalid");

    TickFrame f;
    expect(f.init(s), "frame init");
    const int64_t rows[5][kTickQuoteColumns] = {
        {1000000, 1000010, 10000, 10010, 10005, 10, 30, 5},
        {1200000, 1200010, 10010, 10020, 10015, 30, 10, 2},
        {2000000, 2000010, 10020, 10030, 10025, 20, 20, 0},
        {2500000, 2500010, 10010, 10040, 10030, 40, 10, 7},
        {4000000, 4000010, 10000, 10020, 10010, 15, 25, 4},
    };
    for (int i = 0; i < 5; ++i) expect(f.push_row(rows[i]), "frame push");
    TickFrameView v = f.view();
    expect(v.valid() && v.rows == 5, "frame view");
    expect(v.slice(1, 4).rows == 3 && v.slice(1, 4).cols[4][0] == 10015, "view slice");

    int64_t b = 0, e = 0;
    expect(tickcol_slice_bounds(v, 0, 1200000, 2500000, b, e) && b == 1 && e == 4, "slice bounds inclusive");
    expect(tickcol_slice_bounds(v, 0, 1200001, 2499999, b, e) && b == 2 && e == 3, "slice bounds inner");
    expect(!tickcol_slice_bounds(v, 0, 200, 100, b, e), "slice bounds invalid");

    TickFrame bars;
    TickBarConfig bc;
    bc.time_col = 0;
    bc.price_col = 4;
    bc.qty_col = 7;
    bc.span_us = 1000000;
    expect(tickcol_bars(v, bc, 0, 10000000, bars), "bars build");
    expect(bars.rows == 3, "bars count");
    const int64_t* bd = bars.cols[0].data();
    expect(bd[0] == 1000000 && bd[1] == 2000000 && bd[2] == 4000000, "bars buckets");
    const int64_t* bo = bars.cols[1].data();
    const int64_t* bh = bars.cols[2].data();
    const int64_t* bl = bars.cols[3].data();
    const int64_t* bcl = bars.cols[4].data();
    const int64_t* bv = bars.cols[5].data();
    const int64_t* ba = bars.cols[6].data();
    expect(bo[0] == 10005 && bh[0] == 10015 && bl[0] == 10005 && bcl[0] == 10015 && bv[0] == 7 &&
               ba[0] == 10005 * 5 + 10015 * 2,
           "bar zero values");
    expect(bo[1] == 10025 && bh[1] == 10030 && bl[1] == 10025 && bcl[1] == 10030 && bv[1] == 7 &&
               ba[1] == 10030 * 7,
           "bar one values");
    expect(bo[2] == 10010 && bv[2] == 4 && ba[2] == 40040, "bar two values");
    TickFrame bars2;
    expect(tickcol_bars(v, bc, 2000000, 2500000, bars2) && bars2.rows == 1 && bars2.cols[1].data()[0] == 10025,
           "bar range filter");

    TickFrame sma;
    expect(tickcol_sma(v, 4, 2, sma), "sma build");
    expect(sma.rows == 5 && sma.cols[0].data()[0] == 0 && sma.cols[0].data()[1] == 10010 &&
               sma.cols[0].data()[2] == 10020 && sma.cols[0].data()[3] == 10027 && sma.cols[0].data()[4] == 10020,
           "sma values");
    expect(!tickcol_sma(v, 9, 2, sma) && !tickcol_sma(v, 4, 0, sma), "sma rejects bad args");

    TickFrame ema;
    expect(tickcol_ema(v, 4, 2, ema), "ema build");
    IntEma ref{};
    expect(ema_open(ref, 2, 10005), "ema reference open");
    bool ema_ok = ema.rows == 5 && ema.cols[0].data()[0] == 10005;
    for (int i = 1; i < 5 && ema_ok; ++i) {
        expect(ema_push(ref, rows[i][4]), "ema reference push");
        ema_ok = ema.cols[0].data()[i] == ref.v;
    }
    expect(ema_ok, "ema values");

    TickFrame qs;
    TickQuoteStatsCfg qc;
    expect(tickcol_quote_stats(v, qc, qs), "quote stats");
    expect(qs.rows == 5, "quote stats rows");
    const int64_t exp_spread[5] = {10, 10, 10, 30, 20};
    const int64_t exp_mid[5] = {20010, 20030, 20050, 20050, 20020};
    const int64_t exp_imb[5] = {250000, 750000, 500000, 800000, 375000};
    for (int i = 0; i < 5; ++i) {
        expect(qs.cols[0].data()[i] == exp_spread[i] && qs.cols[1].data()[i] == exp_mid[i] &&
                   qs.cols[2].data()[i] == exp_imb[i],
               "quote stats row");
    }
    TickFrame badqs;
    TickFrame badf;
    expect(badf.init(s), "bad frame init");
    int64_t badrow[kTickQuoteColumns] = {1, 2, 100, 101, 100, -1, 10, 0};
    expect(badf.push_row(badrow) && !tickcol_quote_stats(badf.view(), qc, badqs), "quote stats fail closed");

    TickFeatureBuilder fb;
    expect(fb.add("last_px", TickFeatureKind::Raw, kTickQuoteLastPx), "feature raw");
    expect(fb.add("spread", TickFeatureKind::Spread), "feature spread");
    expect(fb.add("mid", TickFeatureKind::Mid), "feature mid");
    expect(fb.add("imb", TickFeatureKind::Imbalance), "feature imbalance");
    expect(fb.add("ret", TickFeatureKind::ReturnPpm, kTickQuoteLastPx, 1), "feature return");
    expect(fb.add("sma2", TickFeatureKind::Sma, kTickQuoteLastPx, 2), "feature sma");
    expect(fb.add("ema2", TickFeatureKind::Ema, kTickQuoteLastPx, 2), "feature ema");
    TickTensor ten;
    expect(tickcol_build_features(v, fb, ten), "tensor build");
    expect(ten.rows() == 5 && ten.cols() == 7 && std::strcmp(ten.name(0), "last_px") == 0, "tensor shape names");
    expect(ten.at(0, 0) == 10005.0f && ten.at(1, 1) == 10.0f && ten.at(0, 2) == 10005.0f, "tensor raw/spread/mid");
    expect(std::fabs(ten.at(0, 3) - 0.25f) < 1e-6f && std::fabs(ten.at(1, 3) - 0.75f) < 1e-6f, "tensor imbalance");
    expect(std::isnan(ten.at(0, 4)) && ten.at(1, 4) > 900.0f && ten.at(1, 4) < 1100.0f, "tensor return");
    expect(std::isnan(ten.at(0, 5)) && ten.at(1, 5) == 10010.0f && ten.at(0, 6) == 10005.0f, "tensor sma/ema");

    char path[128];
    std::snprintf(path, sizeof path, "/tmp/pitlane_tickcol_check_%d.npy", static_cast<int>(::getpid()));
    cleanup(path);
    char err[128];
    expect(ten.write_npy(path, err, sizeof err), "tensor write npy");
    std::FILE* nf = std::fopen(path, "rb");
    expect(nf != nullptr, "npy open");
    if (nf) {
        unsigned char hdr[10];
        expect(std::fread(hdr, 1, sizeof hdr, nf) == sizeof hdr, "npy header read");
        expect(std::memcmp(hdr, "\x93NUMPY\x01\x00", 8) == 0, "npy magic/version");
        const int hlen = hdr[8] | (hdr[9] << 8);
        long total = 0;
        if (std::fseek(nf, 0, SEEK_END) == 0) total = std::ftell(nf);
        expect(hlen > 0 && total == 10 + hlen + 5 * 7 * 4, "npy size");
        std::fclose(nf);
    }
    cleanup(path);

    float* scratch = static_cast<float*>(tickcol_aligned_alloc(5 * sizeof(float)));
    expect(scratch != nullptr, "feature scratch alloc");
    TickTensor ten2;
    expect(tickcol_build_features(v, fb, ten2, scratch, 5) && ten2.rows() == 5 && ten2.cols() == 7,
           "tensor build with scratch");
    bool scratch_equal = true;
    for (int64_t i = 0; i < ten.rows() * ten.cols() && scratch_equal; ++i) {
        const float a = ten.data()[i];
        const float b2 = ten2.data()[i];
        scratch_equal = (std::isnan(a) && std::isnan(b2)) || a == b2;
    }
    expect(scratch_equal, "tensor scratch result matches");
    expect(tickcol_build_features(v, fb, ten2, scratch, 5), "tensor repeated build reuses output");
    std::free(scratch);
    TickFeatureBuilder fbad;
    expect(fbad.add("bad", TickFeatureKind::Raw, 99), "feature builder stores bad column");
    TickTensor tbad;
    expect(!tickcol_build_features(v, fbad, tbad), "feature rejects bad column");
    TickFeatureBuilder fzero;
    expect(fzero.add("ret", TickFeatureKind::ReturnPpm, kTickQuoteLastPx, 0), "feature builder stores zero period");
    expect(!tickcol_build_features(v, fzero, tbad), "feature rejects zero period");
    TickSchema os;
    expect(os.add("px"), "overflow schema add");
    TickFrame ovf;
    expect(ovf.init(os), "overflow frame init");
    int64_t big[1] = {INT64_MAX};
    expect(ovf.push_row(big) && ovf.push_row(big), "overflow rows");
    TickFrame ovf_sma;
    expect(!tickcol_sma(ovf.view(), 0, 2, ovf_sma), "sma fails closed on overflow");

    TickEngine eng;
    expect(eng.init(s, 8), "engine init");
    for (int i = 0; i < 5; ++i) expect(eng.append_row(rows[i]), "engine append");
    expect(eng.published() == 5 && eng.view().rows == 5 && eng.checksum() == tickcol_frame_checksum(v), "engine view checksum");
    int64_t extra[kTickQuoteColumns] = {5000000, 5000005, 10000, 10010, 10005, 10, 10, 1};
    for (int i = 0; i < 3; ++i) expect(eng.append_row(extra), "engine fill capacity");
    expect(!eng.append_row(extra), "engine capacity fail");
    expect(eng.slice(0, 5).rows == 5 && eng.slice(5, 8).rows == 3, "engine slice");
}

void check_store() {
    TickSchema s = tickcol_quote_schema();
    TickFrame f;
    expect(f.init(s), "store frame init");
    const int n = 2500;
    expect(f.reserve(n), "store frame reserve");
    for (int i = 0; i < n; ++i) {
        QuoteRow q = fixed_quote(i);
        expect(f.push_row(q.v), "store frame row");
    }
    const uint64_t want_sum = tickcol_frame_checksum(f.view());
    char path[128];
    std::snprintf(path, sizeof path, "/tmp/pitlane_tickcol_check_%d.tkc", static_cast<int>(::getpid()));
    cleanup(path);

    TickStoreWriter w;
    TickStoreOptions opt;
    opt.compression = TickCompression::Zstd;
    opt.level = 1;
    char ppath[256];
    expect(tickcol_store_path("/data/tickcol", "sse", "600000", "tick", ppath, sizeof ppath) &&
               std::strcmp(ppath, "/data/tickcol/sse/600000/tick.tkc") == 0,
           "store partition path");
    expect(!tickcol_store_path("/data/tickcol", "../sse", "600000", "tick", ppath, sizeof ppath), "store partition reject slash");
    expect(w.open(path, s, opt), "store open zstd");
    expect(w.append_rows(f.view()), "store append rows");
    expect(w.commit(), "store commit");
    expect(w.rows_written() == static_cast<uint64_t>(n) && w.versions() == 1, "store writer meta");
    w.close();

    TickStoreReader r;
    expect(r.open(path), "store reader open");
    TickStoreMeta m{};
    expect(r.meta(m), "store meta");
    expect(m.versions == 1 && m.blocks == 3 && m.rows == static_cast<uint64_t>(n) && m.columns == kTickQuoteColumns &&
               m.compression == TickCompression::Zstd && tickcol_schema_equal(r.schema(), s),
           "store meta values");
    const uint64_t raw_bytes = static_cast<uint64_t>(n) * kTickQuoteColumns * 8;
    expect(m.bytes < raw_bytes, "store zstd compressed");

    TickFrame out;
    expect(r.read_all(0, out), "store read all");
    expect(out.rows == n && tickcol_frame_checksum(out.view()) == want_sum, "store roundtrip checksum");
    expect(r.blocks_read() == 3, "store read all blocks");

    r.reset_counters();
    const uint32_t proj[3] = {0, 4, 5};
    TickFrame pout;
    const int64_t base = 1700000000000000ll;
    const int64_t since = base + 1200ll * 1000;
    const int64_t until = base + 1300ll * 1000;
    expect(r.read_range(1, since, until, pout, proj, 3), "store projection read");
    expect(pout.rows == 101 && pout.schema.ncols == 3, "store projection shape");
    expect(r.columns_read() == 3 && r.blocks_read() == 1, "store projection columns/blocks");
    bool proj_ok = true;
    const int64_t* p4 = pout.cols[1].data();
    const int64_t* p5 = pout.cols[2].data();
    for (int i = 0; i < 101 && proj_ok; ++i) {
        const QuoteRow q = fixed_quote(1200 + i);
        proj_ok = pout.cols[0].data()[i] == q.v[0] && p4[i] == q.v[4] && p5[i] == q.v[5];
    }
    expect(proj_ok, "store projection values");
    const uint32_t dproj[2] = {0, 0};
    TickFrame badp;
    expect(!r.read_range(1, since, until, badp, dproj, 2), "store rejects duplicate projection");
    const uint32_t badc[1] = {99};
    expect(!r.read_range(1, since, until, badp, badc, 1), "store rejects bad projection");

    r.close();
    TickStoreWriter wa;
    opt.append = true;
    expect(wa.open(path, s, opt), "store append reopen");
    TickFrame more;
    expect(more.init(s), "store more frame init");
    for (int i = 0; i < 100; ++i) {
        QuoteRow q = fixed_quote(n + i);
        expect(more.push_row(q.v), "store more row");
    }
    expect(wa.append_rows(more.view()), "store append rows 2");
    expect(wa.commit(), "store commit 2");
    expect(wa.versions() == 2 && wa.rows_written() == static_cast<uint64_t>(n + 100), "store writer v2 meta");
    wa.close();

    TickStoreReader r2;
    expect(r2.open(path), "store reader open v2");
    TickStoreMeta m2{};
    expect(r2.meta(m2) && m2.versions == 2 && m2.rows == static_cast<uint64_t>(n + 100), "store v2 meta");
    TickFrame v1;
    expect(r2.read_all(1, v1) && v1.rows == n && tickcol_frame_checksum(v1.view()) == want_sum, "store v1 immutable");
    TickFrame v2;
    expect(r2.read_all(2, v2) && v2.rows == n + 100, "store v2 all");
    r2.close();
    cleanup(path);

    char npath[128];
    std::snprintf(npath, sizeof npath, "/tmp/pitlane_tickcol_check_%d_raw.tkc", static_cast<int>(::getpid()));
    cleanup(npath);
    TickStoreWriter wn;
    TickStoreOptions on;
    on.compression = TickCompression::None;
    expect(wn.open(npath, s, on) && wn.append_rows(f.view()) && wn.commit(), "store raw write");
    wn.close();
    TickStoreReader rn;
    expect(rn.open(npath), "store raw open");
    TickFrame rawout;
    expect(rn.read_all(0, rawout) && rawout.rows == n && tickcol_frame_checksum(rawout.view()) == want_sum,
           "store raw roundtrip");
    rn.close();
    cleanup(npath);

    // Truncate the zstd file after the first write to verify fail-closed open.
    TickStoreOptions fresh;
    fresh.compression = TickCompression::Zstd;
    fresh.level = 1;
    expect(w.open(path, s, fresh) && w.append_rows(f.view()) && w.commit(), "store corrupt setup write");
    w.close();
    struct stat st {};
    expect(::stat(path, &st) == 0 && st.st_size > 32, "store corrupt stat");
    expect(::truncate(path, st.st_size - 16) == 0, "store corrupt truncate");
    TickStoreReader rc;
    expect(!rc.open(path), "store truncated fails");
    cleanup(path);

    // Corrupt a compressed payload byte: block metadata stays valid, so open
    // succeeds and read-time per-column FNV verification fails closed.
    expect(w.open(path, s, fresh) && w.append_rows(f.view()) && w.commit(), "store payload corrupt setup");
    w.close();
    std::FILE* cf = std::fopen(path, "r+b");
    expect(cf != nullptr, "store payload corrupt open");
    if (cf) {
        const long victim = static_cast<long>(kTickStoreHeaderBytes + kTickBlockPrefixBytes + 3);
        expect(std::fseek(cf, victim, SEEK_SET) == 0, "store payload corrupt seek");
        int ch = std::fgetc(cf);
        expect(ch != EOF && std::fseek(cf, victim, SEEK_SET) == 0, "store payload corrupt read");
        expect(std::fputc(ch ^ 0x5A, cf) != EOF, "store payload corrupt write");
        std::fclose(cf);
    }
    TickStoreReader rbad;
    expect(rbad.open(path), "store payload corrupt open still parses");
    TickFrame badout;
    expect(!rbad.read_all(0, badout), "store payload hash mismatch fails read");
    rbad.close();
    cleanup(path);

    // Appending a row older than the last committed timestamp fails closed.
    char regpath[128];
    std::snprintf(regpath, sizeof regpath, "/tmp/pitlane_tickcol_check_%d_reg.tkc", static_cast<int>(::getpid()));
    cleanup(regpath);
    TickStoreWriter wr;
    expect(wr.open(regpath, s, fresh) && wr.append_rows(f.view()) && wr.commit(), "store reg setup");
    TickFrame back;
    expect(back.init(s), "store reg frame");
    QuoteRow oldq = fixed_quote(0);
    expect(back.push_row(oldq.v), "store reg old row");
    expect(!wr.append_rows(back.view()), "store rejects timestamp regression on append");
    wr.close();
    cleanup(regpath);
}


void check_raw_ingest() {
    TickSchema s = tickcol_quote_schema();
    char p64[128];
    char p32[128];
    char pbad[128];
    std::snprintf(p64, sizeof p64, "/tmp/pitlane_tickcol_check_%d_raw64.rq", static_cast<int>(::getpid()));
    std::snprintf(p32, sizeof p32, "/tmp/pitlane_tickcol_check_%d_raw32.rq", static_cast<int>(::getpid()));
    std::snprintf(pbad, sizeof pbad, "/tmp/pitlane_tickcol_check_%d_bad.rq", static_cast<int>(::getpid()));
    cleanup(p64);
    cleanup(p32);
    cleanup(pbad);
    const int n = 100;
    TickFrame want;
    expect(want.init(s), "raw want init");
    TickRawQuoteWriter w64;
    expect(w64.open(p64, TickRawLayout::I64x8, n), "raw open i64");
    for (int i = 0; i < n; ++i) {
        QuoteRow q = fixed_quote(i);
        q.v[kTickQuoteLocal] = q.v[kTickQuoteExch]; // I32x6 mirrors local_us from exchange stamp
        expect(want.push_row(q.v), "raw want push");
        expect(w64.append(q.v), "raw append i64");
    }
    expect(w64.finish(), "raw finish i64");
    w64.close();
    TickRawQuoteWriter w32;
    expect(w32.open(p32, TickRawLayout::I32x6, n), "raw open i32");
    for (int i = 0; i < n; ++i) {
        QuoteRow q = fixed_quote(i);
        q.v[kTickQuoteLocal] = q.v[kTickQuoteExch];
        expect(w32.append(q.v), "raw append i32");
    }
    expect(w32.finish(), "raw finish i32");
    w32.close();

    TickRawQuoteReader r64;
    expect(r64.open(p64), "raw reader open i64");
    TickEngine e64;
    expect(e64.init(s, n), "raw engine i64 init");
    expect(r64.pump(e64), "raw pump i64");
    expect(r64.decoded() == static_cast<uint64_t>(n) && r64.first_ts() == want.cols[0].data()[0] &&
               r64.last_ts() == want.cols[0].data()[n - 1],
           "raw reader timestamps");
    expect(e64.checksum() == tickcol_frame_checksum(want.view()), "raw i64 checksum");
    r64.close();

    TickRawQuoteReader r32;
    expect(r32.open(p32), "raw reader open i32");
    TickEngine e32;
    expect(e32.init(s, n), "raw engine i32 init");
    expect(r32.pump(e32), "raw pump i32");
    expect(e32.checksum() == tickcol_frame_checksum(want.view()), "raw i32 transcode checksum");
    r32.close();

    TickRawQuoteWriter wb;
    expect(wb.open(pbad, TickRawLayout::I64x8, 3), "raw bad open");
    for (int i = 0; i < 3; ++i) {
        QuoteRow q = fixed_quote(i);
        if (i == 1) q.v[0] -= 5000; // timestamp regression: fail closed
        q.v[kTickQuoteLocal] = q.v[kTickQuoteExch];
        expect(wb.append(q.v), "raw bad append");
    }
    expect(wb.finish(), "raw bad finish");
    wb.close();
    TickRawQuoteReader rb;
    expect(rb.open(pbad), "raw bad reader open");
    TickEngine eb;
    expect(eb.init(s, 8), "raw bad engine init");
    expect(!rb.pump(eb) && rb.decoded() == 1, "raw rejects timestamp regression");
    rb.close();
    cleanup(p64);
    cleanup(p32);
    cleanup(pbad);

    char pcustom[128];
    std::snprintf(pcustom, sizeof pcustom, "/tmp/pitlane_tickcol_check_%d_custom.rq", static_cast<int>(::getpid()));
    cleanup(pcustom);
    const int cn = 20;
    TickRawQuoteWriter wc;
    expect(wc.open_custom(pcustom, 3, 16, cn), "raw custom open");
    TickFrame wantc;
    expect(wantc.init(s), "raw custom want init");
    for (int i = 0; i < cn; ++i) {
        const int64_t t = 1700000000000000ll + static_cast<int64_t>(i) * 100;
        const int32_t bid = 12000 + i;
        const int32_t ask = bid + 5;
        char frame[16];
        std::memcpy(frame, &t, 8);
        std::memcpy(frame + 8, &bid, 4);
        std::memcpy(frame + 12, &ask, 4);
        expect(wc.append_raw(frame, sizeof frame), "raw custom append raw");
        const int64_t row[kTickQuoteColumns] = {t, t + 1, bid, ask, bid, 10, 20, 0};
        expect(wantc.push_row(row), "raw custom want row");
    }
    expect(!wc.append_raw(nullptr, 16), "raw custom rejects null frame");
    expect(wc.frames() == static_cast<uint64_t>(cn) && wc.finish(), "raw custom finish");
    wc.close();
    TickRawDecoderTable table;
    expect(table.add(TickRawDecoder{3, 16, &decode_custom16}), "raw decoder register");
    expect(!table.add(TickRawDecoder{3, 16, &decode_custom16}), "raw decoder rejects duplicate");
    expect(!table.add(TickRawDecoder{4, 0, &decode_custom16}), "raw decoder rejects bad size");
    TickRawQuoteReader rcustom;
    expect(!rcustom.open(pcustom), "raw unknown custom layout without table fails");
    expect(rcustom.open(pcustom, &table), "raw custom reader open");
    expect(rcustom.layout_id() == 3 && rcustom.frames() == static_cast<uint64_t>(cn), "raw custom reader meta");
    TickEngine ec;
    expect(ec.init(s, cn), "raw custom engine init");
    expect(rcustom.pump(ec), "raw custom pump");
    expect(ec.published() == cn && ec.checksum() == tickcol_frame_checksum(wantc.view()), "raw custom checksum");
    rcustom.close();
    cleanup(pcustom);
}

void check_engine_replica() {
    TickSchema s = tickcol_quote_schema();
    TickEngine eng;
    expect(eng.init(s, 1024), "concurrent engine init");
    std::atomic<bool> stop{false};
    std::atomic<int> torn{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_acquire)) {
            TickFrameView v = eng.view();
            for (int64_t i = 0; i < v.rows; ++i) {
                if (v.cols[kTickQuoteAskPx][i] <= v.cols[kTickQuoteBidPx][i]) torn.fetch_add(1, std::memory_order_relaxed);
                if (i > 0 && v.cols[kTickQuoteExch][i] < v.cols[kTickQuoteExch][i - 1])
                    torn.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
    TickFrame ref;
    expect(ref.init(s), "concurrent ref init");
    for (int i = 0; i < 500; ++i) {
        QuoteRow q = fixed_quote(i);
        expect(eng.append_row(q.v), "concurrent append");
        expect(ref.push_row(q.v), "concurrent ref push");
    }
    stop.store(true, std::memory_order_release);
    reader.join();
    expect(torn.load() == 0, "concurrent reader sees consistent rows");
    expect(eng.published() == 500 && eng.checksum() == tickcol_frame_checksum(ref.view()), "concurrent final state");

    static TickReplicaSet rs;
    expect(rs.init(s, 256, TickReplicaMode::Async), "replica async init");
    for (int i = 0; i < 100; ++i) {
        QuoteRow q = fixed_quote(i);
        expect(rs.append_row(q.v), "replica async append");
    }
    expect(rs.committed_index() == 100 && rs.leader().checksum() == rs.follower().checksum(),
           "replica async checksums");
    TickFrame lb;
    TickFrame fb;
    TickBarConfig bc;
    expect(tickcol_bars(rs.leader().view(), bc, 0, INT64_MAX, lb) && tickcol_bars(rs.follower().view(), bc, 0, INT64_MAX, fb) &&
               tickcol_frame_checksum(lb.view()) == tickcol_frame_checksum(fb.view()),
           "replica follower query");

    expect(rs.init(s, 256, TickReplicaMode::SemiSync), "replica semi init");
    for (int i = 0; i < 100; ++i) {
        QuoteRow q = fixed_quote(i);
        expect(rs.append_row(q.v), "replica semi append");
    }
    expect(rs.committed_index() == 100 && rs.leader().checksum() == rs.follower().checksum(),
           "replica semi checksums");
    expect(!rs.append_row(nullptr), "replica rejects null");
}

void check_catalog() {
    const TickSchema s = tickcol_quote_schema();
    char root[160];
    std::snprintf(root, sizeof root, "/tmp/pitlane_tickcol_cat_%d", static_cast<int>(::getpid()));
    char dir_m[200], dir_i1[220], dir_i2[220], dir_i3[220];
    std::snprintf(dir_m, sizeof dir_m, "%s/SH", root);
    std::snprintf(dir_i1, sizeof dir_i1, "%s/600000", dir_m);
    std::snprintf(dir_i2, sizeof dir_i2, "%s/600010", dir_m);
    std::snprintf(dir_i3, sizeof dir_i3, "%s/600020", dir_m);
    (void)::mkdir(root, 0755);
    (void)::mkdir(dir_m, 0755);
    (void)::mkdir(dir_i1, 0755);
    (void)::mkdir(dir_i2, 0755);
    (void)::mkdir(dir_i3, 0755);
    char p1[260], p2[260], p3[260], m1_path[220], m2_path[220];
    std::snprintf(p1, sizeof p1, "%s/1m.tkc", dir_i1);
    std::snprintf(p2, sizeof p2, "%s/1m.tkc", dir_i2);
    std::snprintf(p3, sizeof p3, "%s/1m.tkc", dir_i3);
    std::snprintf(m1_path, sizeof m1_path, "%s.m1", root);
    std::snprintf(m2_path, sizeof m2_path, "%s.m2", root);
    cleanup(p1);
    cleanup(p2);
    cleanup(p3);
    cleanup(m1_path);
    cleanup(m2_path);

    auto write_rows = [&](const char* path, int begin, int count, bool append) {
        TickStoreWriter w;
        TickStoreOptions opt;
        opt.compression = TickCompression::Zstd;
        opt.append = append;
        if (!w.open(path, s, opt)) return false;
        for (int i = 0; i < count; ++i) {
            QuoteRow q = fixed_quote(begin + i);
            if (!w.append_row(q.v)) return false;
        }
        const bool ok = w.commit();
        w.close();
        return ok;
    };
    expect(write_rows(p1, 0, 10, false), "catalog p1 initial");
    expect(write_rows(p2, 100, 6, false), "catalog p2 initial");

    char err[192]{};
    TickDatasetManifest m1{};
    expect(tickcol_catalog_build(root, m1, err, sizeof err, 123456000), "catalog build");
    expect(m1.partition_count == 2 && m1.created_us == 123456000, "catalog build count/time");
    expect(std::strcmp(m1.parts[0].instrument, "600000") == 0 && std::strcmp(m1.parts[1].instrument, "600010") == 0,
           "catalog sorted partitions");
    expect(m1.parts[0].rows == 10 && m1.parts[1].rows == 6 && m1.parts[0].versions == 1, "catalog partition rows");
    expect(std::strcmp(m1.parts[0].market, "SH") == 0 && std::strcmp(m1.parts[0].freq, "1m") == 0, "catalog keys");
    expect(m1.content_hash != 0 && std::strlen(m1.dataset_id) == 16 && m1.parent_id[0] == '\0', "catalog id");

    TickDatasetManifest m1b{};
    expect(tickcol_catalog_build(root, m1b, err, sizeof err, 999) && m1b.content_hash == m1.content_hash &&
               std::strcmp(m1b.dataset_id, m1.dataset_id) == 0 && m1b.created_us == 999,
           "catalog deterministic content hash");

    expect(tickcol_catalog_save(m1_path, m1, err, sizeof err), "catalog save");
    TickDatasetManifest loaded{};
    expect(tickcol_catalog_load(m1_path, loaded, err, sizeof err), "catalog load");
    expect(loaded.content_hash == m1.content_hash && loaded.created_us == m1.created_us &&
               loaded.partition_count == 2 && std::strcmp(loaded.dataset_id, m1.dataset_id) == 0,
           "catalog load identity");
    expect(loaded.parts[0].prefix_hash == m1.parts[0].prefix_hash && loaded.parts[0].commit_bytes == m1.parts[0].commit_bytes &&
               loaded.parts[1].rows == 6,
           "catalog load partitions");

    uint16_t sel[4]{};
    expect(tickcol_catalog_select(m1, "SH", "600010", nullptr, INT64_MIN, INT64_MAX, sel, 4) == 1 && sel[0] == 1,
           "catalog select instrument");
    expect(tickcol_catalog_select(m1, nullptr, nullptr, "1m", INT64_MIN, INT64_MAX, sel, 4) == 2 && sel[0] == 0 &&
               sel[1] == 1,
           "catalog select cap truncation count");
    expect(tickcol_catalog_select(m1, "SH", nullptr, "1m", INT64_MIN, INT64_MAX, nullptr, 0) == 2,
           "catalog select zero cap");
    expect(tickcol_catalog_select(m1, nullptr, nullptr, nullptr, 1, 0, sel, 4) == -1, "catalog select bad range");
    const int64_t p1_first = fixed_quote(0).v[kTickQuoteExch];
    const int64_t p1_last = fixed_quote(9).v[kTickQuoteExch];
    expect(tickcol_catalog_select(m1, nullptr, nullptr, nullptr, p1_first, p1_last, sel, 4) == 1 && sel[0] == 0,
           "catalog select time overlap");

    TickCatalogVerifyReport rep{};
    expect(tickcol_catalog_verify(root, m1, rep, err, sizeof err) && rep.ok && rep.checked == 2,
           "catalog verify initial");

    // Append to one partition: the new snapshot records more rows while the
    // older snapshot stays verifiable and readable at its pinned version.
    expect(write_rows(p1, 10, 10, true), "catalog p1 append");
    TickDatasetManifest m2{};
    expect(tickcol_catalog_build(root, m2, err, sizeof err, 123457000, m1.dataset_id), "catalog build v2");
    expect(m2.partition_count == 2 && m2.parts[0].rows == 20 && m2.parts[0].versions == 2 &&
               m2.content_hash != m1.content_hash && std::strcmp(m2.parent_id, m1.dataset_id) == 0,
           "catalog v2 lineage");
    TickCatalogDiff diff{};
    tickcol_catalog_diff(m1, m2, diff);
    expect(diff.changed == 1 && diff.added == 0 && diff.removed == 0 && diff.delta_rows == 10, "catalog diff counts");
    expect(diff.rows[0].mask & kTickCatalogRows && diff.rows[0].mask & kTickCatalogRange &&
               diff.rows[0].mask & kTickCatalogDigest && !(diff.rows[0].mask & kTickCatalogSchema),
           "catalog diff mask");
    expect(tickcol_catalog_verify(root, m1, rep, err, sizeof err) && rep.ok, "catalog v1 verify after append");
    expect(tickcol_catalog_verify(root, m2, rep, err, sizeof err) && rep.ok, "catalog v2 verify");

    TickFrame oldf{}, newf{};
    expect(tickcol_catalog_read(root, m1, 0, INT64_MIN, INT64_MAX, oldf, nullptr, 0, err, sizeof err) &&
               oldf.rows == 10,
           "catalog pinned v1 read");
    expect(tickcol_catalog_read(root, m2, 0, INT64_MIN, INT64_MAX, newf, nullptr, 0, err, sizeof err) &&
               newf.rows == 20,
           "catalog pinned v2 read");
    TickFrame ref_old{};
    expect(ref_old.init(s), "catalog ref init");
    for (int i = 0; i < 10; ++i) {
        QuoteRow q = fixed_quote(i);
        expect(ref_old.push_row(q.v), "catalog ref row");
    }
    expect(tickcol_frame_checksum(oldf.view()) == tickcol_frame_checksum(ref_old.view()), "catalog v1 content");
    TickFrame slicef{};
    const uint32_t proj[2] = {0, 4};
    expect(tickcol_catalog_read(root, m1, 0, p1_first, p1_first + 4000, slicef, proj, 2, err, sizeof err) &&
               slicef.rows == 5 && slicef.schema.ncols == 2,
           "catalog pinned range/projection");

    // New partition appears: old snapshots still verify, diff reports an add.
    expect(write_rows(p3, 200, 4, false), "catalog p3 initial");
    TickDatasetManifest m3{};
    expect(tickcol_catalog_build(root, m3, err, sizeof err, 123458000, m2.dataset_id), "catalog build v3");
    expect(m3.partition_count == 3, "catalog v3 count");
    tickcol_catalog_diff(m2, m3, diff);
    expect(diff.added == 1 && diff.changed == 0 && diff.delta_rows == 4, "catalog diff added");
    expect(tickcol_catalog_verify(root, m1, rep, err, sizeof err) && rep.ok, "catalog v1 verify with extra partition");

    // Tampered manifest checksum and truncated manifest fail closed.
    {
        std::FILE* f = std::fopen(m1_path, "rb");
        expect(f != nullptr, "catalog manifest reopen");
        std::string text;
        char buf[512];
        if (f) {
            std::size_t got = 0;
            while ((got = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
            std::fclose(f);
        }
        if (text.size() > 20) text[15] = text[15] == 'a' ? 'b' : (text[15] == 'b' ? 'c' : 'a');
        std::FILE* w = std::fopen(m2_path, "wb");
        if (w) {
            std::fwrite(text.data(), 1, text.size(), w);
            std::fclose(w);
        }
        TickDatasetManifest bad{};
        expect(!tickcol_catalog_load(m2_path, bad, err, sizeof err), "catalog rejects tampered manifest");
        std::FILE* w2 = std::fopen(m2_path, "wb");
        if (w2) {
            std::fwrite(text.data(), 1, text.size() > 8 ? text.size() - 8 : 0, w2);
            std::fclose(w2);
        }
        expect(!tickcol_catalog_load(m2_path, bad, err, sizeof err), "catalog rejects truncated manifest");
    }

    // Tampered committed prefix fails verification; missing file reported.
    {
        std::FILE* f = std::fopen(p1, "r+b");
        expect(f != nullptr, "catalog data reopen for tamper");
        if (f) {
            int byte = 0;
            (void)std::fseek(f, 300, SEEK_SET);
            const std::size_t r1 = std::fread(&byte, 1, 1, f);
            (void)std::fseek(f, 300, SEEK_SET);
            byte ^= 0x5A;
            const std::size_t w1 = std::fwrite(&byte, 1, 1, f);
            std::fclose(f);
            expect(r1 == 1 && w1 == 1, "catalog tamper write");
        }
        expect(!tickcol_catalog_verify(root, m1, rep, err, sizeof err) && rep.digest_bad == 1, "catalog rejects tamper");
        std::FILE* f2 = std::fopen(p1, "r+b");
        if (f2) {
            int byte = 0;
            (void)std::fseek(f2, 300, SEEK_SET);
            const std::size_t r2 = std::fread(&byte, 1, 1, f2);
            (void)std::fseek(f2, 300, SEEK_SET);
            byte ^= 0x5A;
            const std::size_t w2 = std::fwrite(&byte, 1, 1, f2);
            std::fclose(f2);
            expect(r2 == 1 && w2 == 1, "catalog restore write");
        }
        expect(tickcol_catalog_verify(root, m1, rep, err, sizeof err) && rep.ok, "catalog verify restored");
    }
    cleanup(m1_path);
    cleanup(m2_path);
    cleanup(p1);
    cleanup(p2);
    cleanup(p3);
    (void)::rmdir(dir_i1);
    (void)::rmdir(dir_i2);
    (void)::rmdir(dir_i3);
    (void)::rmdir(dir_m);
    (void)::rmdir(root);
}

} // namespace

int main() {
    check_ops();
    check_store();
    check_raw_ingest();
    check_engine_replica();
    check_catalog();
    if (g_fails) {
        std::fprintf(stderr, "%d ts check(s) failed\n", g_fails);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
