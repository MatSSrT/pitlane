#pragma once

// Standardized feature-engineering tensor for AI/GPU handoff. Operators read
// columnar integer ticks and emit a contiguous float32 row-major matrix with
// named features, aligned for DMA/GDRCopy staging and directly writable as a
// NumPy .npy (v1.0) file (numpy / PyTorch / JAX load it unchanged).

#include "pitlane/tickcol/ops.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace pitlane {

enum class TickFeatureKind : uint8_t {
    Raw = 0,
    Spread = 1,
    Mid = 2,
    Imbalance = 3,
    ReturnPpm = 4,
    Sma = 5,
    Ema = 6,
};

struct TickFeatureSpec {
    char name[kTickNameCap]{};
    TickFeatureKind kind{TickFeatureKind::Raw};
    int col{0};
    int period{1};
};

struct TickFeatureBuilder {
    int bid_col{kTickQuoteBidPx};
    int ask_col{kTickQuoteAskPx};
    int bid_qty_col{kTickQuoteBidQty};
    int ask_qty_col{kTickQuoteAskQty};
    TickFeatureSpec feats[kTickMaxColumns]{};
    int nfeatures{0};

    bool add(const char* name, TickFeatureKind kind, int col = 0, int period = 1) noexcept {
        if (!name || !name[0] || nfeatures >= kTickMaxColumns) return false;
        const std::size_t len = std::strlen(name);
        if (len >= kTickNameCap) return false;
        for (int i = 0; i < nfeatures; ++i) {
            if (std::strcmp(feats[i].name, name) == 0) return false;
        }
        TickFeatureSpec& f = feats[nfeatures++];
        f = TickFeatureSpec{};
        std::memcpy(f.name, name, len);
        f.kind = kind;
        f.col = col;
        f.period = period;
        return true;
    }
};

class TickTensor {
public:
    TickTensor() = default;
    TickTensor(const TickTensor&) = delete;
    TickTensor& operator=(const TickTensor&) = delete;
    TickTensor(TickTensor&& o) noexcept : data_(o.data_), capacity_cells_(o.capacity_cells_), rows_(o.rows_), cols_(o.cols_) {
        std::memcpy(names_, o.names_, sizeof names_);
        o.data_ = nullptr;
        o.capacity_cells_ = 0;
        o.rows_ = 0;
        o.cols_ = 0;
    }
    TickTensor& operator=(TickTensor&& o) noexcept {
        if (this != &o) {
            release();
            data_ = o.data_;
            capacity_cells_ = o.capacity_cells_;
            rows_ = o.rows_;
            cols_ = o.cols_;
            std::memcpy(names_, o.names_, sizeof names_);
            o.data_ = nullptr;
            o.capacity_cells_ = 0;
            o.rows_ = 0;
            o.cols_ = 0;
        }
        return *this;
    }
    ~TickTensor() { release(); }

    bool allocate(int64_t rows, int cols, const TickFeatureSpec* specs = nullptr) noexcept {
        if (rows < 0 || cols <= 0 || cols > kTickMaxColumns) return false;
        const uint64_t cells = static_cast<uint64_t>(rows) * static_cast<uint64_t>(cols);
        if (cells > static_cast<uint64_t>(static_cast<std::size_t>(-1) / sizeof(float))) return false;
        if (cells > capacity_cells_) {
            std::free(data_);
            data_ = nullptr;
            capacity_cells_ = 0;
            data_ = static_cast<float*>(tickcol_aligned_alloc(static_cast<std::size_t>(cells) * sizeof(float)));
            if (!data_) {
                rows_ = 0;
                cols_ = 0;
                return false;
            }
            capacity_cells_ = cells;
        }
        bool same_names = specs != nullptr && cols == cols_;
        if (same_names) {
            for (int c = 0; c < cols; ++c) {
                if (std::memcmp(names_[c], specs[c].name, kTickNameCap) != 0) {
                    same_names = false;
                    break;
                }
            }
        }
        rows_ = rows;
        cols_ = cols;
        if (!same_names) {
            std::memset(names_, 0, sizeof names_);
            if (specs) {
                for (int c = 0; c < cols; ++c) {
                    const std::size_t len = std::strlen(specs[c].name);
                    if (len >= kTickNameCap) {
                        release();
                        return false;
                    }
                    std::memcpy(names_[c], specs[c].name, len);
                }
            }
        }
        return true;
    }

    void release() noexcept {
        std::free(data_);
        data_ = nullptr;
        capacity_cells_ = 0;
        rows_ = 0;
        cols_ = 0;
        std::memset(names_, 0, sizeof names_);
    }

