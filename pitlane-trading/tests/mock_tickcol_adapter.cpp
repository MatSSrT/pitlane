// Mock external tickcol-like adapter used to verify that pitlane-trading can
// load a shared-library backend and expose it through the same console API.

#include "pitlane/tickcol/adapter.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace pitlane::tickcol;

class MockTickcolAdapter final : public Adapter {
public:
    AdapterInfo info() const override {
        AdapterInfo out{};
        std::snprintf(out.id, sizeof out.id, "%s", "mock-ext");
        std::snprintf(out.name, sizeof out.name, "%s", "Mock external tickcol");
        std::snprintf(out.version, sizeof out.version, "%s", "0.9");
        std::snprintf(out.description, sizeof out.description, "%s", "mock external adapter for console contract tests");
        out.caps = kCapCatalog | kCapBars | kCapQuoteStats | kCapFeatures | kCapPinnedRead;
        return out;
    }

    bool configure(const AdapterConfig& cfg, char* err, int cap) override {
        if (!cfg.root || !cfg.root[0]) {
            set_error(err, cap, "root is required");
            return false;
        }
        root_ = cfg.root;
        if (cfg.options && std::strstr(cfg.options, "fail_config")) {
            set_error(err, cap, "mock adapter rejected options");
            return false;
        }
        return true;
    }

    bool catalog(std::vector<Partition>& out, char* err, int cap) override {
        (void)err;
        (void)cap;
        out.clear();
        Partition p{};
        std::snprintf(p.market, sizeof p.market, "%s", "mock");
        std::snprintf(p.instrument, sizeof p.instrument, "%s", "EXT");
        std::snprintf(p.freq, sizeof p.freq, "%s", "tick");
        std::snprintf(p.locator, sizeof p.locator, "%s", "mock://store/quote");
        std::snprintf(p.schema, sizeof p.schema, "%s", "mock:bid,ask,last");
        p.version = 3;
        p.blocks = 2;
        p.columns = 8;
        p.rows = 100;
        p.bytes = 4096;
        p.digest = 0x1122334455667788ull;
        p.first_ts = 1000000;
        p.last_ts = 2000000;
        out.push_back(p);
        return true;
    }

    bool bars(const BarRequest& req, std::vector<Bar>& out, char* err, int cap) override {
        if (!req.market || !req.instrument || !req.freq) {
            set_error(err, cap, "invalid bar request");
            return false;
        }
        out.clear();
        Bar a{};
        a.start_us = 1000000;
        a.open = 100;
        a.high = 110;
        a.low = 99;
        a.close = 105;
        a.volume = 10;
        a.amount = 1050;
        out.push_back(a);
        Bar b{};
        b.start_us = 2000000;
        b.open = 105;
        b.high = 115;
        b.low = 104;
        b.close = 112;
        b.volume = 20;
        b.amount = 2240;
        out.push_back(b);
        if (req.limit > 0 && out.size() > req.limit) out.erase(out.begin(), out.end() - req.limit);
        return true;
    }

    bool quote_stats(const QuoteStatsRequest& req, std::vector<QuoteStat>& out, char* err, int cap) override {
        if (!req.market || !req.instrument || !req.freq) {
            set_error(err, cap, "invalid stats request");
            return false;
        }
        out.clear();
        QuoteStat s{};
        s.exch_us = 1000000;
        s.spread = 2;
        s.mid_x2 = 201;
        s.imbalance_ppm = 120000;
        out.push_back(s);
        if (req.limit > 0 && out.size() > req.limit) out.erase(out.begin(), out.end() - req.limit);
        return true;
    }

    bool features(const FeatureRequest& req, FeatureResult& out, char* err, int cap) override {
        if (!req.market || !req.instrument || !req.freq) {
            set_error(err, cap, "invalid feature request");
            return false;
        }
        out = FeatureResult{};
        out.ncols = 2;
        out.rows = 2;
        std::snprintf(out.names[0], sizeof out.names[0], "%s", "mid");
        std::snprintf(out.names[1], sizeof out.names[1], "%s", "spread");
        out.data = {100.5f, 2.0f, 101.5f, 1.0f};
        if (req.limit > 0 && out.rows > static_cast<int64_t>(req.limit)) {
            const int64_t drop = out.rows - static_cast<int64_t>(req.limit);
            out.data.erase(out.data.begin(), out.data.begin() + static_cast<std::size_t>(drop) * out.ncols);
            out.rows = static_cast<int64_t>(req.limit);
        }
        return true;
    }

private:
    std::string root_;
};

}  // namespace

extern "C" {

uint32_t pl_tickcol_adapter_abi() { return pitlane::tickcol::kAbiVersion; }

pitlane::tickcol::Adapter* pl_tickcol_adapter_create() { return new MockTickcolAdapter(); }

void pl_tickcol_adapter_destroy(pitlane::tickcol::Adapter* p) { delete p; }

}
