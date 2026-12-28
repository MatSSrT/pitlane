#pragma once

// Durable live-order index for the trading gateway.
//
// The counter owns order identity for the trading day; the local tag does not
// travel with the order. This file keeps the one mapping the counter cannot
// give back after a process restart: tag <-> counter handle, plus the quantity
// already booked locally. It is a fixed table in a memory-mapped file that is
// never unlinked, so a restarted gateway can route late reports and a restarted
// engine can adopt the orders still working at the counter.
//
// Single writer (the gateway's order thread and its counter callbacks under one
// in-process lock). Readers use a per-row sequence word and copy the payload;
// no allocation, no locks, no syscalls after open.

#include "pitlane/desk/region.hpp"
#include "pitlane/util/spin.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace trading_recovery {

inline constexpr char kIndexMagic[8] = {'P', 'L', 'L', 'I', 'V', 'E', '0', '1'};
inline constexpr uint32_t kIndexVersion = 3;
inline constexpr uint32_t kIndexCap = 512;

// Free is a reusable slot. Sent means the request left for the counter and no
// report has arrived yet; a crash in this window is why the index is written
// before the send. Working means the counter accepted it. Terminal keeps the
// row for a while so late reports and fills still find their tag. Unknown is a
// sent order the counter has no record of.
enum class RecState : uint8_t { Free = 0, Sent = 1, Working = 2, Terminal = 3, Unknown = 4 };

struct LiveOrderRec {
    uint64_t tag{0};
    int64_t px{0};
    int64_t fill_px{0};  // price of the fills booked after the last restart
    int64_t qty{0};
    int64_t filled{0};
    int64_t updated_us{0};
    int32_t order_ref{0};
    int32_t front_id{0};
    int32_t session_id{0};
    int32_t trading_day{0};
    uint32_t name{0};
    uint32_t acct{0};
    uint8_t side{0};
    uint8_t off{0};
    uint8_t style{0};
    uint8_t state{0};
    char instrument[32]{};
    char exchange[9]{};
    char sys_id[21]{};
    uint8_t pad[2]{};
};

struct alignas(64) IndexHead {
    char magic[8]{};
    uint32_t version{0};
    uint32_t cap{0};
    int32_t day{0};
    uint32_t used{0};
    uint32_t pad[5]{};
};

struct alignas(64) IndexRow {
    // Even: stable. Odd: a write is in progress. The payload follows the word.
    std::atomic<uint32_t> seq{0};
    LiveOrderRec rec{};
};

inline std::size_t index_bytes() noexcept { return sizeof(IndexHead) + static_cast<std::size_t>(kIndexCap) * sizeof(IndexRow); }

class LiveOrderIndex {
public:
    LiveOrderIndex() noexcept = default;
    ~LiveOrderIndex() { close(); }

    LiveOrderIndex(const LiveOrderIndex&) = delete;
    LiveOrderIndex& operator=(const LiveOrderIndex&) = delete;

    bool open(const char* path, bool create) noexcept {
        if (open_) return true;
        if (!path || !path[0]) return false;
        pitlane::MapOpt opt{};
        opt.hugepage = 0;
        opt.lock = 0;
        opt.prefault = 1;
        const int rc = create ? pitlane::map_create(path, index_bytes(), &map_, opt)
                              : pitlane::map_attach(path, index_bytes(), &map_, opt);
        if (rc != 0) return false;
        head_ = static_cast<IndexHead*>(map_.addr);
        rows_ = reinterpret_cast<IndexRow*>(head_ + 1);
        if (create && (std::memcmp(head_->magic, kIndexMagic, 8) != 0 || head_->version != kIndexVersion ||
                       head_->cap != kIndexCap)) {
            format();
        }
        if (std::memcmp(head_->magic, kIndexMagic, 8) != 0 || head_->version != kIndexVersion ||
            head_->cap != kIndexCap) {
            pitlane::map_release(&map_);
            head_ = nullptr;
            rows_ = nullptr;
            return false;
        }
        open_ = true;
        return true;
    }

    void close() noexcept {
        if (open_) pitlane::map_release(&map_);
        head_ = nullptr;
        rows_ = nullptr;
        open_ = false;
    }

    bool is_open() const noexcept { return open_; }
    int32_t day() const noexcept { return head_ ? head_->day : 0; }
    uint32_t used() const noexcept { return head_ ? head_->used : 0; }

    // New trading day: every order from the previous day is gone at the counter,
    // so the rows are reusable. Only the writer calls this.
    void roll(int32_t day) noexcept {
        if (!head_ || day == 0 || head_->day == day) return;
        guard();
        for (uint32_t i = 0; i < kIndexCap; ++i) clear_row(rows_[i]);
        head_->used = 0;
        head_->day = day;
        cursor_ = 0;
        unguard();
    }

