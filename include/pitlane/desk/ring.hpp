#pragma once

#include "pitlane/util/hint.hpp"
#include "pitlane/util/simd.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace pitlane {

// Single-producer ring. Each reader owns one bit in 0..63.
// need == 0: the first reader to ack claims the slot. Treat this mode as
// single-consumer; with several racing readers a message may be copied by more
// than one before the ack CAS resolves the owner. Use an explicit reader mask
// whenever more than one consumer must observe the same stream.
// need != 0: every set bit must ack before the slot may be reused.
// A full ring fails the write. Nothing is overwritten while a required reader is behind.

template <typename T, uint32_t Cap>
class FanRing;

template <typename T, uint32_t Cap, typename Fn>
int ring_take(FanRing<T, Cap>& ring, uint64_t& cur, unsigned reader, bool only_addressed, Fn&& fn) noexcept;

template <typename T, uint32_t Cap>
class FanRing {
    // Tag mode (need == 0 and the ring has never used a reader mask) stores the
    // consumed position in ack instead of a reader bit, so a publish never has
    // to write an ack/need cache line to start a new round.
    static constexpr uint64_t kTagNeed = ~uint64_t{0};

    // A small body (up to 56 bytes, e.g. Intent) fits beside the publish word in
    // one line, so the body goes first. A larger body (Quote is 72 bytes) puts
    // the publish word first: the reader's acquire load then brings the body
    // prefix it needs (name, prices, timestamps) on the same line. The ack/need
    // fields stay off the reader's hot line in both layouts.
    struct alignas(kCacheLine) SlotSmall {
        T body{};
        std::atomic<uint64_t> state{0};
        std::atomic<uint64_t> ack{0};
        uint64_t need{kTagNeed};
#ifdef PITLANE_LATENCY_PROBES
        // Benchmark-only sidecar: carries the MD publish timestamp along with
        // the order frame without changing Intent's 56-byte layout.
        uint64_t probe_t0{0};
#endif
    };
    struct alignas(kCacheLine) SlotLarge {
        std::atomic<uint64_t> state{0};
#ifdef PITLANE_LATENCY_PROBES
        // On a large body the probe timestamp shares the reader's first line
        // with the publish word and body prefix, so a reader's acquire load
        // brings everything the order path needs in one line transfer.
        uint64_t probe_t0{0};
#else
        uint64_t pad_{0};
#endif
        T body{};
        std::atomic<uint64_t> ack{0};
        uint64_t need{kTagNeed};
    };
    using Slot = std::conditional_t<(sizeof(T) <= 56), SlotSmall, SlotLarge>;

public:
    static_assert((Cap & (Cap - 1u)) == 0u, "Cap must be a power of two");
    static_assert(std::is_trivially_copyable<T>::value, "slot body must be trivially copyable");

    FanRing() = default;

    // Startup-only soft capacity. cap must be a power of two in [2, Cap].
    // Fails when the ring has already published (tail != 0) or a claim is open.
    bool tune(uint32_t cap) noexcept {
        if (cap < 2u || cap > Cap || (cap & (cap - 1u)) != 0u) return false;
        if (tail_.load(std::memory_order_relaxed) != 0 || claimed_ >= 0) return false;
        cap_ = cap;
        mask_ = cap - 1u;
        return true;
    }

    uint32_t capacity() const noexcept { return cap_; }

    // Reserves the next slot for in-place fill. Returns null when the ring is full.
    // Call publish_claimed after writing the body. One claim may be outstanding.
    // The body stays at offset 0 of the slot, with the publish word after it, so
    // a 56-byte intent and its state share one cache line on the reader's side.
    PITLANE_HOT PITLANE_INLINE T* claim(uint64_t need) noexcept {
        if (unlikely(claimed_ >= 0)) return nullptr;
        const uint64_t pos = tail_.load(std::memory_order_relaxed);
        if (unlikely(blocked(pos))) return nullptr;
        Slot& s = slots_[pos & mask_];
        (void)prepare_slot(s, need);
        claimed_ = static_cast<int64_t>(pos);
        return &s.body;
    }

