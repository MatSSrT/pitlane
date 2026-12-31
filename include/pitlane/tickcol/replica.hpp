#pragma once

// Engine-level replicated row log. A leader writes to its TickEngine and to the
// incremental ReplicaLog; followers receive the same committed rows and serve
// the same zero-copy queries. Async mode commits on the leader alone; SemiSync
// commits only after a follower match reaches the quorum. Transport and durable
// WAL are the existing net/replicate.hpp and cluster/wal.hpp layers; this
// wrapper fixes the transaction unit and engine apply semantics.

#include "pitlane/net/replicate.hpp"
#include "pitlane/tickcol/engine.hpp"

#include <cstdint>
#include <cstring>

namespace pitlane {

enum class TickReplicaMode : uint8_t { Async = 1, SemiSync = 2 };

struct TickReplicaRow {
    int64_t v[kTickMaxColumns]{};
};

class TickReplicaSet {
public:
    static constexpr uint32_t kLogCap = 2048;

    bool init(const TickSchema& schema, int64_t capacity, TickReplicaMode mode, int64_t term = 1) noexcept {
        schema_ = schema;
        mode_ = mode;
        committed_ = 0;
        if (!leader_.init(schema, capacity) || !follower_.init(schema, capacity)) return false;
        leader_log_ = ReplicaLog<TickReplicaRow, kLogCap>{};
        follower_log_ = ReplicaLog<TickReplicaRow, kLogCap>{};
        leader_log_.become_leader(term, mode == TickReplicaMode::SemiSync ? 2 : 1);
        return true;
    }

    bool append_row(const int64_t* vals) noexcept {
        if (!vals || leader_.published() >= leader_.capacity() || follower_.published() >= follower_.capacity())
            return false;
        if (leader_log_.last_index() >= static_cast<int64_t>(kLogCap)) return false;
        TickReplicaRow txn{};
        for (uint16_t c = 0; c < schema_.ncols; ++c) txn.v[c] = vals[c];
        if (!leader_log_.leader_append(txn, 0)) return false;
        const int64_t idx = leader_log_.last_index();
        if (!leader_.append_row(vals)) return false;
        const int64_t prev = follower_log_.last_index();
        const int64_t prev_term = follower_log_.last_term();
        if (follower_log_.follower_append(leader_log_.term(), prev, prev_term, &txn, 1, 0) < 0) return false;
        leader_log_.match(1, idx);
        if (leader_log_.commit_quorum() < idx) return false;
        if (follower_log_.follower_append(leader_log_.term(), follower_log_.last_index(), follower_log_.last_term(),
                                          nullptr, 0, leader_log_.commit_index()) < 0) {
            return false;
        }
        if (!follower_.append_row(vals)) return false;
        committed_ = idx;
        return true;
    }

    int64_t committed_index() const noexcept { return committed_; }
    const TickEngine& leader() const noexcept { return leader_; }
    const TickEngine& follower() const noexcept { return follower_; }
    TickReplicaMode mode() const noexcept { return mode_; }

private:
    TickSchema schema_{};
    TickReplicaMode mode_{TickReplicaMode::Async};
    ReplicaLog<TickReplicaRow, kLogCap> leader_log_{};
    ReplicaLog<TickReplicaRow, kLogCap> follower_log_{};
    TickEngine leader_{};
    TickEngine follower_{};
    int64_t committed_{0};
};

} // namespace pitlane