    int64_t rows() const noexcept { return rows_; }
    int cols() const noexcept { return cols_; }
    const float* data() const noexcept { return data_; }
    float* data() noexcept { return data_; }
    float at(int64_t r, int c) const noexcept { return data_[r * cols_ + c]; }
    const char* name(int c) const noexcept { return (c >= 0 && c < cols_) ? names_[c] : nullptr; }

    bool write_npy(const char* path, char* err = nullptr, int err_cap = 0) const noexcept {
        if (!path || !path[0] || cols_ <= 0 || rows_ < 0 || (rows_ > 0 && !data_)) {
            set_err(err, err_cap, "invalid tensor or path");
            return false;
        }
        char dict[256];
        const int base = std::snprintf(dict, sizeof dict,
                                       "{'descr': '<f4', 'fortran_order': False, 'shape': (%lld, %d), }",
                                       static_cast<long long>(rows_), cols_);
        if (base <= 0 || static_cast<std::size_t>(base) >= sizeof dict) {
            set_err(err, err_cap, "tensor header overflow");
            return false;
        }
        const int mod = (10 + base + 1) % 64;
        const int pad = (64 - mod) % 64;
        const int hlen = base + pad + 1;
        if (hlen > 65535) {
            set_err(err, err_cap, "tensor header too long");
            return false;
        }
        char header[512];
        if (static_cast<std::size_t>(hlen) > sizeof header) {
            set_err(err, err_cap, "tensor header buffer");
            return false;
        }
        std::memcpy(header, dict, static_cast<std::size_t>(base));
        std::memset(header + base, ' ', static_cast<std::size_t>(pad));
        header[base + pad] = '\n';
        std::FILE* f = std::fopen(path, "wb");
        if (!f) {
            set_err(err, err_cap, "cannot open npy output");
            return false;
        }
        static const unsigned char magic[8] = {0x93, 'N', 'U', 'M', 'P', 'Y', 1, 0};
        const unsigned char len_le[2] = {static_cast<unsigned char>(hlen & 0xff),
                                         static_cast<unsigned char>((hlen >> 8) & 0xff)};
        bool ok = std::fwrite(magic, 1, sizeof magic, f) == sizeof magic &&
                  std::fwrite(len_le, 1, sizeof len_le, f) == sizeof len_le &&
                  std::fwrite(header, 1, static_cast<std::size_t>(hlen), f) == static_cast<std::size_t>(hlen);
        if (ok && rows_ > 0) {
            const std::size_t n = static_cast<std::size_t>(rows_) * static_cast<std::size_t>(cols_);
            ok = std::fwrite(data_, sizeof(float), n, f) == n;
        }
        if (std::fclose(f) != 0) ok = false;
        if (!ok) set_err(err, err_cap, "failed writing npy file");
        return ok;
    }

private:
    static void set_err(char* err, int cap, const char* msg) noexcept {
        if (!err || cap <= 0) return;
        std::snprintf(err, static_cast<std::size_t>(cap), "%s", msg ? msg : "tensor error");
    }

    float* data_{nullptr};
    std::size_t capacity_cells_{0};
    int64_t rows_{0};
    int cols_{0};
    char names_[kTickMaxColumns][kTickNameCap]{};
};