    // Publishes the outstanding claim. Fails when no claim is open.
    PITLANE_HOT PITLANE_INLINE bool publish_claimed() noexcept {
        if (PITLANE_UNLIKELY(claimed_ < 0)) return false;
        const uint64_t pos = static_cast<uint64_t>(claimed_);
        Slot& s = slots_[pos & mask_];
        // The publish word is the round number, not a boolean: a reader that still
        // holds the previous round of this slot must not accept it as this one.
        s.state.store(pos + 1u, std::memory_order_release);
        tail_.store(pos + 1u, std::memory_order_release);
        claimed_ = -1;
        return true;
    }

    PITLANE_HOT PITLANE_INLINE bool publish(const T& item, uint64_t need) noexcept {
        // Single-producer tag-mode rings (the direct shard chains) never open a
        // claim and never touch the ack/need lane. Publish them directly instead
        // of routing through claim()/prepare_slot()/publish_claimed().
        if (likely(need == 0 && masked_ == 0 && claimed_ < 0)) {
            const uint64_t pos = tail_.load(std::memory_order_relaxed);
            if (unlikely(blocked_tag(pos))) return false;
            Slot& s = slots_[pos & mask_];
            copy_bytes(&s.body, &item, sizeof(T));
            s.state.store(pos + 1u, std::memory_order_release);
            tail_.store(pos + 1u, std::memory_order_release);
            return true;
        }
        T* slot = claim(need);
        if (unlikely(!slot)) return false;
        copy_bytes(slot, &item, sizeof(T));
        return publish_claimed();
    }

#ifdef PITLANE_LATENCY_PROBES
    PITLANE_HOT PITLANE_INLINE bool publish_probe(const T& item, uint64_t need, uint64_t probe_t0) noexcept {
        if (likely(need == 0 && masked_ == 0 && claimed_ < 0)) {
            const uint64_t pos = tail_.load(std::memory_order_relaxed);
            if (unlikely(blocked_tag(pos))) return false;
            Slot& s = slots_[pos & mask_];
            copy_bytes(&s.body, &item, sizeof(T));
            s.probe_t0 = probe_t0;
            s.state.store(pos + 1u, std::memory_order_release);
            tail_.store(pos + 1u, std::memory_order_release);
            return true;
        }
        T* slot = claim(need);
        if (unlikely(!slot)) return false;
        copy_bytes(slot, &item, sizeof(T));
        slots_[static_cast<uint64_t>(claimed_) & mask_].probe_t0 = probe_t0;
        return publish_claimed();
    }

    PITLANE_HOT PITLANE_INLINE uint64_t probe_t0_at(uint64_t pos) const noexcept {
        return slots_[pos & mask_].probe_t0;
    }
#endif

    // Writes n slots, then advances the tail once. Returns 0 when any slot is still busy,
    // and leaves the ring unchanged. n must be from 1 through capacity().
    PITLANE_HOT int publish_batch(const T* items, int n, uint64_t need) noexcept {
        if (unlikely(claimed_ >= 0 || !items || n <= 0 || static_cast<uint32_t>(n) > cap_)) return 0;
        const uint64_t pos = tail_.load(std::memory_order_relaxed);
        for (int i = 0; i < n; ++i) {
            if (unlikely(blocked(pos + static_cast<uint64_t>(i)))) return 0;
        }
        const bool tag = (need == 0 && masked_ == 0);
        if (!tag) masked_ = 1;
        for (int i = 0; i < n; ++i) {
            const uint64_t at = pos + static_cast<uint64_t>(i);
            if (i + 1 < n) prefetch_w(&slots_[(at + 1u) & mask_]);
            write_at(at, items[i], need, tag);
        }
        tail_.store(pos + static_cast<uint64_t>(n), std::memory_order_release);
        return n;
    }

    PITLANE_INLINE uint64_t tail() const noexcept { return tail_.load(std::memory_order_acquire); }

    // True when pos has been published. Lets a single sequential consumer poll
    // its next slot directly instead of first loading the producer's tail line
    // and then loading the slot state, shortening the receive path by one
    // dependent cross-core load.
    PITLANE_HOT PITLANE_INLINE bool ready(uint64_t pos) const noexcept {
        return slots_[pos & mask_].state.load(std::memory_order_acquire) == pos + 1u;
    }