    // Inserts or replaces the row for this tag. Reuses a terminal or unknown row
    // when every slot is taken, so a long session cannot exhaust the table.
    bool put(const LiveOrderRec& r) noexcept {
        if (!head_ || r.tag == 0) return false;
        guard();
        IndexRow* target = nullptr;
        IndexRow* free_row = nullptr;
        IndexRow* old_row = nullptr;
        int64_t oldest = INT64_MAX;
        for (uint32_t i = 0; i < kIndexCap && !target; ++i) {
            LiveOrderRec cur{};
            if (!read_row(rows_[i], cur)) continue;
            if (cur.state == static_cast<uint8_t>(RecState::Free)) {
                if (!free_row) free_row = &rows_[i];
                continue;
            }
            if (cur.tag == r.tag) {
                target = &rows_[i];
                break;
            }
            if (cur.state == static_cast<uint8_t>(RecState::Terminal) ||
                cur.state == static_cast<uint8_t>(RecState::Unknown)) {
                if (cur.updated_us < oldest) {
                    oldest = cur.updated_us;
                    old_row = &rows_[i];
                }
            }
        }
        if (!target) target = free_row ? free_row : old_row;
        if (!target) {
            unguard();
            return false;
        }
        if (target == free_row) ++head_->used;
        write_row(*target, r);
        unguard();
        return true;
    }

    bool get(uint64_t tag, LiveOrderRec& out) const noexcept {
        if (!head_ || tag == 0) return false;
        for (uint32_t i = 0; i < kIndexCap; ++i) {
            LiveOrderRec cur{};
            if (!read_row(rows_[i], cur)) continue;
            if (cur.state != static_cast<uint8_t>(RecState::Free) && cur.tag == tag) {
                out = cur;
                return true;
            }
        }
        return false;
    }

    // Row-addressed read/write for the order path. The gateway keeps the row it
    // was given at insert, so a report costs one copy instead of a table scan.
    bool get_at(int row, LiveOrderRec& out) const noexcept {
        if (!head_ || row < 0 || static_cast<uint32_t>(row) >= kIndexCap) return false;
        return read_row(rows_[row], out);
    }

    bool put_at(int row, const LiveOrderRec& r) noexcept {
        if (!head_ || row < 0 || static_cast<uint32_t>(row) >= kIndexCap) return false;
        guard();
        write_row(rows_[row], r);
        unguard();
        return true;
    }

    // Hot insert: the caller knows the tag is new. Walks from the last used row
    // and takes the first free or retired one, so it is usually one step.
    int put_new(const LiveOrderRec& r) noexcept {
        if (!head_ || r.tag == 0) return -1;
        guard();
        for (uint32_t n = 0; n < kIndexCap; ++n) {
            const uint32_t i = (cursor_ + n) % kIndexCap;
            LiveOrderRec cur{};
            if (!read_row(rows_[i], cur)) continue;
            if (cur.state != static_cast<uint8_t>(RecState::Free) &&
                cur.state != static_cast<uint8_t>(RecState::Terminal) &&
                cur.state != static_cast<uint8_t>(RecState::Unknown)) {
                continue;
            }
            if (cur.state == static_cast<uint8_t>(RecState::Free)) ++head_->used;
            write_row(rows_[i], r);
            cursor_ = (i + 1) % kIndexCap;
            unguard();
            return static_cast<int>(i);
        }
        unguard();
        return -1;
    }

    bool get_ref(int ref, int front, int session, LiveOrderRec& out) const noexcept {
        if (!head_) return false;
        for (uint32_t i = 0; i < kIndexCap; ++i) {
            LiveOrderRec cur{};
            if (!read_row(rows_[i], cur)) continue;
            if (cur.state == static_cast<uint8_t>(RecState::Free) || cur.order_ref != ref) continue;
            if (cur.front_id == front && cur.session_id == session) {
                out = cur;
                return true;
            }
        }
        return false;
    }

    template <typename F>
    void each(F&& fn) const noexcept {
        if (!head_) return;
        for (uint32_t i = 0; i < kIndexCap; ++i) {
            LiveOrderRec cur{};
            if (!read_row(rows_[i], cur)) continue;
            if (cur.state == static_cast<uint8_t>(RecState::Free)) continue;
            fn(cur);
        }
    }

private:
    void format() noexcept {
        std::memset(map_.addr, 0, index_bytes());
        std::memcpy(head_->magic, kIndexMagic, 8);
        head_->version = kIndexVersion;
        head_->cap = kIndexCap;
        head_->day = 0;
        head_->used = 0;
        for (uint32_t i = 0; i < kIndexCap; ++i) rows_[i].seq.store(0, std::memory_order_relaxed);
    }

