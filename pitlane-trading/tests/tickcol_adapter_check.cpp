// Tests for the console tickcol adapter layer: built-in tickcol operations,
// catalog snapshots, CSV import, feature export, external plugin loading and
// config persistence.

#include "ops/tickcol_ops.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int failures = 0;

void check(bool cond, const char* what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

std::string read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void write_file(const std::string& path, const std::string& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << data;
}

std::string make_temp_dir() {
    char templ[] = "/tmp/pitlane_tickcol_adapter_XXXXXX";
    char* p = ::mkdtemp(templ);
    if (!p) {
        std::perror("mkdtemp");
        std::exit(2);
    }
    return std::string(p);
}

}  // namespace

int main() {
    const std::string dir = make_temp_dir();
    const std::string conf = dir + "/tickcol.conf";
    const std::string root = dir + "/tickcol";
    const std::string snap = dir + "/tickcol_snapshot.tsv";
    const std::string work = dir + "/work";
    std::filesystem::create_directories(work);
    write_file(conf, "# test ops conf\n");

    const std::string csv1 = dir + "/quotes1.csv";
    write_file(csv1,
               "exch_us,local_us,bid_px,ask_px,last_px,bid_qty,ask_qty,last_qty\n"
               "1000000,1000001,100,102,101,10,12,1\n"
               "1200000,1200001,101,103,102,11,13,2\n"
               "2400000,2400001,102,104,103,12,14,3\n"
               "2600000,2600001,103,105,104,13,15,4\n"
               "3600000,3600001,104,106,105,14,16,5\n");
    const std::string csv2 = dir + "/quotes2.csv";
    write_file(csv2,
               "exch_us,local_us,bid_px,ask_px,last_px,bid_qty,ask_qty,last_qty\n"
               "3800000,3800001,105,107,106,15,17,6\n"
               "4000000,4000001,106,108,107,16,18,7\n");

    trading_ops::TickcolManager m;
    m.init(conf.c_str(), root.c_str(), snap.c_str(), work.c_str());
#ifdef PITLANE_TRADING_HAS_TICKCOL
    {
        const auto st = m.status();
        check(st.loaded, "builtin adapter loaded");
        check(std::string(st.info.id) == "builtin", "builtin adapter id");
        check((st.info.caps & pitlane::tickcol::kCapImport) != 0, "builtin import capability");
        std::string err;
        pitlane::tickcol::ImportRequest q{};
        q.csv_path = csv1.c_str();
        q.market = "astock";
        q.instrument = "600519";
        q.freq = "tick";
        q.append = false;
        q.compression = 0;
        q.level = 1;
        pitlane::tickcol::ImportResult ir{};
        check(m.import_csv(q, ir, err), "builtin import csv");
        check(ir.rows == 5, "builtin import rows");
        check(ir.versions == 1, "builtin import versions");
        check(std::string(ir.path).find("/astock/600519/tick.tkc") != std::string::npos, "builtin import path");

        std::vector<trading_ops::TickcolPartition> parts;
        check(m.catalog(parts, err), "builtin catalog");
        check(parts.size() == 1, "builtin catalog one partition");
        if (!parts.empty()) {
            check(parts[0].rows == 5, "builtin catalog rows");
            check(parts[0].columns == 8, "builtin catalog columns");
            check(parts[0].version >= 1, "builtin catalog version");
            check(parts[0].digest != 0, "builtin catalog digest");
            check(std::string(parts[0].schema).find("exch_us") != std::string::npos, "builtin catalog schema");
        }

        trading_ops::TickcolSnapshot snapshot;
        check(m.build_snapshot(snapshot, err), "builtin build snapshot");
        check(snapshot.adapter == "builtin", "snapshot adapter id");
        check(snapshot.parts.size() == 1, "snapshot parts");
        check(!read_file(snap).empty(), "snapshot file exists");
        trading_ops::TickcolDiffReport rep;
        check(m.verify_snapshot(rep, err), "builtin verify snapshot");
        check(rep.ok, "builtin snapshot initially clean");

        pitlane::tickcol::BarRequest br{};
        br.market = "astock";
        br.instrument = "600519";
        br.freq = "tick";
        br.interval_us = 1000000;
        std::vector<trading_ops::TickcolBar> bars;
        check(m.bars(br, bars, err), "builtin bars query");
        check(!bars.empty(), "builtin bars non-empty");
        check(bars[0].high >= bars[0].low, "builtin bar high/low");

        pitlane::tickcol::QuoteStatsRequest sr{};
        sr.market = "astock";
        sr.instrument = "600519";
        sr.freq = "tick";
        std::vector<trading_ops::TickcolQuoteStat> stats;
        check(m.quote_stats(sr, stats, err), "builtin quote stats query");
        check(stats.size() == 5, "builtin quote stats rows");
        check(stats[0].spread == 2, "builtin quote stats spread");
        check(stats[0].mid_x2 == 202, "builtin quote stats mid");

        pitlane::tickcol::FeatureRequest fr{};
        fr.market = "astock";
        fr.instrument = "600519";
        fr.freq = "tick";
        fr.limit = 3;
        trading_ops::TickcolFeatureResult fout;
        check(m.features(fr, fout, err), "builtin features query");
        check(fout.rows == 3, "builtin features limit");
        check(fout.ncols == 6, "builtin features ncols");
        check(std::string(fout.names[0]) == "last_px", "builtin feature name");

        const std::string npy = dir + "/features.npy";
        trading_ops::TickcolFeatureResult all{};
        check(m.export_features_npy(fr, npy.c_str(), all, err), "builtin export npy");
        const std::string bytes = read_file(npy);
        check(bytes.size() > 10 && static_cast<unsigned char>(bytes[0]) == 0x93 && bytes[1] == 'N' &&
                  bytes[2] == 'U' && bytes[3] == 'M' && bytes[4] == 'P' && bytes[5] == 'Y',
              "builtin npy magic");

        pitlane::tickcol::ImportRequest q2 = q;
        q2.csv_path = csv2.c_str();
        q2.append = true;
        pitlane::tickcol::ImportResult ir2{};
        check(m.import_csv(q2, ir2, err), "builtin append csv");
        check(ir2.rows == 2, "builtin append rows");
        check(ir2.versions == 2, "builtin append versions");
        check(m.verify_snapshot(rep, err), "builtin verify after append");
        check(!rep.ok && rep.changed >= 1, "builtin snapshot drift detected");
        check(rep.delta_rows == 2, "builtin snapshot delta rows");

        write_file(snap, read_file(snap) + "tamper\n");
        check(!m.verify_snapshot(rep, err), "tampered snapshot rejected");
        check(m.build_snapshot(snapshot, err), "builtin rebuild snapshot");
        check(m.verify_snapshot(rep, err) && rep.ok, "builtin snapshot clean after rebuild");

        // Simple header mapping is accepted as well.
        const std::string csv3 = dir + "/simple.csv";
        write_file(csv3,
                   "ts_us,bid,ask,last,bid_qty,ask_qty\n"
                   "5000000,110,112,111,20,21\n"
                   "5200000,111,113,112,21,22\n");
        pitlane::tickcol::ImportRequest q3 = q;
        q3.csv_path = csv3.c_str();
        q3.instrument = "000001";
        q3.append = false;
        pitlane::tickcol::ImportResult ir3{};
        check(m.import_csv(q3, ir3, err), "builtin simple csv import");
        check(ir3.rows == 2, "builtin simple csv rows");
        check(m.catalog(parts, err) && parts.size() == 2, "builtin catalog two partitions");
    }
#else
    {
        const auto st = m.status();
        check(!st.loaded, "builtin unavailable in tickcol-off build");
    }
#endif

    // External shared-library adapter through the same manager and contract.
    {
        std::string err;
        const std::string mock_path = PITLANE_TEST_MOCK_ADAPTER_PATH;
        check(m.reload(mock_path, "mock://dataset", "", "", err), "load external mock adapter");
        const auto st = m.status();
        check(st.loaded && std::string(st.info.id) == "mock-ext", "mock adapter info");
        check(std::string(st.info.name) == "Mock external tickcol", "mock adapter name");
        check(st.cfg.root == "mock://dataset", "mock adapter root");
        check(st.cfg.adapter == mock_path, "mock adapter config path");

        std::vector<trading_ops::TickcolPartition> parts;
        check(m.catalog(parts, err) && parts.size() == 1, "mock catalog");
        if (!parts.empty()) {
            check(std::string(parts[0].market) == "mock", "mock partition market");
            check(parts[0].rows == 100, "mock partition rows");
            check(parts[0].digest == 0x1122334455667788ull, "mock partition digest");
        }
        pitlane::tickcol::BarRequest br{};
        br.market = "mock";
        br.instrument = "EXT";
        br.freq = "tick";
        br.interval_us = 1000000;
        std::vector<trading_ops::TickcolBar> bars;
        check(m.bars(br, bars, err) && bars.size() == 2, "mock bars");
        pitlane::tickcol::QuoteStatsRequest sr{};
        sr.market = "mock";
        sr.instrument = "EXT";
        sr.freq = "tick";
        std::vector<trading_ops::TickcolQuoteStat> stats;
        check(m.quote_stats(sr, stats, err) && stats.size() == 1, "mock stats");
        pitlane::tickcol::FeatureRequest fr{};
        fr.market = "mock";
        fr.instrument = "EXT";
        fr.freq = "tick";
        trading_ops::TickcolFeatureResult fout;
        check(m.features(fr, fout, err) && fout.rows == 2 && fout.ncols == 2, "mock features");
        pitlane::tickcol::ImportRequest ir{};
        ir.csv_path = csv1.c_str();
        ir.market = "mock";
        ir.instrument = "EXT";
        ir.freq = "tick";
        pitlane::tickcol::ImportResult iout{};
        check(!m.import_csv(ir, iout, err), "mock import unsupported");

        trading_ops::TickcolSnapshot snapshot;
        check(m.build_snapshot(snapshot, err), "mock build snapshot");
        check(snapshot.adapter == "mock-ext", "mock snapshot adapter id");
        trading_ops::TickcolDiffReport rep;
        check(m.verify_snapshot(rep, err) && rep.ok, "mock snapshot clean");

        const std::string npy = dir + "/mock_features.npy";
        trading_ops::TickcolFeatureResult all{};
        check(m.export_features_npy(fr, npy.c_str(), all, err), "mock export npy");
        check(read_file(npy).size() > 10, "mock npy written");

        // Failed reload must keep the previous adapter active.
        check(!m.reload(mock_path, "mock://dataset", "fail_config", "", err), "mock bad config rejected");
        check(m.status().loaded && std::string(m.status().info.id) == "mock-ext", "previous adapter kept");

        // Config persistence reloads the external adapter in a fresh manager.
        trading_ops::TickcolManager m2;
        m2.init(conf.c_str(), root.c_str(), snap.c_str(), work.c_str());
        const auto st2 = m2.status();
        check(st2.loaded && std::string(st2.info.id) == "mock-ext", "config persistence reloads mock adapter");
        check(std::string(st2.cfg.adapter) == mock_path, "config persistence adapter path");
        const std::string conf_text = read_file(dir + "/tickcol.conf");
        check(conf_text.find("adapter = " + mock_path) != std::string::npos, "tickcol.conf saved adapter");
        check(conf_text.find("root = mock://dataset") != std::string::npos, "tickcol.conf saved root");
    }

    std::filesystem::remove_all(dir);
    if (failures) {
        std::fprintf(stderr, "tickcol adapter tests failed: %d\n", failures);
        return 1;
    }
    std::printf("tickcol adapter tests passed\n");
    return 0;
}