    // Single-reader tag-mode fast path for direct shard rings. The producer
    // cannot recycle this slot until this reader acks it, so only the publish
    // word and body are touched: no tail, need, ack, or second state load.
    // Precondition: exactly one consumer and publish(..., 0) tag mode only.
    PITLANE_HOT PITLANE_INLINE int poll_single(uint64_t pos, T& out) const noexcept {
        const Slot& s = slots_[pos & mask_];
        if (unlikely(s.state.load(std::memory_order_acquire) != pos + 1u)) return -1;
        copy_bytes(&out, &s.body, sizeof(T));
        return 1;
    }

    // Single-reader tag-mode zero-copy receive: verifies publication and
    // returns the body in place. The caller must finish using the body before
    // acking the slot, since the producer cannot recycle it before the ack.
    PITLANE_HOT PITLANE_INLINE int poll_single_view(uint64_t pos, const T*& out) const noexcept {
        const Slot& s = slots_[pos & mask_];
        if (unlikely(s.state.load(std::memory_order_acquire) != pos + 1u)) return -1;
        out = &s.body;
        return 1;
    }

    // Returns a pointer to the published body without copying. Valid until the slot is reused.
    PITLANE_HOT PITLANE_INLINE const T* view(uint64_t pos, unsigned reader, bool* fresh) const noexcept {
        if (unlikely(reader >= 64u)) return nullptr;
        // state 的 release/acquire 已经配对，并带上这一轮的位置编号；
        // 不再读 tail_，避免每个读者都去碰生产者每写一次就改的那条缓存行。
        const Slot& s = slots_[pos & mask_];
        if (unlikely(s.state.load(std::memory_order_acquire) != pos + 1u)) return nullptr;
        if (fresh) {
            const uint64_t need = s.need;
            const uint64_t bit = 1ull << reader;
            const uint64_t ack = s.ack.load(std::memory_order_acquire);
            if (need == kTagNeed) *fresh = ack != pos + 1u;
            else if (need == 0) *fresh = ack == 0;
            else *fresh = (need & bit) != 0 && (ack & bit) == 0;
        }
        return &s.body;
    }

    // Copies the item at absolute position pos. fresh is true when this reader has not acked it.
    PITLANE_HOT PITLANE_INLINE bool at(uint64_t pos, unsigned reader, T& out, bool* fresh) const noexcept {
        const T* p = view(pos, reader, fresh);
        if (unlikely(!p)) return false;
        copy_bytes(&out, p, sizeof(T));
        return true;
    }

    // Copies the newest published item. Returns false when the ring is empty.
    PITLANE_INLINE bool latest(unsigned reader, T& out) const noexcept {
        const uint64_t n = tail();
        if (unlikely(n == 0)) return false;
        bool fresh = false;
        return at(n - 1, reader, out, &fresh);
    }

    // 1: this reader takes the slot. 0: skip it. -1: not published yet.
    // only_addressed leaves need==0 for a reader that was named on the publish.
    PITLANE_HOT int poll(uint64_t pos, unsigned reader, T& out, bool only_addressed) const noexcept {
        if (unlikely(reader >= 64u)) return -1;
        const Slot& s = slots_[pos & mask_];
        if (unlikely(s.state.load(std::memory_order_acquire) != pos + 1u)) return -1;
        const uint64_t bit = 1ull << reader;
        const uint64_t need = s.need;
        const uint64_t ack = s.ack.load(std::memory_order_acquire);
        bool take = false;
        if (need == kTagNeed) {
            if (!only_addressed && ack != pos + 1u) take = true;
        } else if (need == 0) {
            if (!only_addressed && ack == 0) take = true;
        } else if ((need & bit) != 0 && (ack & bit) == 0) {
            take = true;
        }
        // A slot a required reader has not acked can never be recycled, so the
        // control fields above are stable. A recycle between the two loads can
        // only belong to a later position; the publish word check below catches
        // it, and a skip in that window is safe because the old slot was consumed.
        if (!take) return 0;
        copy_bytes(&out, &s.body, sizeof(T));
        // need == 0 is shared, so another reader's ack may have freed the slot
        // under the copy above; the publish word tells us whether that happened.
        // With an explicit reader mask this reader has not acked, so the slot
        // cannot be recycled and the extra load is unnecessary.
        if ((need == kTagNeed || need == 0) && unlikely(s.state.load(std::memory_order_acquire) != pos + 1u)) return -1;
        return 1;
    }

