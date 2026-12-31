#pragma once

// tickcol columnar schema and the built-in quote schema. The engine stores
// integer fixed-point columns (prices x10000, quantities, stamps in us) so the
// hot path has no floating point; float32 appears only at the AI tensor border.

#include <cstdint>
#include <cstring>

namespace pitlane {

inline constexpr int kTickMaxColumns = 32;
inline constexpr int kTickNameCap = 24;
inline constexpr int kTickQuoteColumns = 8;

enum class TickType : uint8_t { Int64 = 1 };

struct TickColumnSpec {
    char name[kTickNameCap]{};
    uint8_t type{static_cast<uint8_t>(TickType::Int64)};
    uint8_t pad[7]{};
};

static_assert(sizeof(TickColumnSpec) == 32, "TickColumnSpec stays 32 bytes on disk");

struct TickSchema {
    uint16_t ncols{0};
    uint16_t reserved{0};
    TickColumnSpec cols[kTickMaxColumns]{};

    bool add(const char* name, TickType type = TickType::Int64) noexcept {
        if (!name || !name[0] || ncols >= kTickMaxColumns) return false;
        const std::size_t len = std::strlen(name);
        if (len >= kTickNameCap) return false;
        for (uint16_t i = 0; i < ncols; ++i) {
            if (std::strcmp(cols[i].name, name) == 0) return false;
        }
        TickColumnSpec& c = cols[ncols];
        c = TickColumnSpec{};
        std::memcpy(c.name, name, len);
        c.type = static_cast<uint8_t>(type);
        ++ncols;
        return true;
    }

    int find(const char* name) const noexcept {
        if (!name) return -1;
        for (uint16_t i = 0; i < ncols; ++i) {
            if (std::strcmp(cols[i].name, name) == 0) return static_cast<int>(i);
        }
        return -1;
    }

    bool valid() const noexcept {
        if (ncols == 0 || ncols > kTickMaxColumns) return false;
        for (uint16_t i = 0; i < ncols; ++i) {
            if (!cols[i].name[0] || cols[i].type != static_cast<uint8_t>(TickType::Int64)) return false;
            if (!std::memchr(cols[i].name, '\0', kTickNameCap)) return false;
            for (uint16_t j = 0; j < i; ++j) {
                if (std::strcmp(cols[i].name, cols[j].name) == 0) return false;
            }
        }
        return true;
    }
};

inline bool tickcol_schema_equal(const TickSchema& a, const TickSchema& b) noexcept {
    if (a.ncols != b.ncols) return false;
    for (uint16_t i = 0; i < a.ncols; ++i) {
        if (std::strcmp(a.cols[i].name, b.cols[i].name) != 0 || a.cols[i].type != b.cols[i].type) return false;
    }
    return true;
}

// Quote/tick table: exch_us, local_us, bid_px, ask_px, last_px, bid_qty,
// ask_qty, last_qty. Column order matches BlockTape so existing loaders can
// adapt without rebuilding rows.
enum : int {
    kTickQuoteExch = 0,
    kTickQuoteLocal = 1,
    kTickQuoteBidPx = 2,
    kTickQuoteAskPx = 3,
    kTickQuoteLastPx = 4,
    kTickQuoteBidQty = 5,
    kTickQuoteAskQty = 6,
    kTickQuoteLastQty = 7,
};

inline TickSchema tickcol_quote_schema() noexcept {
    TickSchema s;
    (void)s.add("exch_us");
    (void)s.add("local_us");
    (void)s.add("bid_px");
    (void)s.add("ask_px");
    (void)s.add("last_px");
    (void)s.add("bid_qty");
    (void)s.add("ask_qty");
    (void)s.add("last_qty");
    return s;
}

inline TickSchema tickcol_bar_schema() noexcept {
    TickSchema s;
    (void)s.add("start_us");
    (void)s.add("open");
    (void)s.add("high");
    (void)s.add("low");
    (void)s.add("close");
    (void)s.add("vol");
    (void)s.add("amt");
    return s;
}

inline TickSchema tickcol_quote_stat_schema() noexcept {
    TickSchema s;
    (void)s.add("spread");
    (void)s.add("mid_x2");
    (void)s.add("imbalance_ppm");
    return s;
}

} // namespace pitlane