    void guard() noexcept {
        while (lock_.test_and_set(std::memory_order_acquire)) pitlane::cpu_relax();
    }
    void unguard() noexcept { lock_.clear(std::memory_order_release); }

    static bool read_row(const IndexRow& row, LiveOrderRec& out) noexcept {
        const uint32_t s1 = row.seq.load(std::memory_order_acquire);
        if (s1 & 1u) return false;
        std::memcpy(&out, &row.rec, sizeof out);
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s2 = row.seq.load(std::memory_order_acquire);
        return s1 == s2;
    }

    static void write_row(IndexRow& row, const LiveOrderRec& r) noexcept {
        const uint32_t s = row.seq.load(std::memory_order_relaxed);
        row.seq.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(&row.rec, &r, sizeof r);
        row.seq.store(s + 2, std::memory_order_release);
    }

    static void clear_row(IndexRow& row) noexcept {
        const uint32_t s = row.seq.load(std::memory_order_relaxed);
        row.seq.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        std::memset(static_cast<void*>(&row.rec), 0, sizeof row.rec);
        row.seq.store(s + 2, std::memory_order_release);
    }

    pitlane::MapInfo map_{};
    IndexHead* head_{nullptr};
    IndexRow* rows_{nullptr};
    uint32_t cursor_{0};
    bool open_{false};
    mutable std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
};

// Recovery row lookup with counter identity. A client order_ref is only unique
// within one gateway session: after a restart the counter's same-day query can
// still return an earlier terminal order that reused the same ref. Match the
// counter order id first; only fall back to (ref, instrument, qty, side) for an
// unfinished row that has not recorded a counter id yet.
inline uint64_t recovery_counter_id(const char* sys_id) noexcept {
    if (!sys_id || !sys_id[0]) return 0;
    uint64_t v = 0;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(sys_id);
    while (*p == ' ') ++p;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + static_cast<uint64_t>(*p - '0');
        ++p;
    }
    return v;
}

inline bool recovery_same_text(const char* a, const char* b, std::size_t cap) noexcept {
    if (!a || !b) return false;
    for (std::size_t i = 0; i < cap; ++i) {
        if (a[i] != b[i]) return false;
        if (a[i] == '\0') return true;
    }
    return true;
}

inline int find_recovery_row(const LiveOrderIndex& index, int32_t day, int32_t order_ref, uint64_t counter_id,
                             const char* instrument, int64_t qty, uint8_t side, bool working,
                             LiveOrderRec* out = nullptr) noexcept {
    if (!index.is_open()) return -1;
    if (counter_id != 0) {
        for (uint32_t i = 0; i < kIndexCap; ++i) {
            LiveOrderRec r{};
            if (!index.get_at(static_cast<int>(i), r)) continue;
            if (r.state == static_cast<uint8_t>(RecState::Free)) continue;
            if (day > 0 && r.trading_day != 0 && r.trading_day != day) continue;
            if (recovery_counter_id(r.sys_id) == counter_id) {
                if (out) *out = r;
                return static_cast<int>(i);
            }
        }
    }
    if (order_ref == 0 || !working) return -1;
    int best = -1;
    int64_t best_us = -1;
    uint64_t best_tag = 0;
    LiveOrderRec best_row{};
    for (uint32_t i = 0; i < kIndexCap; ++i) {
        LiveOrderRec r{};
        if (!index.get_at(static_cast<int>(i), r)) continue;
        if (r.state == static_cast<uint8_t>(RecState::Free)) continue;
        if (day > 0 && r.trading_day != 0 && r.trading_day != day) continue;
        if (r.order_ref != order_ref) continue;
        if (r.state != static_cast<uint8_t>(RecState::Sent) &&
            r.state != static_cast<uint8_t>(RecState::Working)) {
            continue;
        }
        const uint64_t rid = recovery_counter_id(r.sys_id);
        if (rid != 0 && counter_id != 0 && rid != counter_id) continue;
        if (instrument && instrument[0] && r.instrument[0] &&
            !recovery_same_text(r.instrument, instrument, sizeof r.instrument)) {
            continue;
        }
        if (qty > 0 && r.qty > 0 && r.qty != qty) continue;
        if (side != 0 && r.side != 0 && r.side != side) continue;
        if (r.updated_us > best_us || (r.updated_us == best_us && r.tag > best_tag)) {
            best = static_cast<int>(i);
            best_us = r.updated_us;
            best_tag = r.tag;
            best_row = r;
        }
    }
    if (best >= 0 && out) *out = best_row;
    return best;
}


} // namespace trading_recovery