    // Single-consumer tag-mode acknowledgement: skips the locked CAS that
    // ack() needs when multiple readers may race for the slot. Only valid on
    // rings with exactly one consumer (direct gateway shards). Falls back to
    // the general path if the ring ever used a reader mask.
    PITLANE_HOT PITLANE_INLINE bool ack_single(uint64_t pos) noexcept {
        Slot& s = slots_[pos & mask_];
        if (unlikely(s.state.load(std::memory_order_acquire) != pos + 1u)) return false;
        if (unlikely(s.need != kTagNeed)) return ack(pos, 0);
        s.ack.store(pos + 1u, std::memory_order_release);
        return true;
    }

    // Acknowledgement paired with poll_single() on a single-reader tag-mode
    // ring: the slot was just observed published and cannot be recycled before
    // this ack, so the state recheck and need load are omitted.
    PITLANE_HOT PITLANE_INLINE void ack_single_ready(uint64_t pos) noexcept {
        slots_[pos & mask_].ack.store(pos + 1u, std::memory_order_release);
    }

    // Warm the next slot's control line while the caller drains a backlog.
    PITLANE_HOT PITLANE_INLINE void prefetch_slot(uint64_t pos) const noexcept {
        prefetch_r(&slots_[pos & mask_]);
    }

    // Write-intent prefetch of the slot line after the publish word. Producers
    // poll the first line for readiness; the second line (tail of a large body
    // and the probe sidecar) is not touched by readers until later, so warming
    // it avoids a cold ownership fetch inside the publish stores.
    PITLANE_HOT PITLANE_INLINE void prefetch_write_second(uint64_t pos) const noexcept {
        if (sizeof(Slot) <= kCacheLine) return;
        auto* p = reinterpret_cast<unsigned char*>(const_cast<Slot*>(&slots_[pos & mask_]));
        prefetch_w(p + kCacheLine);
    }

    PITLANE_HOT PITLANE_INLINE bool ack(uint64_t pos, unsigned reader) noexcept {
        if (unlikely(reader >= 64u)) return false;
        Slot& s = slots_[pos & mask_];
        if (unlikely(s.state.load(std::memory_order_acquire) != pos + 1u)) return false;
        const uint64_t bit = 1ull << reader;
        // Release is the whole contract: the producer's blocked() reads ack with
        // acquire, so this reader's body read is ordered before any recycle. No
        // reader consumes a value published by the acking side, so acquire is unused.
        if (s.need == kTagNeed) {
            // Position-tagged acknowledgement: no producer reset per round.
            uint64_t expected = pos >= cap_ ? pos - cap_ + 1u : 0u;
            return s.ack.compare_exchange_strong(expected, pos + 1u, std::memory_order_release,
                                                 std::memory_order_relaxed);
        }
        if (s.need == 0) {
            uint64_t zero = 0;
            return s.ack.compare_exchange_strong(zero, bit, std::memory_order_release, std::memory_order_relaxed);
        }
        if (unlikely((s.need & bit) == 0)) return false;
        s.ack.fetch_or(bit, std::memory_order_release);
        return true;
    }

    // Releases the newest capacity() published slots for this reader. A restarted
    // consumer starts at the returned tail snapshot instead of replaying history;
    // without this the producer would stay blocked on slots the dead reader never
    // acked. Bodies are not read, so this only drops backlog. Callers must use
    // the returned position as their cursor: re-reading tail() would let a
    // concurrent publish land between the release and the read, skipping one
    // unacked slot and eventually blocking the producer forever when that slot
    // is recycled.
    PITLANE_COLD uint64_t release_backlog(unsigned reader) noexcept {
        if (reader >= 64u) return 0;
        const uint64_t end = tail_.load(std::memory_order_acquire);
        const uint64_t n = end < cap_ ? end : cap_;
        for (uint64_t i = 0; i < n; ++i) (void)ack(end - 1u - i, reader);
        return end;
    }

