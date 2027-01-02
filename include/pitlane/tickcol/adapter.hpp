#pragma once

// Stable adapter contract between the pitlane-trading console and a
// tickcol-like columnar market-data backend. The console only talks to this
// interface, so the built-in tickcol implementation and an external project
// plugin expose the same catalog, snapshot, query, feature and import
// operations to the console.
//
// An external adapter builds a shared library against this header and exports
// the three C symbols below. The console loads it with dlopen() when
// tickcol.conf selects its path. The adapter is a cold-path object owned by
// the console HTTP thread; it must not be used from the trading hot path.

#include <cstdint>
#include <vector>

namespace pitlane::tickcol {

inline constexpr uint32_t kAbiVersion = 1;

enum : uint32_t {
    kCapCatalog = 1u << 0,
    kCapBars = 1u << 1,
    kCapQuoteStats = 1u << 2,
    kCapFeatures = 1u << 3,
    kCapImport = 1u << 4,
    kCapPinnedRead = 1u << 5,
};

struct AdapterInfo {
    char id[32]{};
    char name[96]{};
    char version[32]{};
    char description[192]{};
    uint32_t caps{0};
};

struct AdapterConfig {
    const char* root{nullptr};
    const char* work_dir{nullptr};
    const char* options{nullptr};
};

struct Partition {
    char market[32]{};
    char instrument[64]{};
    char freq[32]{};
    char locator[512]{};
    char schema[256]{};
    uint32_t version{0};
    uint32_t blocks{0};
    uint32_t columns{0};
    uint64_t rows{0};
    uint64_t bytes{0};
    uint64_t digest{0};
    int64_t first_ts{0};
    int64_t last_ts{0};
};

struct BarRequest {
    const char* market{nullptr};
    const char* instrument{nullptr};
    const char* freq{nullptr};
    int64_t interval_us{1000000};
    int64_t since{INT64_MIN};
    int64_t until{INT64_MAX};
    uint32_t version{0};
    uint32_t limit{0};
};

struct Bar {
    int64_t start_us{0};
    int64_t open{0};
    int64_t high{0};
    int64_t low{0};
    int64_t close{0};
    int64_t volume{0};
    int64_t amount{0};
};

struct QuoteStatsRequest {
    const char* market{nullptr};
    const char* instrument{nullptr};
    const char* freq{nullptr};
    int64_t since{INT64_MIN};
    int64_t until{INT64_MAX};
    uint32_t version{0};
    uint32_t limit{0};
};

struct QuoteStat {
    int64_t exch_us{0};
    int64_t spread{0};
    int64_t mid_x2{0};
    int64_t imbalance_ppm{0};
};

struct FeatureRequest {
    const char* market{nullptr};
    const char* instrument{nullptr};
    const char* freq{nullptr};
    int64_t since{INT64_MIN};
    int64_t until{INT64_MAX};
    uint32_t version{0};
    uint32_t limit{0};
};

struct FeatureResult {
    static constexpr int kMaxCols = 8;
    char names[kMaxCols][24]{};
    int ncols{0};
    int64_t rows{0};
    std::vector<float> data;
};

struct ImportRequest {
    const char* csv_path{nullptr};
    const char* market{nullptr};
    const char* instrument{nullptr};
    const char* freq{nullptr};
    bool append{false};
    uint8_t compression{0};  // 0 none, 1 zstd
    int level{1};
};

struct ImportResult {
    uint64_t rows{0};
    uint64_t bytes{0};
    uint32_t versions{0};
    char path[512]{};
};

inline void set_error(char* err, int cap, const char* msg) noexcept {
    if (!err || cap <= 0) return;
    if (!msg) msg = "tickcol adapter error";
    int i = 0;
    while (msg[i] && i + 1 < cap) {
        err[i] = msg[i];
        ++i;
    }
    err[i] = 0;
}

class Adapter {
public:
    virtual ~Adapter() = default;

    virtual AdapterInfo info() const = 0;

    virtual bool configure(const AdapterConfig& cfg, char* err, int cap) = 0;

    virtual bool catalog(std::vector<Partition>& out, char* err, int cap) = 0;

    virtual bool bars(const BarRequest& req, std::vector<Bar>& out, char* err, int cap) = 0;

    virtual bool quote_stats(const QuoteStatsRequest& req, std::vector<QuoteStat>& out, char* err, int cap) = 0;

    virtual bool features(const FeatureRequest& /*req*/, FeatureResult& /*out*/, char* err, int cap) {
        set_error(err, cap, "features unsupported by adapter");
        return false;
    }

    virtual bool import_csv(const ImportRequest& /*req*/, ImportResult& /*out*/, char* err, int cap) {
        set_error(err, cap, "import unsupported by adapter");
        return false;
    }
};

using CreateFn = Adapter* (*)();
using DestroyFn = void (*)(Adapter*);
using AbiFn = uint32_t (*)();

// External adapter shared libraries must export these C symbols:
//   uint32_t pl_tickcol_adapter_abi();
//   pitlane::tickcol::Adapter* pl_tickcol_adapter_create();
//   void pl_tickcol_adapter_destroy(pitlane::tickcol::Adapter*);
// The ABI function returns kAbiVersion. The plugin must be built with a
// compatible C++ ABI and standard library version.

}  // namespace pitlane::tickcol