inline bool tickcol_build_features(const TickFrameView& v, const TickFeatureBuilder& cfg, TickTensor& out,
                              float* scratch = nullptr, int64_t scratch_rows = 0) noexcept {
    if (!v.valid() || cfg.nfeatures <= 0 || cfg.nfeatures > kTickMaxColumns) return false;
    if (!out.allocate(v.rows, cfg.nfeatures, cfg.feats)) return false;
    if (v.rows == 0) return true;
    const int64_t n = v.rows;
    const int cols = cfg.nfeatures;
    float* base = out.data();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    for (int f = 0; f < cols; ++f) {
        const TickFeatureSpec& sp = cfg.feats[f];
        const TickFeatureKind kind = sp.kind;
        int col = sp.col;
        if (kind == TickFeatureKind::Spread || kind == TickFeatureKind::Mid) col = cfg.bid_col;
        const bool need_col = kind == TickFeatureKind::Raw || kind == TickFeatureKind::ReturnPpm ||
                              kind == TickFeatureKind::Sma || kind == TickFeatureKind::Ema;
        if (need_col && (col < 0 || col >= v.schema->ncols)) {
            out.release();
            return false;
        }
        if ((kind == TickFeatureKind::Spread || kind == TickFeatureKind::Mid) &&
            (cfg.bid_col < 0 || cfg.bid_col >= v.schema->ncols || cfg.ask_col < 0 ||
             cfg.ask_col >= v.schema->ncols)) {
            out.release();
            return false;
        }
        if (kind == TickFeatureKind::Imbalance &&
            (cfg.bid_qty_col < 0 || cfg.bid_qty_col >= v.schema->ncols || cfg.ask_qty_col < 0 ||
             cfg.ask_qty_col >= v.schema->ncols)) {
            out.release();
            return false;
        }
        if (kind == TickFeatureKind::ReturnPpm || kind == TickFeatureKind::Sma || kind == TickFeatureKind::Ema) {
            if (sp.period <= 0) {
                out.release();
                return false;
            }
        }
        const int64_t* x = need_col ? v.cols[col] : nullptr;
        // Write directly into the row-major tensor column instead of building
        // a contiguous scratch column and transposing it afterwards.
        float* dst = base + f;
        bool ok = true;
        switch (kind) {
        case TickFeatureKind::Raw:
            for (int64_t i = 0; i < n; ++i) dst[i * cols] = static_cast<float>(x[i]);
            break;
        case TickFeatureKind::Spread: {
            const int64_t* bid = v.cols[cfg.bid_col];
            const int64_t* ask = v.cols[cfg.ask_col];
            for (int64_t i = 0; i < n; ++i) {
                int64_t d = 0;
                if (bid[i] <= 0 || ask[i] <= 0 || !tickcol_sub_i64(ask[i], bid[i], d))
                    dst[i * cols] = nan;
                else
                    dst[i * cols] = static_cast<float>(d);
            }
            break;
        }
        case TickFeatureKind::Mid: {
            const int64_t* bid = v.cols[cfg.bid_col];
            const int64_t* ask = v.cols[cfg.ask_col];
            for (int64_t i = 0; i < n; ++i) {
                int64_t s = 0;
                if (bid[i] <= 0 || ask[i] <= 0 || !tickcol_add_i64(bid[i], ask[i], s))
                    dst[i * cols] = nan;
                else
                    dst[i * cols] = static_cast<float>(s) * 0.5f;
            }
            break;
        }
        case TickFeatureKind::Imbalance: {
            const int64_t* bq = v.cols[cfg.bid_qty_col];
            const int64_t* aq = v.cols[cfg.ask_qty_col];
            for (int64_t i = 0; i < n; ++i) {
                int64_t total = 0;
                if (bq[i] < 0 || aq[i] < 0 || !tickcol_add_i64(bq[i], aq[i], total) || total <= 0)
                    dst[i * cols] = nan;
                else
                    dst[i * cols] = static_cast<float>(static_cast<double>(bq[i]) / static_cast<double>(total));
            }
            break;
        }
        case TickFeatureKind::ReturnPpm: {
            const int lag = sp.period;
            for (int64_t i = 0; i < n; ++i) {
                if (i < lag || x[i - lag] == 0) {
                    dst[i * cols] = nan;
                } else {
                    const double prev = static_cast<double>(x[i - lag]);
                    dst[i * cols] = static_cast<float>((static_cast<double>(x[i]) - prev) * 1e6 / prev);
                }
            }
            break;
        }
        case TickFeatureKind::Sma: {
            const int period = sp.period == 0 ? 1 : sp.period;
            const float fperiod = static_cast<float>(period);
            // For a power-of-two period the reciprocal is exact, so multiply
            // and divide produce identical float results and the multiply
            // avoids a scalar divide per row.
            const bool pow2 = (period & (period - 1)) == 0;
            const float inv = pow2 ? 1.0f / fperiod : 0.0f;
            int64_t sum = 0;
            for (int64_t i = 0; i < n; ++i) {
                int64_t next = 0;
                if (!tickcol_add_i64(sum, x[i], next)) {
                    ok = false;
                    break;
                }
                sum = next;
                if (i >= period) {
                    if (!tickcol_sub_i64(sum, x[i - period], next)) {
                        ok = false;
                        break;
                    }
                    sum = next;
                }
                if (i < period - 1) {
                    dst[i * cols] = nan;
                } else {
                    const float v = static_cast<float>(sum);
                    dst[i * cols] = pow2 ? v * inv : v / fperiod;
                }
            }
            break;
        }
        case TickFeatureKind::Ema: {
            IntEma e{};
            if (!ema_open(e, static_cast<unsigned>(sp.period), x[0])) {
                ok = false;
                break;
            }
            dst[0] = static_cast<float>(e.v);
            for (int64_t i = 1; i < n; ++i) {
                if (!ema_push(e, x[i])) {
                    ok = false;
                    break;
                }
                dst[i * cols] = static_cast<float>(e.v);
            }
            break;
        }
        default: ok = false; break;
        }
        if (!ok) {
            out.release();
            return false;
        }
    }
    (void)scratch;
    (void)scratch_rows;
    return true;
}

} // namespace pitlane