    // Acks n positions from pos upward. Stops at the first position this reader cannot ack.
    // Positions already acked stay acked. n below 1 acks nothing.
    PITLANE_HOT int ack_span(uint64_t pos, int n, unsigned reader) noexcept {
        if (unlikely(n <= 0 || reader >= 64u)) return 0;
        int done = 0;
        for (int i = 0; i < n; ++i) {
            if (unlikely(pos > UINT64_MAX - static_cast<uint64_t>(i))) break;
            const uint64_t at = pos + static_cast<uint64_t>(i);
            if (i + 1 < n) prefetch_w(&slots_[(at + 1u) & mask_]);
            if (unlikely(!ack(at, reader))) break;
            ++done;
        }
        return done;
    }

private:
    PITLANE_INLINE bool blocked_tag(uint64_t pos) const noexcept {
        if (likely(pos < cap_)) return false;
        const Slot& s = slots_[pos & mask_];
        // masked_ == 0 means the ring has only ever used tag mode, so need is
        // kTagNeed and the ack word is a position. Skip that off-line need load.
        const uint64_t st = s.state.load(std::memory_order_relaxed);
        if (unlikely(st == 0)) return false;
        return s.ack.load(std::memory_order_acquire) != pos - cap_ + 1u;
    }

    PITLANE_INLINE bool blocked(uint64_t pos) const noexcept {
        if (likely(pos < cap_)) return false;
        const Slot& s = slots_[pos & mask_];
        // state and need are written only by the single producer, so this load must
        // not synchronize; the acquire on ack below is what pairs with the readers.
        // Zero means the slot has not been published for its previous round.
        const uint64_t st = s.state.load(std::memory_order_relaxed);
        if (unlikely(st == 0)) return false;
        const uint64_t ack = s.ack.load(std::memory_order_acquire);
        if (s.need == kTagNeed) return ack != pos - cap_ + 1u;
        const bool done = s.need == 0 ? ack != 0 : (ack & s.need) == s.need;
        return !done;
    }

    // Tag mode (need == 0 and the ring has never used a reader mask) stores the
    // consumed position in ack instead of a reader bit, so a publish never has
    // to write an ack/need cache line to start a new round.
    PITLANE_INLINE bool prepare_slot(Slot& s, uint64_t need) noexcept {
        const bool tag = (need == 0 && masked_ == 0);
        if (!tag) {
            masked_ = 1;
            s.ack.store(0, std::memory_order_relaxed);
            s.need = need;
        }
        return tag;
    }

    PITLANE_INLINE void write_at(uint64_t pos, const T& item, uint64_t need, bool tag) noexcept {
        Slot& s = slots_[pos & mask_];
        if (!tag) {
            s.ack.store(0, std::memory_order_relaxed);
            s.need = need;
        }
        copy_bytes(&s.body, &item, sizeof(T));
        s.state.store(pos + 1u, std::memory_order_release);
    }

    Slot slots_[Cap];
    alignas(kCacheLine) std::atomic<uint64_t> tail_{0};
    uint32_t cap_{Cap};
    uint32_t mask_{Cap - 1u};
    int64_t claimed_{-1};
    uint8_t masked_{0};

    // ring_take warms the next slot's control line while it still works on the
    // current one. Friendship keeps that prefetch off the public surface.
    template <typename T2, uint32_t Cap2, typename Fn2>
    friend int ring_take(FanRing<T2, Cap2>&, uint64_t&, unsigned, bool, Fn2&&) noexcept;
};

// Drains one reader. Slots that are not for this reader are skipped, not a stall.
template <typename T, uint32_t Cap, typename Fn>
int ring_take(FanRing<T, Cap>& ring, uint64_t& cur, unsigned reader, bool only_addressed, Fn&& fn) noexcept {
    int n = 0;
    // 每次排空只读一次 tail：空环只碰生产者那条已经热的行，
    // 有消息时再逐槽位读 state/seq，不在每条消息上重复读 tail。
    const uint64_t end = ring.tail();
    while (cur < end) {
        // Each slot owns its own line, so a backlog drain pays one remote fetch per
        // slot. Start the next one before decoding the current message.
        if (likely(cur + 1u < end)) prefetch_r(&ring.slots_[(cur + 1u) & ring.mask_]);
        T item{};
        const int st = ring.poll(cur, reader, item, only_addressed);
        if (st < 0) break;
        if (st > 0) {
            ring.ack(cur, reader);
            fn(item);
            ++n;
        }
        ++cur;
    }
    return n;
}

}  // namespace pitlane
