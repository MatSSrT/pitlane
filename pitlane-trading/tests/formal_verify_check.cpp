// Bounded exhaustive / model-checking verification for core pitlane state
// machines. Each checker runs the real implementation against an independent
// reference model over a finite or bounded input domain.

#include "pitlane/book/orderbook.hpp"
#include "pitlane/clear/clearing.hpp"
#include "pitlane/clear/task.hpp"
#include "pitlane/desk/broadcast.hpp"
#include "pitlane/desk/ring.hpp"
#include "pitlane/order/life.hpp"
#include "pitlane/order/oms.hpp"
#include "pitlane/order/rms.hpp"
#include "pitlane/study/factor.hpp"
#include "pitlane/study/factor_gate.hpp"
#include "study/backtest_report.hpp"
#include "study/research_release.hpp"
#include "ops/config_history.hpp"
#include "ops/federation_clearing.hpp"
#include "study/option_analytics.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

int g_fails = 0;

void expect(bool cond, const char* what) {
    if (cond) return;
    std::fprintf(stderr, "fail: %s\n", what);
    ++g_fails;
}

uint64_t xorshift(uint64_t& s) {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
}

// ---------------------------------------------------------------------------
// 1. Pre-trade RMS: exhaustive boundary/precedence model over finite domains.
// ---------------------------------------------------------------------------
pitlane::RmsCode rms_ref(const pitlane::RmsLimits& lim, bool halted,
                         const pitlane::RmsReq& r) {
    using namespace pitlane;
    const Biz biz = static_cast<Biz>(r.biz);
    if (biz > Biz::MergeOrder) return RmsCode::Biz;
    if (halted) return RmsCode::Halted;
    if (r.qty <= 0) return RmsCode::Qty;
    if (!biz_directional(biz)) return RmsCode::Ok;
    if (r.side != static_cast<uint8_t>(Side::Buy) &&
        r.side != static_cast<uint8_t>(Side::Sell)) return RmsCode::Qty;
    if (r.px <= 0) return RmsCode::Qty;
    if (lim.tick_size > 0 && r.px % lim.tick_size != 0) return RmsCode::Tick;
    if (lim.lot_size > 0 && r.qty % lim.lot_size != 0) return RmsCode::Lot;
    if (r.lot > 0) {
        if (r.qty % r.lot != 0) return RmsCode::Lot;
        const int64_t lo = r.lot_min > 0 ? r.lot_min : r.lot;
        if (r.qty < lo) return RmsCode::Qty;
        if (r.lot_max > 0 && r.qty > r.lot_max) return RmsCode::Qty;
    }
    if (lim.max_order_qty > 0 && r.qty > lim.max_order_qty) return RmsCode::Qty;
    if (r.qty > 0 && r.px > INT64_MAX / r.qty) return RmsCode::Notional;
    const int64_t notional = r.px * r.qty;
    if (lim.max_order_notional > 0 && notional > lim.max_order_notional) return RmsCode::Notional;
    if (lim.max_daily_notional > 0 && r.daily_notional > lim.max_daily_notional - notional)
        return RmsCode::Notional;
    if (r.last_px > 0 && lim.price_band_ppm > 0) {
        const int64_t diff = r.px >= r.last_px ? r.px - r.last_px : r.last_px - r.px;
        if (diff > INT64_MAX / 1000000) return RmsCode::PriceBand;
        if (lim.price_band_ppm > INT64_MAX / r.last_px) return RmsCode::PriceBand;
        if (diff * 1000000 > r.last_px * lim.price_band_ppm) return RmsCode::PriceBand;
    }
    if (r.pos != nullptr) {
        if (r.off == 0 && r.side == static_cast<uint8_t>(Side::Buy) && lim.max_pos_long > 0 &&
            r.pos->long_qty > lim.max_pos_long - r.qty) return RmsCode::Position;
        if (r.off == 0 && r.side == static_cast<uint8_t>(Side::Sell) && lim.max_pos_short > 0 &&
            r.pos->short_qty > lim.max_pos_short - r.qty) return RmsCode::Position;
    }
    if (!r.allow_short && r.side == static_cast<uint8_t>(Side::Sell)) {
        const int64_t avail = r.pos ? r.pos->long_qty - r.pos->short_qty : 0;
        if (avail < r.qty) return RmsCode::Short;
    }
    if (r.sellable >= 0 && r.side == static_cast<uint8_t>(Side::Sell) && r.off != 0 &&
        r.sellable < r.qty) return RmsCode::Settle;
    if (lim.max_live_orders > 0 && r.live_orders >= lim.max_live_orders) return RmsCode::OpenOrders;
    if (lim.max_orders_per_sec > 0 && r.orders_in_window >= lim.max_orders_per_sec) return RmsCode::Rate;
    if (r.side == static_cast<uint8_t>(Side::Buy) && r.free_cash >= 0 && notional > r.free_cash)
        return RmsCode::Cash;
    return RmsCode::Ok;
}

void check_rms_exhaustive() {
    using namespace pitlane;
    RmsLimits lim;
    lim.max_order_qty = 200;
    lim.max_order_notional = 30000;
    lim.max_pos_long = 150;
    lim.max_pos_short = 150;
    lim.max_daily_notional = 25000;
    lim.max_orders_per_sec = 2;
    lim.price_band_ppm = 50000;
    lim.max_live_orders = 2;
    lim.tick_size = 5;
    lim.lot_size = 100;
    const int64_t qty[] = {-1, 0, 1, 100, 200, 300};
    const int64_t px[] = {-5, 0, 100, 101, 105, 110};
    const int64_t last[] = {0, 100};
    const int64_t cash[] = {-1, 5000, 15000, 30000};
    const int64_t daily[] = {0, 15000, 26000};
    const int32_t live[] = {0, 2};
    const int32_t rate[] = {0, 2};
    const int64_t poss[] = {0, 100, 200};
    const int64_t sellable[] = {-1, 0, 100};
    const uint8_t sides[] = {0, 1, 2, 3};
    const uint8_t offs[] = {0, 1};
    const uint8_t bizs[] = {0, 1, 2, 4, 5, 6, 15, 16, 255};
    const uint8_t lots[] = {0, 100};
    const uint8_t limits[] = {0, 100};
    const uint8_t allows[] = {0, 1};
    const int64_t bands[] = {0, 50000};
    int cases = 0;
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    for (int i = 0; i < 250000; ++i) {
        Rms r;
        RmsLimits l = lim;
        const bool halted = xorshift(seed) & 1u;
        if (!halted) r.halt(false); else r.halt(true);
        if (xorshift(seed) % 7 == 0) l.price_band_ppm = bands[xorshift(seed) % 2];
        r.set(l);
        PmsPos pos{};
        pos.long_qty = poss[xorshift(seed) % 3];
        pos.short_qty = poss[xorshift(seed) % 3];
        RmsReq q{};
        q.biz = bizs[xorshift(seed) % (sizeof bizs)];
        q.side = sides[xorshift(seed) % (sizeof sides)];
        q.off = offs[xorshift(seed) % 2];
        q.px = px[xorshift(seed) % (sizeof px / sizeof px[0])];
        q.qty = qty[xorshift(seed) % (sizeof qty / sizeof qty[0])];
        q.last_px = last[xorshift(seed) % 2];
        q.daily_notional = daily[xorshift(seed) % 3];
        q.orders_in_window = rate[xorshift(seed) % 2];
        q.live_orders = live[xorshift(seed) % 2];
        q.free_cash = cash[xorshift(seed) % 4];
        q.pos = (xorshift(seed) & 1u) ? &pos : nullptr;
        q.lot = lots[xorshift(seed) % 2];
        q.lot_min = limits[xorshift(seed) % 2];
        q.lot_max = limits[xorshift(seed) % 2] ? 300 : 0;
        q.sellable = sellable[xorshift(seed) % 3];
        q.allow_short = allows[xorshift(seed) % 2] != 0;
        const RmsCode got = r.check(q);
        const RmsCode want = rms_ref(l, halted, q);
        if (got != want) {
            std::fprintf(stderr, "rms mismatch got=%s want=%s biz=%u side=%u qty=%lld px=%lld\n",
                         rms_code_name(got), rms_code_name(want), q.biz, q.side,
                         static_cast<long long>(q.qty), static_cast<long long>(q.px));
            ++g_fails;
            break;
        }
        ++cases;
    }
    std::printf("[formal] rms cases=%d\n", cases);
}

// ---------------------------------------------------------------------------
// 2. L3 OrderBook: model check against an independent map model.
// ---------------------------------------------------------------------------
struct RefOrd {
    int64_t px{0};
    int64_t qty{0};
    uint8_t side{0};
};

void check_orderbook_model() {
    using namespace pitlane;
    constexpr int kCapOrders = 8;
    OrderBook<64, 64, 32> book(OrderBook<64, 64, 32>::Caps{64, kCapOrders, 32});
    expect(book.invariant(), "book starts invariant");
    expect(book.set_window(1, 8), "book window");
    std::map<uint64_t, RefOrd> ref;
    uint64_t seed = 0x123456789abcdef0ull;
    int cases = 0;

    auto check_state = [&]() {
        expect(book.invariant(), "book invariant");
        expect(book.live() == static_cast<int>(ref.size()), "book live count");
        for (uint8_t side = 1; side <= 2; ++side) {
            int64_t total = 0;
            for (int64_t px = 1; px <= 8; ++px) {
                int64_t qty = 0;
                int32_t cnt = 0;
                for (const auto& kv : ref) {
                    if (kv.second.side == side && kv.second.px == px) {
                        qty += kv.second.qty;
                        ++cnt;
                    }
                }
                total += qty;
                expect(book.qty_at(side, px) == qty, "book level qty");
                expect(book.orders_at(side, px) == cnt, "book level orders");
            }
            expect(book.resting(side) == total, "book resting total");
        }
        for (uint64_t id = 1; id <= 12; ++id) {
            auto it = ref.find(id);
            expect(book.has(id) == (it != ref.end()), "book order presence");
            if (it != ref.end()) {
                expect(book.leaves(id) == it->second.qty, "book order leaves");
                BookOrderView v{};
                expect(book.order(id, v), "book order view");
                expect(v.px == it->second.px && v.qty == it->second.qty &&
                       v.side == it->second.side, "book order fields");
            }
        }
    };

    for (int step = 0; step < 8000; ++step) {
        BookEvent e{};
        const int kind = static_cast<int>(xorshift(seed) % 4);
        e.id = (xorshift(seed) % 12) + 1;
        e.qty = static_cast<int64_t>(xorshift(seed) % 6);
        e.side = static_cast<uint8_t>(xorshift(seed) % 4);
        e.px = static_cast<int64_t>(xorshift(seed) % 11);  // includes 0 and 9..10
        e.ts_us = step;
        if (xorshift(seed) % 4 != 0) {
            e.side = static_cast<uint8_t>((xorshift(seed) % 2) + 1);
            e.px = static_cast<int64_t>((xorshift(seed) % 8) + 1);
            e.qty = static_cast<int64_t>((xorshift(seed) % 5) + 1);
        }
        bool want = false;
        if (kind == 0) {
            e.act = static_cast<uint8_t>(BookAct::Add);
            want = e.id != 0 && e.px > 0 && e.px <= 8 && e.qty > 0 &&
                   (e.side == 1 || e.side == 2) && !ref.count(e.id) &&
                   static_cast<int>(ref.size()) < kCapOrders;
            if (want) ref[e.id] = RefOrd{e.px, e.qty, e.side};
        } else if (kind == 1) {
            e.act = static_cast<uint8_t>(BookAct::Modify);
            auto it = ref.find(e.id);
            if (e.id != 0 && e.qty >= 0 && it != ref.end() &&
                (e.side == 0 || e.side == it->second.side) &&
                (e.qty == 0 || (e.px > 0 && e.px <= 8))) {
                want = true;
                if (e.qty == 0) ref.erase(it);
                else { it->second.px = e.px; it->second.qty = e.qty; }
            }
        } else if (kind == 2) {
            e.act = static_cast<uint8_t>(BookAct::Cancel);
            auto it = ref.find(e.id);
            want = e.id != 0 && it != ref.end();
            if (want) ref.erase(it);
        } else {
            e.act = static_cast<uint8_t>(BookAct::Trade);
            auto it = ref.find(e.id);
            want = e.id != 0 && e.qty > 0 && it != ref.end();
            if (want) {
                if (e.qty >= it->second.qty) ref.erase(it);
                else it->second.qty -= e.qty;
            }
        }
        const bool got = book.apply(e);
        if (got != want) {
            std::fprintf(stderr, "book apply mismatch act=%u step=%d got=%d want=%d\n", e.act,
                         step, got ? 1 : 0, want ? 1 : 0);
            ++g_fails;
            break;
        }
        check_state();
        ++cases;
        if (g_fails > 5) break;
    }
    std::printf("[formal] orderbook steps=%d orders=%zu\n", cases, ref.size());
}

// ---------------------------------------------------------------------------
// 3. FanRing: bounded model check of publish/poll/ack/blocked state machine.
// ---------------------------------------------------------------------------
struct RefFanSlot {
    bool valid{false};
    uint64_t pos{0};
    uint64_t need{0};
    uint64_t acked{0};
    uint32_t val{0};
};

void check_fanring_model() {
    using namespace pitlane;
    FanRing<uint32_t, 4> ring;
    expect(ring.tune(2), "fanring tune");
    expect(!ring.tune(3), "fanring rejects non-power-two");
    const uint32_t cap = ring.capacity();
    RefFanSlot slots[4];
    uint64_t tail = 0;
    uint64_t seed = 0xabcdef0123456789ull;
    int cases = 0;
    for (int step = 0; step < 6000; ++step) {
        const int op = static_cast<int>(xorshift(seed) % 3);
        if (op == 0) {
            const uint64_t need = (xorshift(seed) % 3) + 1;
            bool blocked = false;
            if (tail >= cap) {
                const RefFanSlot& old = slots[tail & (cap - 1)];
                blocked = old.valid && ((old.acked & old.need) != old.need);
            }
            const uint32_t val = static_cast<uint32_t>(step + 1);
            const bool got = ring.publish(val, need);
            expect(got == !blocked, "fanring publish/blocked");
            if (got) {
                RefFanSlot& s = slots[tail & (cap - 1)];
                s = RefFanSlot{true, tail, need, 0, val};
                ++tail;
            }
        } else if (op == 1) {
            const unsigned reader = static_cast<unsigned>(xorshift(seed) % 2);
            const uint64_t pos = tail > 6 ? tail - 6 + (xorshift(seed) % 8) : xorshift(seed) % 8;
            uint32_t out = 0;
            const int got = ring.poll(pos, reader, out, true);
            int want = -1;
            if (pos < tail) {
                const RefFanSlot& s = slots[pos & (cap - 1)];
                if (s.valid && s.pos == pos) {
                    const uint64_t bit = 1ull << reader;
                    want = ((s.need & bit) != 0 && (s.acked & bit) == 0) ? 1 : 0;
                }
            }
            if (got != want) {
                std::fprintf(stderr, "fanring poll mismatch pos=%llu reader=%u got=%d want=%d\n",
                             static_cast<unsigned long long>(pos), reader, got, want);
                ++g_fails;
                break;
            }
            if (got == 1) {
                const RefFanSlot& s = slots[pos & (cap - 1)];
                expect(out == s.val, "fanring poll value");
            }
        } else {
            const unsigned reader = static_cast<unsigned>(xorshift(seed) % 2);
            const uint64_t pos = tail > 6 ? tail - 6 + (xorshift(seed) % 7) : xorshift(seed) % 7;
            bool want = false;
            RefFanSlot* sp = nullptr;
            if (pos < tail) {
                RefFanSlot& s = slots[pos & (cap - 1)];
                if (s.valid && s.pos == pos && (s.need & (1ull << reader)) != 0) {
                    want = true;
                    sp = &s;
                }
            }
            const bool got = ring.ack(pos, reader);
            expect(got == want, "fanring ack");
            if (got && sp) sp->acked |= (1ull << reader);
        }
        expect(ring.tail() == tail, "fanring tail");
        ++cases;
        if (g_fails > 5) break;
    }

    // Drain semantics: unaddressed skip, addressed ack, no redelivery.
    FanRing<uint32_t, 8> drain;
    expect(drain.tune(8), "drain tune");
    expect(drain.publish(11, 1), "drain p0");
    expect(drain.publish(22, 2), "drain p1");
    expect(drain.publish(33, 3), "drain p2");
    uint64_t cur = 0;
    std::vector<uint32_t> got;
    int n = ring_take(drain, cur, 0, true, [&](const uint32_t& v) { got.push_back(v); });
    expect(n == 2 && got.size() == 2 && got[0] == 11 && got[1] == 33, "drain reader0");
    got.clear();
    uint64_t cur1 = 0;
    n = ring_take(drain, cur1, 1, true, [&](const uint32_t& v) { got.push_back(v); });
    expect(n == 2 && got.size() == 2 && got[0] == 22 && got[1] == 33, "drain reader1");
    expect(ring_take(drain, cur1, 1, true, [&](const uint32_t&) {}) == 0, "drain no redelivery");

    // Tag-mode single-consumer path (ack_single).
    FanRing<uint32_t, 4> tag;
    expect(tag.tune(4), "tag tune");
    expect(tag.publish(1, 0) && tag.publish(2, 0), "tag publish first");
    uint32_t out = 0;
    expect(tag.poll(0, 0, out, false) == 1 && out == 1, "tag poll first");
    expect(tag.ack_single(0), "tag ack first");
    expect(tag.publish(3, 0), "tag reuse after ack");
    expect(tag.publish(4, 0) && tag.publish(5, 0), "tag fill capacity");
    expect(!tag.publish(6, 0), "tag blocks on unacked");
    expect(tag.poll(1, 0, out, false) == 1 && out == 2, "tag poll second");
    expect(tag.ack_single(1), "tag ack second");
    expect(tag.publish(6, 0), "tag unblocks after ack");
    std::printf("[formal] fanring steps=%d drained=%d\n", cases, n);
}

// ---------------------------------------------------------------------------
// 4. BroadcastRing: independent reader cursor / sequence model check.
// ---------------------------------------------------------------------------
void check_broadcast_model() {
    using namespace pitlane;
    BroadcastRing<uint32_t, 8> ring;
    expect(ring.tune(4), "broadcast tune");
    expect(!ring.tune(3), "broadcast rejects bad cap");
    struct RModel { BroadcastRing<uint32_t, 8>::Reader r; };
    RModel rm[2] = {ring.reader(), ring.reader()};
    std::map<uint64_t, uint32_t> vals;
    uint64_t written = 0;
    uint64_t seed = 0x1122334455667788ull;
    int reads = 0, skips = 0;
    for (int step = 0; step < 8000; ++step) {
        if (xorshift(seed) % 3 != 0) {
            const uint64_t idx = written + 1;
            const uint32_t v = static_cast<uint32_t>(idx * 2654435761u + 17u);
            ring.publish(v);
            vals[idx] = v;
            written = idx;
            expect(ring.written() == written, "broadcast written");
        } else {
            const int who = static_cast<int>(xorshift(seed) % 2);
            const uint64_t before = rm[who].r.next;
            uint32_t out = 0;
            const bool got = ring.read(rm[who].r, out);
            if (got) {
                const uint64_t got_idx = rm[who].r.next - 1;
                expect(got_idx >= before, "broadcast cursor monotonic");
                expect(got_idx <= written, "broadcast cursor bounded");
                auto it = vals.find(got_idx);
                expect(it != vals.end() && it->second == out, "broadcast body exact");
                if (got_idx == before) ++reads;
                else ++skips;
            } else {
                expect(rm[who].r.next >= before, "broadcast failed read cursor");
            }
        }
        if (step % 997 == 0) {
            rm[1].r = ring.reader();
        }
    }
    // Late attach skips history and starts at tail+1.
    RModel late{ring.reader()};
    expect(late.r.next == ring.written() + 1, "broadcast late attach position");
    ring.publish(424242u);
    uint32_t out = 0;
    expect(ring.read(late.r, out) && out == 424242u, "broadcast late attach reads new");
    // A permanently stalled reader must observe the newest slot without a torn body.
    RModel stalled{ring.reader()};
    for (int i = 0; i < 50; ++i) ring.publish(static_cast<uint32_t>(1000 + i));
    uint32_t last = 0;
    for (int guard = 0; guard < 64 && ring.read(stalled.r, out); ++guard) last = out;
    expect(last == 1049u, "broadcast stalled gets newest body");
    std::printf("[formal] broadcast steps=8000 reads=%d skips=%d\n", reads, skips);
}

// ---------------------------------------------------------------------------
// 5. Order lifecycle + OMS: exhaustive transition table + bounded model check.
// ---------------------------------------------------------------------------
void check_life_exhaustive() {
    using namespace pitlane;
    const Phase phases[] = {Phase::None, Phase::Staged, Phase::Working, Phase::Partial, Phase::PullWait,
                            Phase::Filled, Phase::Cancelled, Phase::Denied, Phase::Expired};
    const LifeEvent events[] = {LifeEvent::Submit, LifeEvent::Accept, LifeEvent::Fill, LifeEvent::Finish,
                                LifeEvent::AskPull, LifeEvent::ConfirmPull, LifeEvent::Reject, LifeEvent::Expire,
                                LifeEvent::Resume, LifeEvent::ResumePartial};
    int cases = 0;
    for (Phase from : phases) {
        for (LifeEvent ev : events) {
            const Phase to = life_next(from, ev);
            if (to != Phase::None) {
                // No transition may leave a terminal order state.
                const bool terminal = from == Phase::Filled || from == Phase::Cancelled ||
                                      from == Phase::Denied || from == Phase::Expired;
                expect(!terminal, "life terminal has no outgoing transition");
                expect(to != Phase::None, "life successful transition target");
            }
            ++cases;
        }
    }
    std::printf("[formal] life transitions cases=%d\n", cases);
}

struct RefOms {
    bool present{false};
    uint64_t local{0}, client{0}, venue_id{0};
    uint32_t venue{0};
    int64_t px{0}, qty{0}, filled{0}, leaves{0}, avg{0};
    uint16_t version{0};
    uint8_t phase{0};
    uint8_t review{0};
    std::deque<uint64_t> seen;
    bool seen_has(uint64_t id) const {
        for (uint64_t v : seen) if (v == id) return true;
        return false;
    }
    void seen_put(uint64_t id) {
        seen.push_back(id);
        if (seen.size() > 8) seen.pop_front();
    }
};

void check_oms_model() {
    using namespace pitlane;
    Oms<64> oms;
    RefOms ref[5];
    uint64_t seed = 0xfedcba9876543210ull;
    int cases = 0;
    for (int step = 0; step < 12000; ++step) {
        const int id = static_cast<int>(xorshift(seed) % 4) + 1;
        const int op = static_cast<int>(xorshift(seed) % 9);
        RefOms& r = ref[id];
        bool want = false;
        bool got = false;
        int64_t now = step + 1;
        if (op == 0) {
            OmsOrder draft{};
            draft.local = static_cast<uint64_t>(id);
            draft.client = static_cast<uint64_t>(id * 100);
            draft.name = static_cast<uint32_t>(id);
            draft.acct = 1;
            draft.side = static_cast<uint8_t>((xorshift(seed) % 2) + 1);
            draft.qty = static_cast<int64_t>((xorshift(seed) % 5) + 1);
            draft.px = static_cast<int64_t>((xorshift(seed) % 10) + 10);
            draft.created_us = now;
            draft.updated_us = now;
            got = oms.submit(draft);
            want = !r.present;
            if (want) {
                r = RefOms{};
                r.present = true;
                r.local = draft.local;
                r.client = draft.client;
                r.px = draft.px;
                r.qty = draft.qty;
                r.leaves = draft.qty;
                r.phase = static_cast<uint8_t>(Phase::Staged);
                r.version = 1;
            }
        } else if (op == 1) {
            const uint64_t vid = static_cast<uint64_t>((xorshift(seed) % 5) + 1);
            got = oms.ack(static_cast<uint64_t>(id), vid, 2, now);
            want = r.present && r.phase == static_cast<uint8_t>(Phase::Staged);
            if (want) {
                r.venue_id = vid;
                r.venue = 2;
                r.version++;
                r.phase = static_cast<uint8_t>(Phase::Working);
            }
        } else if (op == 2 || op == 3) {
            const int64_t q = static_cast<int64_t>((xorshift(seed) % 6));
            const int64_t px = static_cast<int64_t>((xorshift(seed) % 10) + 10);
            const uint64_t fid = static_cast<uint64_t>(xorshift(seed) % 10);
            OmsFill out{};
            got = oms.fill(static_cast<uint64_t>(id), fid, q, px, now, out);
            const uint8_t working = static_cast<uint8_t>(Phase::Working);
            const uint8_t partial = static_cast<uint8_t>(Phase::Partial);
            const uint8_t pull = static_cast<uint8_t>(Phase::PullWait);
            const uint8_t cancelled = static_cast<uint8_t>(Phase::Cancelled);
            const uint8_t expired = static_cast<uint8_t>(Phase::Expired);
            if (q <= 0 || px <= 0 || !r.present) {
                want = false;
            } else {
                const uint8_t phase = r.phase;
                const bool closed = phase == cancelled || phase == expired;
                if (phase != working && phase != partial && phase != pull && !closed) {
                    if (phase == static_cast<uint8_t>(Phase::Filled) ||
                        phase == static_cast<uint8_t>(Phase::Denied)) r.review = 1;
                    want = false;
                } else if (q > r.leaves) {
                    if (closed) r.review = 1;
                    want = false;
                } else if (fid != 0 && r.seen_has(fid)) {
                    out.dup = 1;
                    want = false;
                } else {
                    if (fid != 0) r.seen_put(fid);
                    const int64_t nf = r.filled + q;
                    const int64_t avg = r.filled > 0 ? (r.avg * r.filled + px * q) / nf : px;
                    r.filled = nf;
                    r.leaves -= q;
                    r.avg = avg;
                    r.version++;
                    if (r.leaves == 0) r.phase = static_cast<uint8_t>(Phase::Filled);
                    else if (closed || phase == pull) r.phase = phase;
                    else r.phase = partial;
                    out = OmsFill{q, px, r.leaves, avg, r.phase, 0};
                    want = true;
                }
            }
        } else if (op == 4) {
            got = oms.cancel(static_cast<uint64_t>(id), now);
            want = r.present && (r.phase == static_cast<uint8_t>(Phase::Working) ||
                                 r.phase == static_cast<uint8_t>(Phase::Partial));
            if (want) { r.phase = static_cast<uint8_t>(Phase::PullWait); r.version++; }
        } else if (op == 5) {
            got = oms.confirm_cancel(static_cast<uint64_t>(id), now);
            want = r.present && r.phase == static_cast<uint8_t>(Phase::PullWait);
            if (want) { r.phase = static_cast<uint8_t>(Phase::Cancelled); r.version++; }
        } else if (op == 6) {
            got = oms.expire(static_cast<uint64_t>(id), now);
            want = r.present && (r.phase == static_cast<uint8_t>(Phase::Working) ||
                                 r.phase == static_cast<uint8_t>(Phase::Partial));
            if (want) { r.phase = static_cast<uint8_t>(Phase::Expired); r.version++; }
        } else if (op == 7) {
            got = oms.reject(static_cast<uint64_t>(id), now);
            want = r.present && r.phase == static_cast<uint8_t>(Phase::Staged);
            if (want) { r.phase = static_cast<uint8_t>(Phase::Denied); r.version++; }
        } else {
            const int64_t npx = static_cast<int64_t>((xorshift(seed) % 10) + 10);
            const int64_t nqty = static_cast<int64_t>(xorshift(seed) % 9);
            const uint16_t expected_version =
                static_cast<uint16_t>(r.version + ((xorshift(seed) & 1u) ? 0 : 1));
            OmsOrder before{};
            got = oms.amend(static_cast<uint64_t>(id), npx, nqty, expected_version, before);
            want = r.present && (r.phase == static_cast<uint8_t>(Phase::Working) ||
                                 r.phase == static_cast<uint8_t>(Phase::Partial)) &&
                   npx > 0 && nqty >= r.filled && expected_version == r.version;
            if (want) {
                expect(before.local == r.local && before.px == r.px && before.qty == r.qty &&
                       before.version == r.version, "oms amend before snapshot");
                r.px = npx;
                r.qty = nqty;
                r.leaves = nqty - r.filled;
                r.phase = r.filled == 0 ? static_cast<uint8_t>(Phase::Working)
                                        : static_cast<uint8_t>(Phase::Partial);
                r.version++;
            }
        }
        if (got != want) {
            std::fprintf(stderr, "oms op mismatch op=%d id=%d step=%d got=%d want=%d\n", op, id, step,
                         got ? 1 : 0, want ? 1 : 0);
            ++g_fails;
            break;
        }
        // Verify every live order against the reference model and structural invariants.
        int active_ref = 0;
        int present_ref = 0;
        for (int k = 1; k <= 4; ++k) {
            const OmsOrder* o = oms.find_local(static_cast<uint64_t>(k));
            expect((o != nullptr) == ref[k].present, "oms presence");
            if (!o) continue;
            ++present_ref;
            const RefOms& rr = ref[k];
            expect(o->px == rr.px && o->qty == rr.qty && o->filled == rr.filled &&
                   o->leaves == rr.leaves && o->avg_px == rr.avg && o->version == rr.version &&
                   o->phase == rr.phase && o->venue_id == rr.venue_id && o->venue == rr.venue &&
                   o->review == rr.review, "oms fields match reference");
            expect(o->filled + o->leaves == o->qty && o->filled >= 0 && o->leaves >= 0,
                   "oms qty invariant");
            const bool live = o->phase == static_cast<uint8_t>(Phase::Staged) ||
                              o->phase == static_cast<uint8_t>(Phase::Working) ||
                              o->phase == static_cast<uint8_t>(Phase::Partial) ||
                              o->phase == static_cast<uint8_t>(Phase::PullWait);
            if (live) ++active_ref;
        }
        expect(oms.active() == active_ref, "oms active count");
        expect(oms.size() == present_ref, "oms size");
        ++cases;
        if (g_fails > 5) break;
    }
    std::printf("[formal] oms steps=%d\n", cases);
}

// ---------------------------------------------------------------------------
// 6. FactorEngine: all 8 factor kinds vs an independent reference over a
//    deterministic bounded sample/quote stream.
// ---------------------------------------------------------------------------
int64_t ref_floor_div(int64_t a, int64_t b) {
    // C++ integer division already truncates toward zero for |a|,b in this domain.
    return b == 0 ? 0 : a / b;
}

uint64_t ref_isqrt(uint64_t v) {
    if (v == 0) return 0;
    uint64_t lo = 0, hi = 0xffffffffull;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo + 1) / 2;
        if (mid <= v / mid) lo = mid;
        else hi = mid - 1;
    }
    return lo;
}

void factor_ref(int kind, int window, int64_t scale, const std::vector<int64_t>& px,
                const std::vector<int64_t>& ts, const std::vector<pitlane::TopSnap>& q,
                const std::vector<int64_t>& qts, bool& ready, int64_t& value, int64_t& stamp) {
    using namespace pitlane;
    ready = false;
    value = 0;
    stamp = 0;
    const int count = static_cast<int>(px.size());
    const int w = std::min(window, count);
    switch (kind) {
        case 1: {
            if (count < 2) return;
            const int64_t p0 = px[count - 1], p1 = px[count - 2];
            value = ref_floor_div((p0 - p1) * scale, p1);
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 2: {
            if (w < 2) return;
            const int64_t p0 = px[count - 1], pn = px[count - w];
            value = ref_floor_div((p0 - pn) * scale, pn);
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 3: {
            if (w < 3) return;
            int64_t total = 0;
            for (int k = 0; k + 1 < w; ++k) {
                const int64_t a = px[count - 1 - k], b = px[count - 2 - k];
                total += ref_floor_div((a - b >= 0 ? a - b : b - a) * scale, b);
            }
            value = total / (w - 1);
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 4: {
            if (w < 3) return;
            int64_t sum = 0;
            for (int k = 0; k < w; ++k) sum += px[count - 1 - k];
            const int64_t mean = sum / w;
            int64_t vs = 0;
            for (int k = 0; k < w; ++k) {
                const int64_t d = px[count - 1 - k] - mean;
                vs += d * d;
            }
            const int64_t variance = vs / w;
            if (variance <= 0) value = 0;
            else {
                const uint64_t sd = ref_isqrt(static_cast<uint64_t>(variance));
                value = sd == 0 ? 0 : ref_floor_div((px[count - 1] - mean) * scale,
                                                     static_cast<int64_t>(sd));
            }
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 5: {
            if (w < 2) return;
            const int64_t alpha = ref_floor_div(2 * scale, static_cast<int64_t>(w) + 1);
            int64_t ema = px[count - w];
            for (int k = w - 2; k >= 0; --k) {
                const int64_t x = px[count - 1 - k];
                ema += ref_floor_div(alpha * (x - ema), scale);
            }
            value = ema;
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 6: {
            if (w < 2) return;
            int64_t gain = 0, loss = 0;
            for (int k = 0; k + 1 < w; ++k) {
                const int64_t d = px[count - 1 - k] - px[count - 2 - k];
                if (d > 0) gain += d;
                else if (d < 0) loss += -d;
            }
            const int64_t total = gain + loss;
            value = total == 0 ? 50 * scale : ref_floor_div(100 * scale * gain, total);
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 7: {
            if (q.size() < 2) return;
            const TopSnap& a = q[q.size() - 2];
            const TopSnap& b = q[q.size() - 1];
            int64_t e = 0;
            if (b.bid_px > a.bid_px) e += b.bid_sz;
            else if (b.bid_px < a.bid_px) e -= a.bid_sz;
            else e += b.bid_sz - a.bid_sz;
            if (b.ask_px < a.ask_px) e -= b.ask_sz;
            else if (b.ask_px > a.ask_px) e += a.ask_sz;
            else e -= b.ask_sz - a.ask_sz;
            const int64_t denom = b.bid_sz + b.ask_sz > 0 ? b.bid_sz + b.ask_sz : 1;
            value = ref_floor_div(e * scale, denom);
            stamp = qts.back();
            ready = true;
            return;
        }
        case 8: {
            if (q.empty()) return;
            const TopSnap& b = q.back();
            const int64_t denom = b.bid_sz + b.ask_sz;
            value = denom == 0 ? 0 : ref_floor_div((b.bid_sz - b.ask_sz) * scale, denom);
            stamp = qts.back();
            ready = true;
            return;
        }
        case 10: {
            if (w < 3) return;
            int64_t cov = 0, var = 0, prev = 0;
            for (int k = 0; k + 1 < w; ++k) {
                const int64_t a = px[count - 1 - k], b = px[count - 2 - k];
                if (b <= 0) continue;
                const int64_t r = ref_floor_div((a - b) * scale, b);
                var += ref_floor_div(r * r, scale);
                if (k > 0) cov += ref_floor_div(r * prev, scale);
                prev = r;
            }
            int64_t v = var > 0 ? ref_floor_div(cov * scale, var) : 0;
            if (v > scale) v = scale;
            else if (v < -scale) v = -scale;
            value = v;
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 11: {
            if (w < 2) return;
            int64_t hi = px[count - 1], lo = hi;
            for (int k = 1; k < w; ++k) {
                const int64_t x = px[count - 1 - k];
                if (x > hi) hi = x;
                if (x < lo) lo = x;
            }
            const int64_t range = hi - lo;
            if (range <= 0) value = 0;
            else {
                const int64_t p0 = px[count - 1];
                int64_t v = ref_floor_div((2 * p0 - hi - lo) * scale, range);
                if (v > scale) v = scale;
                else if (v < -scale) v = -scale;
                value = v;
            }
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 12: {
            if (w < 2 || q.empty()) return;
            int64_t abs_sum = 0;
            for (int k = 0; k + 1 < w; ++k) {
                const int64_t a = px[count - 1 - k], b = px[count - 2 - k];
                if (b <= 0) continue;
                int64_t d = a - b;
                if (d < 0) d = -d;
                abs_sum += ref_floor_div(d * scale, b);
            }
            const int64_t avg_ret = abs_sum / (w - 1);
            const int qw = w < static_cast<int>(q.size()) ? w : static_cast<int>(q.size());
            int64_t depth_sum = 0;
            for (int k = 0; k < qw; ++k) {
                const TopSnap& s = q[q.size() - 1 - k];
                depth_sum += s.bid_sz + s.ask_sz;
            }
            const int64_t depth = qw > 0 ? depth_sum / qw : 0;
            value = ref_floor_div(avg_ret * scale, depth > 0 ? depth : 1);
            stamp = ts[count - 1];
            ready = true;
            return;
        }
        case 13: {
            const int qw = w < static_cast<int>(q.size()) ? w : static_cast<int>(q.size());
            if (qw < 2) return;
            int64_t sum = 0;
            for (int k = 0; k + 1 < qw; ++k) {
                const TopSnap& a = q[q.size() - 2 - k];
                const TopSnap& b = q[q.size() - 1 - k];
                int64_t e = 0;
                if (b.bid_px > a.bid_px) e += b.bid_sz;
                else if (b.bid_px < a.bid_px) e -= a.bid_sz;
                else e += b.bid_sz - a.bid_sz;
                if (b.ask_px < a.ask_px) e -= b.ask_sz;
                else if (b.ask_px > a.ask_px) e += a.ask_sz;
                else e -= b.ask_sz - a.ask_sz;
                const int64_t denom = b.bid_sz + b.ask_sz;
                sum += ref_floor_div(e * scale, denom > 0 ? denom : 1);
            }
            value = sum / (qw - 1);
            stamp = qts.back();
            ready = true;
            return;
        }
        default: return;
    }
}

void check_factor_model() {
    using namespace pitlane;
    FactorEngine<12, 16> eng;
    const uint8_t kinds[] = {1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13};
    for (int i = 0; i < 12; ++i) {
        FactorSpec s{static_cast<uint32_t>(i), kinds[i], 4, 10000};
        expect(eng.add(s), "factor add");
    }
    std::vector<int64_t> px, ts;
    std::vector<TopSnap> q;
    std::vector<int64_t> qts;
    uint64_t seed = 0x3141592653589793ull;
    int cases = 0;
    for (int step = 0; step < 400; ++step) {
        const int64_t p = static_cast<int64_t>((xorshift(seed) % 81) + 120);
        const int64_t t = 1000000 + step * 100;
        expect(eng.on_sample(p, t), "factor sample");
        px.push_back(p);
        ts.push_back(t);
        if (px.size() > 16) { px.erase(px.begin()); ts.erase(ts.begin()); }
        if (step % 2 == 0) {
            const int64_t base = static_cast<int64_t>((xorshift(seed) % 21) + 110);
            TopSnap qi{};
            qi.bid_px = base;
            qi.ask_px = base + static_cast<int64_t>((xorshift(seed) % 4) + 1);
            qi.bid_sz = static_cast<int64_t>((xorshift(seed) % 10) + 1);
            qi.ask_sz = static_cast<int64_t>((xorshift(seed) % 10) + 1);
            expect(eng.on_quote(qi.bid_px, qi.ask_px, qi.bid_sz, qi.ask_sz, t), "factor quote");
            q.push_back(qi);
            qts.push_back(t);
            if (q.size() > 16) { q.erase(q.begin()); qts.erase(qts.begin()); }
        }
        for (int slot = 0; slot < 12; ++slot) {
            FactorValue got{};
            const bool ok = eng.value(slot, got);
            bool ready = false;
            int64_t value = 0, stamp = 0;
            factor_ref(kinds[slot], 4, 10000, px, ts, q, qts, ready, value, stamp);
            if (ok != ready || got.ready != (ready ? 1 : 0)) {
                std::fprintf(stderr, "factor readiness mismatch kind=%u step=%d ok=%d ready=%d\n",
                             kinds[slot], step, ok ? 1 : 0, ready ? 1 : 0);
                ++g_fails;
                break;
            }
            if (ready && (got.value != value || got.stamp_us != stamp)) {
                std::fprintf(stderr, "factor value mismatch kind=%u step=%d got=%lld want=%lld\n",
                             kinds[slot], step, static_cast<long long>(got.value),
                             static_cast<long long>(value));
                ++g_fails;
                break;
            }
        }
        ++cases;
        if (g_fails > 5) break;
    }
    std::printf("[formal] factor steps=%d kinds=12\n", cases);
}

// ---------------------------------------------------------------------------
// 7. Backtest report: drawdown episodes, period returns and excess metrics
//    against an independent brute-force model over random small curves.
// ---------------------------------------------------------------------------
void check_backtest_report_model() {
    using namespace trading_study;
    uint64_t seed = 0x51f15e5eed01ull;
    int cases = 0;
    for (int iter = 0; iter < 800; ++iter) {
        const int n = 2 + static_cast<int>(xorshift(seed) % 23);
        int64_t ts[32]{};
        int64_t eq[32]{};
        int64_t bench[32]{};
        const int64_t day = 86400000000ll;
        ts[0] = 1577836800ll * 1000000ll;  // 2020-01-01
        const int64_t start = 1000000;
        eq[0] = start;
        bench[0] = start;
        for (int i = 1; i < n; ++i) {
            const int64_t days = 1 + static_cast<int64_t>(xorshift(seed) % 35);
            ts[i] = ts[i - 1] + days * day;
            const int64_t deq = static_cast<int64_t>(xorshift(seed) % 200001) - 100000;
            const int64_t db = static_cast<int64_t>(xorshift(seed) % 160001) - 80000;
            int64_t e = eq[i - 1] + deq;
            if (e < 100000) e = 100000;
            eq[i] = e;
            int64_t b = bench[i - 1] + db;
            if (b < 100000) b = 100000;
            bench[i] = b;
        }
        BacktestReport rpt{};
        expect(summarize(ts, eq, bench, n, start, rpt), "report summarize");
        expect(rpt.final_equity == eq[n - 1], "report final equity");
        const int64_t total = static_cast<int64_t>((static_cast<__int128>(eq[n - 1] - start) * 1000000) / start);
        const int64_t bret = static_cast<int64_t>((static_cast<__int128>(bench[n - 1] - start) * 1000000) / start);
        expect(rpt.total_return_ppm == total, "report total return");
        expect(rpt.benchmark_return_ppm == bret, "report benchmark return");
        expect(rpt.excess_ppm == total - bret, "report excess");
        expect(rpt.tracking_error_milli >= 0, "report tracking error non-negative");
        expect(rpt.excess_dd_ppm >= 0 && rpt.excess_dd_ppm <= 1000000, "report excess dd bounded");
        if (rpt.month_n < 2) {
            expect(rpt.info_ratio_milli == 0 && rpt.tracking_error_milli == 0 && rpt.beta_milli == 0 &&
                       rpt.alpha_ppm == 0,
                   "report relative metrics zero for short span");
        }

        int64_t max_dd = 0;
        for (int i = 0; i < n; ++i) {
            for (int j = i + 1; j < n; ++j) {
                if (eq[i] <= eq[j]) continue;
                const int64_t d = static_cast<int64_t>(
                    (static_cast<__int128>(eq[i] - eq[j]) * 1000000) / eq[i]);
                if (d > max_dd) max_dd = d;
            }
        }
        if (max_dd > 0) {
            expect(rpt.dd_n > 0, "report drawdown present");
            expect(rpt.dd[0].depth_ppm == max_dd, "report top drawdown matches brute force");
        } else {
            expect(rpt.dd_n == 0, "report no drawdown on monotone curve");
        }
        expect(rpt.dd_n <= 8, "report drawdown cap");
        for (int i = 0; i < rpt.dd_n; ++i) {
            const DrawdownRow& d = rpt.dd[i];
            expect(d.depth_ppm > 0, "drawdown positive depth");
            expect(d.peak_idx < d.trough_idx && d.trough_idx < n, "drawdown index order");
            if (i > 0) expect(rpt.dd[i - 1].depth_ppm >= d.depth_ppm, "drawdown sorted");
            const int64_t want = report_ret_ppm(eq[d.peak_idx], eq[d.trough_idx]);
            expect((-want) == d.depth_ppm, "drawdown depth matches curve");
            if (d.recover_idx >= 0) {
                expect(d.recover_idx > d.trough_idx && d.recover_idx < n, "drawdown recovery order");
                expect(eq[d.recover_idx] >= eq[d.peak_idx], "drawdown recovery level");
                expect(d.recovery_bars == d.recover_idx - d.trough_idx, "drawdown recovery bars");
                expect(d.length_bars == d.recover_idx - d.peak_idx, "drawdown length bars");
            } else {
                expect(d.recovery_bars == -1, "unrecovered drawdown marker");
                expect(d.length_bars == n - 1 - d.peak_idx, "unrecovered drawdown length");
            }
            expect(d.to_trough_bars == d.trough_idx - d.peak_idx, "drawdown to trough bars");
        }
        // Monthly returns compound into the matching yearly row within a small
        // rounding tolerance of integer truncation.
        expect(rpt.month_n >= 1 && rpt.month_n <= 96, "month rows present");
        expect(rpt.year_n >= 1 && rpt.year_n <= rpt.month_n, "year rows present");
        for (int i = 0; i < rpt.month_n; ++i) {
            if (i == 0) continue;
            const PeriodRow& a = rpt.months[i - 1];
            const PeriodRow& b = rpt.months[i];
            expect(a.year < b.year || (a.year == b.year && a.month < b.month), "month rows ordered");
        }
        for (int y = 0; y < rpt.year_n; ++y) {
            int64_t acc = 0;
            int months = 0;
            for (int m = 0; m < rpt.month_n; ++m) {
                if (rpt.months[m].year != rpt.years[y].year) continue;
                if (months == 0) acc = rpt.months[m].return_ppm;
                else {
                    acc = acc + rpt.months[m].return_ppm +
                          static_cast<int64_t>((static_cast<__int128>(acc) * rpt.months[m].return_ppm) / 1000000);
                }
                ++months;
            }
            expect(months > 0, "year has months");
            const int64_t diff = acc - rpt.years[y].return_ppm;
            expect(diff >= -4 && diff <= 4, "year compounds monthly returns");
        }
        ++cases;
    }
    std::printf("[formal] backtest report cases=%d\n", cases);
}

// ---------------------------------------------------------------------------
// 8. Config diff model: applying the generated unified diff to the old text
//    reconstructs the new text for random small configs.
// ---------------------------------------------------------------------------
void check_config_diff_model() {
    uint64_t seed = 0xc0ff1e0dd1ffull;
    const char* vocab[] = {"alpha", "beta=1", "gamma", "# comment", ""};
    int cases = 0;
    for (int iter = 0; iter < 600; ++iter) {
        const int n = 1 + static_cast<int>(xorshift(seed) % 7);
        const int m = 1 + static_cast<int>(xorshift(seed) % 7);
        std::string a, b;
        for (int i = 0; i < n; ++i) {
            a += vocab[xorshift(seed) % 5];
            a += "\n";
        }
        for (int i = 0; i < m; ++i) {
            b += vocab[xorshift(seed) % 5];
            b += "\n";
        }
        char diff[8192]{};
        const auto st = trading_ops::conf_diff(a.data(), static_cast<int>(a.size()), b.data(),
                                               static_cast<int>(b.size()), diff, sizeof diff);
        expect(st.changed == (a != b), "diff changed flag");
        expect(!st.truncated, "small diff not truncated");
        if (!st.changed) continue;
        std::vector<std::string> old_lines, out_lines;
        trading_ops::conf_split_lines(a.data(), static_cast<int>(a.size()), old_lines);
        std::size_t old_pos = 0;
        const char* p = diff;
        int adds = 0, dels = 0;
        while (p && *p) {
            const char* e = std::strchr(p, '\n');
            const std::string line(p, e ? static_cast<std::size_t>(e - p) : std::strlen(p));
            p = e ? e + 1 : p + std::strlen(p);
            if (line.empty()) continue;
            if (line[0] == '@') {
                int os = 0, oc = 0, ns = 0, nc = 0;
                if (std::sscanf(line.c_str(), "@@ -%d,%d +%d,%d @@", &os, &oc, &ns, &nc) == 4 && os > 0) {
                    const std::size_t want = static_cast<std::size_t>(os - 1);
                    while (old_pos < want && old_pos < old_lines.size()) out_lines.push_back(old_lines[old_pos++]);
                }
            } else if (line[0] == ' ') {
                if (old_pos < old_lines.size()) out_lines.push_back(old_lines[old_pos]);
                ++old_pos;
            } else if (line[0] == '-') {
                ++old_pos;
                ++dels;
            } else if (line[0] == '+') {
                out_lines.push_back(line.substr(1));
                ++adds;
            }
        }
        while (old_pos < old_lines.size()) out_lines.push_back(old_lines[old_pos++]);
        std::string rebuilt;
        for (const auto& l : out_lines) rebuilt += l + "\n";
        expect(rebuilt == b, "diff applies to new text");
        expect(adds == st.adds && dels == st.dels, "diff counts match applied lines");
        // A small output cap must stay bounded and mark truncation if needed.
        char tiny[32]{};
        const auto st_small = trading_ops::conf_diff(a.data(), static_cast<int>(a.size()), b.data(),
                                                     static_cast<int>(b.size()), tiny, sizeof tiny);
        expect(st_small.changed && std::strlen(tiny) < sizeof tiny, "diff cap respected");
        ++cases;
    }
    std::printf("[formal] config diff cases=%d\n", cases);
}

// ---------------------------------------------------------------------------
// 9. Option analytics model: randomized put-call parity, no-arbitrage bounds,
//    implied-vol round trip and synthetic forward parity.
// ---------------------------------------------------------------------------
void check_option_model() {
    uint64_t seed = 0x0a71f00d5eedull;
    int cases = 0;
    int american_cases = 0;
    for (int iter = 0; iter < 500; ++iter) {
        const long double u = static_cast<long double>(xorshift(seed) % 1000000) / 1000000.0L;
        const long double u2 = static_cast<long double>(xorshift(seed) % 1000000) / 1000000.0L;
        const long double u3 = static_cast<long double>(xorshift(seed) % 1000000) / 1000000.0L;
        trading_study::OptionInputs c{};
        c.call = true;
        c.spot = 50.0L + u * 150.0L;
        c.strike = 50.0L + u2 * 150.0L;
        c.ttm_years = 0.05L + u3 * 1.95L;
        c.rate = -0.02L + u * 0.10L;
        c.carry = u2 * 0.06L;
        c.vol = 0.05L + u3 * 1.45L;
        trading_study::OptionInputs p = c;
        p.call = false;
        trading_study::OptionOutputs co{}, po{};
        expect(trading_study::option_eval(c, co) && co.ok, "option call eval");
        expect(trading_study::option_eval(p, po) && po.ok, "option put eval");
        const long double parity = c.spot * std::exp(-c.carry * c.ttm_years) -
                                   c.strike * std::exp(-c.rate * c.ttm_years);
        expect(std::fabs((co.price - po.price) - parity) < 1e-7L, "option put-call parity");
        expect(co.price >= co.intrinsic - 1e-9L && po.price >= po.intrinsic - 1e-9L, "option intrinsic bounds");
        expect(co.delta >= 0 && co.delta <= 1 && po.delta >= -1 && po.delta <= 0, "option delta bounds");
        expect(co.gamma >= 0 && co.vega >= 0, "option gamma/vega non-negative");
        trading_study::OptionOutputs io{};
        expect(trading_study::option_implied(c, co.price, io) && io.ok, "option implied solve");
        // Deep ITM options whose time value is below long-double resolution
        // carry no recoverable volatility information; only check round trip
        // when the time value is numerically meaningful.
        if (co.time_value > 1e-9L * c.spot) {
            expect(std::fabs(io.iv - c.vol) < 5e-4L, "option implied round trip");
        } else {
            expect(io.iv > 0 && io.iv <= 5.0L, "option implied low-bound");
        }
        long double fwd = 0, carry = 0;
        char note[32]{};
        expect(trading_study::option_parity_forward(co.price, po.price, c.strike, c.rate, c.ttm_years, c.spot, fwd,
                                                     carry, note, sizeof note),
               "option parity forward");
        expect(std::fabs(fwd - co.synthetic_fwd) < 1e-6L, "option parity forward model match");
        expect(std::fabs(carry - c.carry) < 1e-6L, "option implied carry match");
        ++cases;
        // American exercise through a bounded CRR tree.
        trading_study::OptionInputs am = c;
        am.american = true;
        am.steps = 64;
        trading_study::OptionOutputs ao{};
        expect(trading_study::option_eval(am, ao) && ao.ok, "option american eval");
        const long double imm = am.call ? std::max(0.0L, am.spot - am.strike)
                                        : std::max(0.0L, am.strike - am.spot);
        const long double up = am.call ? am.spot : am.strike;
        expect(ao.price >= imm - 1e-6L && ao.price <= up + 1e-6L, "option american bounds");
        expect(ao.delta >= -1.0L - 1e-6L && ao.delta <= 1.0L + 1e-6L, "option american delta bounds");
        expect(ao.gamma >= -1e-6L && ao.vega >= -1e-6L, "option american gamma/vega non-negative");
        expect(ao.early_exercise_premium >= 0, "option american premium non-negative");
        if (ao.vega > 1e-3L * c.spot) {
            trading_study::OptionOutputs aio{};
            expect(trading_study::option_implied(am, ao.price, aio) && aio.ok, "option american implied solve");
            expect(std::fabs(aio.iv - c.vol) < 2e-3L, "option american implied round trip");
        }
        ++american_cases;
    }
    std::printf("[formal] option analytics cases=%d american_cases=%d\n", cases, american_cases);
}

// ---------------------------------------------------------------------------
// 10. Clearing book: bounded exhaustive fill/cash/settle traces plus a
//     randomized full-feature trace against an independent reference model.
// ---------------------------------------------------------------------------
using namespace pitlane;

struct RefClearing {
    struct Lot {
        uint32_t name{0};
        int side{1};
        int64_t qty{0};
        int64_t px{0};
        int64_t settle_px{0};
        int64_t mult{1};
        int64_t margin_ppm{0};
        uint8_t ccy{0};
        bool today{true};
    };
    struct Agg {
        uint32_t name{0};
        uint8_t ccy{0};
        int64_t realized{0};
        int64_t realized_settle{0};
        int64_t fees{0};
        int64_t commission{0};
        int64_t stamp{0};
        int64_t trades{0};
        int64_t turnover{0};
    };
    std::vector<Lot> lots;
    std::vector<Agg> aggs;
    std::vector<ClrCashMove> moves;
    std::vector<ClrTrade> trades;
    std::vector<ClrDayStat> days;
    std::map<std::pair<uint32_t, int64_t>, bool> corp_seen;
    int64_t rates[kClrMaxCcy]{};
    int64_t cash_in{0};
    int64_t deposits{0};
    int64_t withdrawals{0};
    int64_t income{0};
    int64_t expense{0};
    int64_t mgmt_fee{0};
    int64_t custody_fee{0};
    int64_t sales_fee{0};
    int64_t fin_interest{0};
    int64_t shares{0};
    int64_t shares_in{0};
    int64_t shares_out{0};
    int64_t subs{0};
    int64_t redemptions{0};
    int64_t distributions_ppm{0};
    int64_t flow_since_settle{0};
    int64_t pre_equity{0};
    bool has_pre{false};
    int64_t peak_nav{0};
    int64_t last_equity{0};
    int64_t last_nav{0};
    bool has_nav{false};
    int64_t trade_count{0};
    int64_t day_realized{0};
    int64_t day_fees{0};
    int64_t day_trades{0};
    int64_t day_turnover{0};
    int64_t day_settled{0};
    int64_t settle_us{0};
    uint32_t day_seq{0};
    int64_t trade_seq{0};
    int64_t cash_seq{0};

    RefClearing() { rates[0] = kClrPpm; }

    static int64_t sat_mul(int64_t a, int64_t b) {
        const __int128 p = static_cast<__int128>(a) * b;
        if (p > INT64_MAX) return INT64_MAX;
        if (p < INT64_MIN) return INT64_MIN;
        return static_cast<int64_t>(p);
    }
    void register_ccy(int id) {
        if (id >= 0 && id < kClrMaxCcy && rates[id] == 0) rates[id] = kClrPpm;
    }
    void set_rate(int id, int64_t fx) {
        if (id >= 0 && id < kClrMaxCcy) rates[id] = fx;
    }
    int64_t rate(int id) const { return id >= 0 && id < kClrMaxCcy ? rates[id] : 0; }
    int64_t cash_balance() const {
        return cash_in + deposits - withdrawals + income - expense + subs - redemptions;
    }
    int64_t unit_nav() const {
        const int64_t eq = has_nav ? last_equity : cash_balance();
        return shares > 0 ? eq * kClrNavScale / shares : 0;
    }
    void set_cash(int64_t v) {
        cash_in = v;
        if (!has_pre) {
            pre_equity = v;
            has_pre = true;
        }
    }
    void set_shares(int64_t v) {
        shares = v > 0 ? v : 0;
        if (shares > 0 && peak_nav == 0 && last_equity > 0) peak_nav = last_equity * kClrNavScale / shares;
    }
    Agg& agg(uint32_t name, uint8_t ccy) {
        for (auto& a : aggs)
            if (a.name == name) return a;
        Agg a{};
        a.name = name;
        a.ccy = ccy;
        aggs.push_back(a);
        return aggs.back();
    }
    int64_t net_qty(uint32_t name) const {
        int64_t v = 0;
        for (const auto& l : lots)
            if (l.name == name) v += l.side * l.qty;
        return v;
    }
    void add_lot(uint32_t name, int side, int64_t qty, int64_t px, int64_t mult, int64_t margin, uint8_t ccy,
                 bool today) {
        if (lots.size() < static_cast<size_t>(kClrMaxLots)) {
            Lot l;
            l.name = name;
            l.side = side;
            l.qty = qty;
            l.px = px;
            l.settle_px = px;
            l.mult = mult;
            l.margin_ppm = margin;
            l.ccy = ccy;
            l.today = today;
            lots.push_back(l);
            return;
        }
        for (int i = static_cast<int>(lots.size()) - 1; i >= 0; --i) {
            Lot& l = lots[static_cast<size_t>(i)];
            if (l.name == name && l.side == side) {
                const int64_t total = l.qty + qty;
                l.px = (l.px * l.qty + px * qty) / (total > 0 ? total : 1);
                l.settle_px = (l.settle_px * l.qty + px * qty) / (total > 0 ? total : 1);
                l.qty = total;
                return;
            }
        }
    }
    void add_zero_cost(uint32_t name, int64_t qty, int64_t mult, int64_t margin, uint8_t ccy, bool today) {
        if (qty <= 0) return;
        if (lots.size() < static_cast<size_t>(kClrMaxLots)) {
            Lot l;
            l.name = name;
            l.side = 1;
            l.qty = qty;
            l.px = 0;
            l.settle_px = 0;
            l.mult = mult;
            l.margin_ppm = margin;
            l.ccy = ccy;
            l.today = today;
            lots.push_back(l);
            return;
        }
        for (int i = static_cast<int>(lots.size()) - 1; i >= 0; --i) {
            Lot& l = lots[static_cast<size_t>(i)];
            if (l.name == name && l.side > 0) {
                l.qty += qty;
                return;
            }
        }
    }
    void book_internal(uint8_t kind, int64_t amount, int64_t stamp) {
        ClrCashMove m{};
        m.seq = ++cash_seq;
        m.stamp_us = stamp;
        m.kind = kind;
        m.ccy = 0;
        m.amount = amount;
        m.base_amount = amount;
        moves.push_back(m);
    }
    ClrCashMove book_cash(uint8_t kind, int64_t amount, uint8_t ccy, int64_t stamp) {
        ClrCashMove m{};
        if (amount <= 0 || kind < kClrDeposit || kind > kClrWithdraw) return m;
        const int64_t fx = rate(ccy);
        if (fx <= 0) return m;
        const int64_t base = amount * fx / kClrPpm;
        if (base <= 0) return m;
        if (kind == kClrWithdraw && base > cash_balance()) return m;
        m.seq = ++cash_seq;
        m.stamp_us = stamp;
        m.kind = kind;
        m.ccy = ccy;
        m.amount = amount;
        m.base_amount = base;
        if (kind == kClrDeposit) {
            deposits += base;
            flow_since_settle += base;
        } else {
            withdrawals += base;
            flow_since_settle -= base;
        }
        moves.push_back(m);
        return m;
    }
    void accrue_expense(uint8_t kind, int64_t amount, int64_t stamp) {
        if (amount == 0) return;
        expense += amount;
        switch (kind) {
            case kClrMgmtFee: mgmt_fee += amount; break;
            case kClrCustodyFee: custody_fee += amount; break;
            case kClrSalesFee: sales_fee += amount; break;
            default: break;
        }
        book_internal(kClrFee, amount, stamp);
    }
    void accrue_interest(int64_t amount, int64_t stamp) {
        if (amount == 0) return;
        expense += amount;
        fin_interest += amount;
        book_internal(kClrInterest, amount, stamp);
    }
    bool subscribe(int64_t sh, int64_t stamp) {
        if (sh <= 0 || shares <= 0) return false;
        const int64_t nav = unit_nav();
        if (nav <= 0) return false;
        const int64_t amount = sh * nav / kClrNavScale;
        if (amount <= 0) return false;
        shares += sh;
        shares_in += sh;
        subs += amount;
        flow_since_settle += amount;
        book_internal(kClrSubscribe, amount, stamp);
        return true;
    }
    bool redeem(int64_t sh, int64_t stamp) {
        if (sh <= 0 || sh > shares) return false;
        const int64_t nav = unit_nav();
        if (nav <= 0) return false;
        const int64_t amount = sh * nav / kClrNavScale;
        shares -= sh;
        shares_out += sh;
        redemptions += amount;
        flow_since_settle -= amount;
        book_internal(kClrRedeem, -amount, stamp);
        return true;
    }
    ClrCorpOut apply_corp(const ClrCorp& c, int64_t now) {
        ClrCorpOut out{};
        if (c.name == 0) return out;
        if (corp_seen.find({c.name, c.event_id}) != corp_seen.end()) return out;
        if (c.kind == kClrCashDiv) {
            const int64_t qty = net_qty(c.name);
            const int64_t gross = sat_mul(qty, c.per10_cash) / 10 / kClrPxScale;
            const int64_t tax = gross > 0 ? gross * c.tax_ppm / kClrPpm : 0;
            const int64_t net = gross - tax;
            out.cash = net;
            out.tax = tax;
            income += net;
            if (net != 0) book_internal(kClrDividend, net, now);
            if (gross > 0 && shares > 0) distributions_ppm += gross * kClrNavScale / shares;
            out.applied = true;
            corp_seen[{c.name, c.event_id}] = true;
            return out;
        }
        if (c.kind == kClrStockDiv) {
            const int64_t qty = net_qty(c.name);
            if (qty < 0) {
                out.short_blocked = true;
                return out;
            }
            const int64_t add = sat_mul(qty, c.per10_stock) / 10;
            if (add > 0) {
                int64_t mult = 1, margin = 0;
                uint8_t ccy = 0;
                bool today = true, found = false;
                for (const auto& l : lots) {
                    if (l.name != c.name || l.side < 0 || l.qty <= 0) continue;
                    mult = l.mult;
                    margin = l.margin_ppm;
                    ccy = l.ccy;
                    today = l.today;
                    found = true;
                    break;
                }
                if (!found) return out;
                add_zero_cost(c.name, add, mult, margin, ccy, today);
                out.qty_added = add;
            }
            out.applied = true;
            corp_seen[{c.name, c.event_id}] = true;
            return out;
        }
        if (c.kind == kClrSplit || c.kind == kClrMerge) {
            if (c.num <= 0 || c.den <= 0) return out;
            if (c.kind == kClrMerge && c.num >= c.den) return out;
            if (net_qty(c.name) == 0) {
                out.applied = true;
                corp_seen[{c.name, c.event_id}] = true;
                return out;
            }
            for (const auto& l : lots) {
                if (l.name != c.name || l.qty <= 0) continue;
                if (sat_mul(l.qty, c.num) / c.den <= 0) return out;
            }
            int64_t added = 0, removed = 0;
            for (auto& l : lots) {
                if (l.name != c.name || l.qty <= 0) continue;
                const int64_t nq = sat_mul(l.qty, c.num) / c.den;
                int64_t np = sat_mul(l.px, c.den) / c.num;
                int64_t ns = sat_mul(l.settle_px, c.den) / c.num;
                if (l.px > 0 && np <= 0) np = 1;
                if (l.settle_px > 0 && ns <= 0) ns = 1;
                if (nq > l.qty) added += nq - l.qty;
                else removed += l.qty - nq;
                l.qty = nq;
                l.px = np;
                l.settle_px = ns;
            }
            out.qty_added = added;
            out.qty_removed = removed;
            out.applied = true;
            corp_seen[{c.name, c.event_id}] = true;
            return out;
        }
        return out;
    }
    ClrFillOut apply(const ClrFillIn& f, int64_t stamp) {
        ClrFillOut out{};
        if (f.qty <= 0 || f.px <= 0 || f.name == 0) return out;
        const int64_t mult = f.mult > 0 ? f.mult : 1;
        const int64_t notional = f.px * f.qty * mult / kClrPxScale;
        const int64_t close_fee_ppm = f.close_fee_ppm >= 0 ? f.close_fee_ppm : f.fee_ppm;
        const int64_t close_today_ppm = f.close_today_fee_ppm >= 0 ? f.close_today_fee_ppm : close_fee_ppm;
        const int8_t close_side = f.side == 1 ? static_cast<int8_t>(-1) : static_cast<int8_t>(1);
        int64_t remaining = f.qty;
        for (size_t i = 0; i < lots.size() && remaining > 0;) {
            Lot& l = lots[i];
            if (l.name != f.name || l.side != close_side || l.qty <= 0) {
                ++i;
                continue;
            }
            const int64_t take = l.qty < remaining ? l.qty : remaining;
            const int64_t close_delta =
                (close_side > 0 ? (f.px - l.px) : (l.px - f.px)) * take * l.mult / kClrPxScale;
            const int64_t settle_delta =
                (close_side > 0 ? (f.px - l.settle_px) : (l.settle_px - f.px)) * take * l.mult / kClrPxScale;
            out.realized += close_delta;
            out.realized_settle += settle_delta;
            out.closed_qty += take;
            if (l.today) out.closed_today += take;
            else out.closed_yday += take;
            const int64_t cr = l.today ? close_today_ppm : close_fee_ppm;
            out.close_fee += take * f.px * l.mult / kClrPxScale * cr / kClrPpm;
            remaining -= take;
            l.qty -= take;
            if (l.qty == 0) lots.erase(lots.begin() + static_cast<std::ptrdiff_t>(i));
            else ++i;
        }
        int64_t open_var = 0;
        const int8_t open_side = f.side == 1 ? static_cast<int8_t>(1) : static_cast<int8_t>(-1);
        if (remaining > 0 && (f.side == 1 || f.allow_short)) {
            add_lot(f.name, open_side, remaining, f.px, mult, f.margin_ppm, f.ccy, true);
            out.opened_qty = remaining;
            open_var = remaining * f.px * mult / kClrPxScale * f.fee_ppm / kClrPpm;
        }
        out.open_fee = open_var;
        int64_t commission = out.open_fee + out.close_fee;
        if (f.min_fee > 0 && commission < f.min_fee) commission = f.min_fee;
        if (commission < 0) commission = 0;
        const int64_t stamp_v = f.side == 2 ? notional * f.stamp_ppm / kClrPpm : 0;
        out.commission = commission;
        out.stamp = stamp_v;
        out.fee = commission + stamp_v;
        ++trade_count;
        day_trades += 1;
        day_turnover += notional;
        Agg& a = agg(f.name, f.ccy);
        a.realized += out.realized;
        a.realized_settle += out.realized_settle;
        a.fees += out.fee;
        a.commission += commission;
        a.stamp += stamp_v;
        a.trades += 1;
        a.turnover += notional;
        day_realized += out.realized;
        day_fees += out.fee;
        ClrTrade t{};
        t.seq = ++trade_seq;
        t.stamp_us = stamp;
        t.name = f.name;
        t.side = f.side;
        t.qty = f.qty;
        t.px = f.px;
        t.fee = out.fee;
        t.realized = out.realized;
        t.realized_settle = out.realized_settle;
        t.closed_today = out.closed_today;
        t.closed_yday = out.closed_yday;
        trades.push_back(t);
        return out;
    }
    static int64_t mark_of(uint32_t name, const ClrMark* marks, int n, int64_t fallback, bool settle) {
        if (marks) {
            for (int i = 0; i < n; ++i) {
                if (marks[i].name != name) continue;
                const int64_t v = settle ? (marks[i].settle > 0 ? marks[i].settle : marks[i].last) : marks[i].last;
                return v > 0 ? v : fallback;
            }
        }
        return fallback;
    }
    void settle(int64_t now, const ClrMark* marks, int n) {
        int64_t settled = 0;
        if (marks && n > 0) {
            for (auto& l : lots) {
                if (l.qty <= 0) continue;
                const int64_t s = mark_of(l.name, marks, n, l.settle_px, true);
                if (s <= 0) continue;
                const int64_t delta =
                    (l.side > 0 ? (s - l.settle_px) : (l.settle_px - s)) * l.qty * l.mult / kClrPxScale;
                if (delta != 0) {
                    agg(l.name, l.ccy).realized_settle += delta;
                    settled += delta;
                }
                l.settle_px = s;
            }
        }
        day_settled = settled;
        ClrDayStat d{};
        d.day_seq = day_seq + 1;
        d.settle_us = now;
        const int64_t eq = has_nav ? last_equity : cash_balance();
        d.equity = eq;
        d.cash_balance = cash_balance();
        d.unit_nav = last_nav;
        d.realized = day_realized;
        d.settled = settled;
        d.fees = day_fees;
        d.trades = day_trades;
        d.turnover = day_turnover;
        d.deposits = deposits;
        d.withdrawals = withdrawals;
        d.income = income;
        d.expense = expense;
        d.cum_nav = d.unit_nav + distributions_ppm;
        d.pnl = eq - (has_pre ? pre_equity : cash_balance()) - flow_since_settle;
        days.push_back(d);
        pre_equity = d.equity;
        has_pre = true;
        flow_since_settle = 0;
        settle_us = now;
        ++day_seq;
        day_realized = 0;
        day_fees = 0;
        day_trades = 0;
        day_turnover = 0;
        for (auto& l : lots) l.today = false;
    }
    static int64_t conv(int64_t v, int64_t fx) { return fx > 0 ? v * fx / kClrPpm : 0; }
    ClearingReport expected_report(const ClrMark* marks, int n, uint8_t env, uint32_t acct) {
        ClearingReport out{};
        out.acct = acct;
        out.env = env;
        const int rows = static_cast<int>(aggs.size()) < kClrMaxNames ? static_cast<int>(aggs.size()) : kClrMaxNames;
        for (int i = 0; i < rows; ++i) {
            ClearingRow& r = out.row[i];
            const Agg& a = aggs[static_cast<size_t>(i)];
            const int64_t fx = rate(a.ccy);
            r.name = a.name;
            r.ccy = a.ccy;
            r.fx_ppm = fx;
            r.realized = a.realized;
            r.realized_settle = a.realized_settle;
            r.fees = a.fees;
            r.commission = a.commission;
            r.stamp = a.stamp;
            r.trades = a.trades;
            r.turnover = a.turnover;
            int64_t mark = 0, settle_mark = 0;
            for (const auto& l : lots) {
                if (l.name != a.name || l.qty <= 0) continue;
                mark = mark_of(a.name, marks, n, l.px, false);
                settle_mark = mark_of(a.name, marks, n, l.settle_px, true);
                if (l.side > 0) {
                    const int64_t before = r.long_qty;
                    r.long_qty += l.qty;
                    r.avg_long = (r.avg_long * before + l.px * l.qty) / (r.long_qty > 0 ? r.long_qty : 1);
                    if (l.today) r.long_today += l.qty;
                    else r.long_yday += l.qty;
                } else {
                    const int64_t before = r.short_qty;
                    r.short_qty += l.qty;
                    r.avg_short = (r.avg_short * before + l.px * l.qty) / (r.short_qty > 0 ? r.short_qty : 1);
                    if (l.today) r.short_today += l.qty;
                    else r.short_yday += l.qty;
                }
                const int64_t close_delta = (l.side > 0 ? (mark - l.px) : (l.px - mark)) * l.qty * l.mult / kClrPxScale;
                const int64_t settle_delta =
                    (l.side > 0 ? (settle_mark - l.settle_px) : (l.settle_px - settle_mark)) * l.qty * l.mult /
                    kClrPxScale;
                r.unrealized += close_delta;
                r.unrealized_settle += settle_delta;
                r.margin += mark * l.qty * l.mult / kClrPxScale * l.margin_ppm / kClrPpm;
                r.market_value += mark * l.qty * l.mult / kClrPxScale;
            }
            r.mark = mark;
            r.settle_mark = settle_mark;
            if (fx <= 0) ++out.fx_missing;
            out.realized += conv(r.realized, fx);
            out.realized_settle += conv(r.realized_settle, fx);
            out.unrealized += conv(r.unrealized, fx);
            out.unrealized_settle += conv(r.unrealized_settle, fx);
            out.fees += conv(r.fees, fx);
            out.margin += conv(r.margin, fx);
            out.market_value += conv(r.market_value, fx);
            out.commission += conv(r.commission, fx);
            out.stamp += conv(r.stamp, fx);
            out.turnover += conv(r.turnover, fx);
        }
        out.rows = rows;
        out.stamp_us = 0;
        out.cash_in = cash_in;
        out.deposits = deposits;
        out.withdrawals = withdrawals;
        out.cash_balance = cash_balance();
        out.cash_flow = out.realized - out.fees;
        out.equity = out.cash_balance + out.cash_flow + out.unrealized;
        out.available = out.equity - out.margin;
        out.equity_settle = out.cash_balance + out.realized_settle - out.fees + out.unrealized_settle;
        out.trades = trade_count;
        out.day_realized = day_realized;
        out.day_fees = day_fees;
        out.day_trades = day_trades;
        out.day_turnover = day_turnover;
        out.day_settled = day_settled;
        out.settle_us = settle_us;
        out.day_seq = day_seq;
        out.pre_equity = has_pre ? pre_equity : out.cash_balance;
        out.today_pnl = out.equity - out.pre_equity - flow_since_settle;
        out.net_flow = deposits - withdrawals + subs - redemptions;
        out.total_pnl = out.equity - cash_in - out.net_flow;
        out.income = income;
        out.expense = expense;
        out.mgmt_fee = mgmt_fee;
        out.custody_fee = custody_fee;
        out.sales_fee = sales_fee;
        out.fin_interest = fin_interest;
        out.shares = shares;
        out.shares_in = shares_in;
        out.shares_out = shares_out;
        out.unit_nav = shares > 0 ? out.equity * kClrNavScale / shares : 0;
        if (out.unit_nav > peak_nav) peak_nav = out.unit_nav;
        out.peak_nav = peak_nav;
        out.drawdown_ppm = peak_nav > 0 && out.unit_nav < peak_nav ? (peak_nav - out.unit_nav) * kClrPpm / peak_nav
                                                                      : 0;
        out.distributions_ppm = distributions_ppm;
        out.cumulative_nav = out.unit_nav + distributions_ppm;
        const int days_n = static_cast<int>(days.size()) < kClrMaxDays ? static_cast<int>(days.size()) : kClrMaxDays;
        out.days = days_n;
        for (int i = 0; i < days_n; ++i) out.day[i] = days[days.size() - static_cast<size_t>(days_n) + static_cast<size_t>(i)];
        const int ring_n = static_cast<int>(moves.size()) < 64 ? static_cast<int>(moves.size()) : 64;
        const int mv = ring_n < 8 ? ring_n : 8;
        out.moves = mv;
        for (int i = 0; i < mv; ++i) out.move[i] = moves[moves.size() - static_cast<size_t>(mv) + static_cast<size_t>(i)];
        last_equity = out.equity;
        last_nav = out.unit_nav;
        has_nav = true;
        return out;
    }
};

void expect_clearing_report(const ClearingReport& got, const ClearingReport& exp, const char* phase) {
    char msg[192];
    auto chk = [&](bool ok, const char* field) {
        if (ok) return;
        std::snprintf(msg, sizeof msg, "clearing %s: %s", phase, field);
        expect(false, msg);
    };
    chk(got.acct == exp.acct, "acct");
    chk(got.env == exp.env, "env");
    chk(got.rows == exp.rows, "rows");
    chk(got.realized == exp.realized, "realized");
    chk(got.unrealized == exp.unrealized, "unrealized");
    chk(got.fees == exp.fees, "fees");
    chk(got.margin == exp.margin, "margin");
    chk(got.market_value == exp.market_value, "market_value");
    chk(got.cash_in == exp.cash_in, "cash_in");
    chk(got.cash_flow == exp.cash_flow, "cash_flow");
    chk(got.equity == exp.equity, "equity");
    chk(got.available == exp.available, "available");
    chk(got.commission == exp.commission, "commission");
    chk(got.stamp == exp.stamp, "stamp");
    chk(got.trades == exp.trades, "trades");
    chk(got.turnover == exp.turnover, "turnover");
    chk(got.day_realized == exp.day_realized, "day_realized");
    chk(got.day_fees == exp.day_fees, "day_fees");
    chk(got.day_trades == exp.day_trades, "day_trades");
    chk(got.day_turnover == exp.day_turnover, "day_turnover");
    chk(got.settle_us == exp.settle_us, "settle_us");
    chk(got.day_seq == exp.day_seq, "day_seq");
    chk(got.deposits == exp.deposits, "deposits");
    chk(got.withdrawals == exp.withdrawals, "withdrawals");
    chk(got.cash_balance == exp.cash_balance, "cash_balance");
    chk(got.realized_settle == exp.realized_settle, "realized_settle");
    chk(got.unrealized_settle == exp.unrealized_settle, "unrealized_settle");
    chk(got.equity_settle == exp.equity_settle, "equity_settle");
    chk(got.pre_equity == exp.pre_equity, "pre_equity");
    chk(got.today_pnl == exp.today_pnl, "today_pnl");
    chk(got.total_pnl == exp.total_pnl, "total_pnl");
    chk(got.day_settled == exp.day_settled, "day_settled");
    chk(got.shares == exp.shares, "shares");
    chk(got.unit_nav == exp.unit_nav, "unit_nav");
    chk(got.peak_nav == exp.peak_nav, "peak_nav");
    chk(got.drawdown_ppm == exp.drawdown_ppm, "drawdown_ppm");
    chk(got.cumulative_nav == exp.cumulative_nav, "cumulative_nav");
    chk(got.distributions_ppm == exp.distributions_ppm, "distributions_ppm");
    chk(got.income == exp.income, "income");
    chk(got.expense == exp.expense, "expense");
    chk(got.mgmt_fee == exp.mgmt_fee, "mgmt_fee");
    chk(got.custody_fee == exp.custody_fee, "custody_fee");
    chk(got.sales_fee == exp.sales_fee, "sales_fee");
    chk(got.fin_interest == exp.fin_interest, "fin_interest");
    chk(got.shares_in == exp.shares_in, "shares_in");
    chk(got.shares_out == exp.shares_out, "shares_out");
    chk(got.net_flow == exp.net_flow, "net_flow");
    chk(got.fx_missing == exp.fx_missing, "fx_missing");
    chk(got.days == exp.days, "days");
    chk(got.moves == exp.moves, "moves");
    // Accounting identities hold on every report.
    chk(got.cash_flow == got.realized - got.fees, "identity cash_flow");
    chk(got.equity == got.cash_balance + got.cash_flow + got.unrealized, "identity equity");
    chk(got.available == got.equity - got.margin, "identity available");
    chk(got.equity_settle == got.cash_balance + got.realized_settle - got.fees + got.unrealized_settle,
        "identity equity_settle");
    chk(got.total_pnl == got.equity - got.cash_in - got.net_flow, "identity total_pnl");
    for (int i = 0; i < exp.rows; ++i) {
        const ClearingRow& a = got.row[i];
        const ClearingRow& b = exp.row[i];
        chk(a.name == b.name, "row.name");
        chk(a.ccy == b.ccy, "row.ccy");
        chk(a.fx_ppm == b.fx_ppm, "row.fx_ppm");
        chk(a.long_qty == b.long_qty, "row.long_qty");
        chk(a.short_qty == b.short_qty, "row.short_qty");
        chk(a.long_today == b.long_today, "row.long_today");
        chk(a.long_yday == b.long_yday, "row.long_yday");
        chk(a.short_today == b.short_today, "row.short_today");
        chk(a.short_yday == b.short_yday, "row.short_yday");
        chk(a.avg_long == b.avg_long, "row.avg_long");
        chk(a.avg_short == b.avg_short, "row.avg_short");
        chk(a.realized == b.realized, "row.realized");
        chk(a.realized_settle == b.realized_settle, "row.realized_settle");
        chk(a.unrealized == b.unrealized, "row.unrealized");
        chk(a.unrealized_settle == b.unrealized_settle, "row.unrealized_settle");
        chk(a.margin == b.margin, "row.margin");
        chk(a.market_value == b.market_value, "row.market_value");
        chk(a.fees == b.fees, "row.fees");
        chk(a.commission == b.commission, "row.commission");
        chk(a.stamp == b.stamp, "row.stamp");
        chk(a.trades == b.trades, "row.trades");
        chk(a.turnover == b.turnover, "row.turnover");
        chk(a.mark == b.mark, "row.mark");
        chk(a.settle_mark == b.settle_mark, "row.settle_mark");
    }
    for (int i = 0; i < exp.days; ++i) {
        const ClrDayStat& a = got.day[i];
        const ClrDayStat& b = exp.day[i];
        chk(a.day_seq == b.day_seq, "day.day_seq");
        chk(a.settle_us == b.settle_us, "day.settle_us");
        chk(a.equity == b.equity, "day.equity");
        chk(a.cash_balance == b.cash_balance, "day.cash_balance");
        chk(a.unit_nav == b.unit_nav, "day.unit_nav");
        chk(a.realized == b.realized, "day.realized");
        chk(a.settled == b.settled, "day.settled");
        chk(a.fees == b.fees, "day.fees");
        chk(a.trades == b.trades, "day.trades");
        chk(a.turnover == b.turnover, "day.turnover");
        chk(a.deposits == b.deposits, "day.deposits");
        chk(a.withdrawals == b.withdrawals, "day.withdrawals");
        chk(a.pnl == b.pnl, "day.pnl");
        chk(a.income == b.income, "day.income");
        chk(a.expense == b.expense, "day.expense");
        chk(a.cum_nav == b.cum_nav, "day.cum_nav");
    }
    for (int i = 0; i < exp.moves; ++i) {
        const ClrCashMove& a = got.move[i];
        const ClrCashMove& b = exp.move[i];
        chk(a.seq == b.seq, "move.seq");
        chk(a.stamp_us == b.stamp_us, "move.stamp_us");
        chk(a.kind == b.kind, "move.kind");
        chk(a.ccy == b.ccy, "move.ccy");
        chk(a.amount == b.amount, "move.amount");
        chk(a.base_amount == b.base_amount, "move.base_amount");
    }
}

void expect_fill_out(const ClrFillOut& got, const ClrFillOut& exp, const char* phase) {
    char msg[160];
    auto chk = [&](bool ok, const char* field) {
        if (ok) return;
        std::snprintf(msg, sizeof msg, "clearing %s: %s", phase, field);
        expect(false, msg);
    };
    chk(got.realized == exp.realized, "fill.realized");
    chk(got.realized_settle == exp.realized_settle, "fill.realized_settle");
    chk(got.fee == exp.fee, "fill.fee");
    chk(got.commission == exp.commission, "fill.commission");
    chk(got.stamp == exp.stamp, "fill.stamp");
    chk(got.open_fee == exp.open_fee, "fill.open_fee");
    chk(got.close_fee == exp.close_fee, "fill.close_fee");
    chk(got.closed_qty == exp.closed_qty, "fill.closed_qty");
    chk(got.closed_today == exp.closed_today, "fill.closed_today");
    chk(got.closed_yday == exp.closed_yday, "fill.closed_yday");
    chk(got.opened_qty == exp.opened_qty, "fill.opened_qty");
}

void expect_cash_move(const ClrCashMove& got, const ClrCashMove& exp, const char* phase) {
    char msg[160];
    auto chk = [&](bool ok, const char* field) {
        if (ok) return;
        std::snprintf(msg, sizeof msg, "clearing %s: %s", phase, field);
        expect(false, msg);
    };
    chk(got.seq == exp.seq, "cash.seq");
    chk(got.stamp_us == exp.stamp_us, "cash.stamp_us");
    chk(got.kind == exp.kind, "cash.kind");
    chk(got.ccy == exp.ccy, "cash.ccy");
    chk(got.amount == exp.amount, "cash.amount");
    chk(got.base_amount == exp.base_amount, "cash.base_amount");
}

void expect_corp_out(const ClrCorpOut& got, const ClrCorpOut& exp, const char* phase) {
    char msg[160];
    auto chk = [&](bool ok, const char* field) {
        if (ok) return;
        std::snprintf(msg, sizeof msg, "clearing %s: %s", phase, field);
        expect(false, msg);
    };
    chk(got.cash == exp.cash, "corp.cash");
    chk(got.tax == exp.tax, "corp.tax");
    chk(got.qty_added == exp.qty_added, "corp.qty_added");
    chk(got.qty_removed == exp.qty_removed, "corp.qty_removed");
    chk(got.applied == exp.applied, "corp.applied");
    chk(got.short_blocked == exp.short_blocked, "corp.short_blocked");
}

// ---------------------------------------------------------------------------
// 11. Clearing task board: bounded model check of the request state machine
//     and pipeline synchronization invariants.
// ---------------------------------------------------------------------------
void check_clear_task_model() {
    using namespace pitlane;
    struct RefSlot {
        uint32_t id{0};
        uint8_t state{kTaskPending};
        uint8_t mode{kTaskModeDaily};
        uint16_t steps{kClearStepsAll};
        int32_t date_from{0};
        int32_t date_to{0};
        uint32_t acct{0};
    };
    ClearTaskBoard<4> board;
    board.reset();
    std::vector<RefSlot> ref;
    uint32_t next_id = 1;
    uint64_t seed = 0x7a5b0a2d5eedull;
    int transitions = 0;
    auto is_terminal = [](uint8_t s) {
        return s == kTaskDone || s == kTaskFailed || s == kTaskCancelled;
    };
    auto ref_find = [&](uint32_t id) -> RefSlot* {
        for (auto& s : ref)
            if (s.id == id) return &s;
        return nullptr;
    };
    for (int iter = 0; iter < 800; ++iter) {
        const int op = static_cast<int>(xorshift(seed) % 9);
        const int64_t now = 1000 + iter;
        if (op <= 1) {
            ClearTaskReq req{};
            req.action = kTaskActionStart;
            req.mode = static_cast<uint8_t>(xorshift(seed) % 4);
            req.steps = static_cast<uint16_t>(xorshift(seed) % 64);
            req.date_from = static_cast<int32_t>(xorshift(seed) % 4) * 20260101;
            req.date_to = static_cast<int32_t>(xorshift(seed) % 3) * 20260102;
            req.acct = static_cast<uint32_t>(xorshift(seed) % 3);
            bool exp_ok = true;
            if (req.mode != kTaskModeRealSub && req.mode != kTaskModeDaily) exp_ok = false;
            if (req.date_from > 0 && req.date_to > 0 && req.date_from > req.date_to) exp_ok = false;
            const uint16_t steps = req.steps == 0 ? kClearStepsAll : req.steps;
            if ((steps & ~kClearStepsAll) != 0) exp_ok = false;
            if (exp_ok && ref.size() >= 4) {
                size_t victim = ref.size();
                for (size_t i = 0; i < ref.size(); ++i) {
                    if (is_terminal(ref[i].state)) {
                        victim = i;
                        break;
                    }
                }
                if (victim == ref.size()) exp_ok = false;
                else ref.erase(ref.begin() + static_cast<std::ptrdiff_t>(victim));
            }
            if (exp_ok) {
                RefSlot ns;
                ns.id = next_id++;
                ns.state = kTaskPending;
                ns.mode = req.mode;
                ns.steps = steps;
                ns.date_from = req.date_from;
                ns.date_to = req.date_to;
                ns.acct = req.acct;
                ref.push_back(ns);
            }
            uint32_t out_id = 0;
            const bool got = board.submit(req, now, &out_id);
            expect(got == exp_ok, "task submit accept");
            if (got) expect(out_id == ref.back().id, "task submit id");
        } else if (op == 2) {
            const uint32_t id = static_cast<uint32_t>(1 + (xorshift(seed) % (next_id + 2)));
            RefSlot* rs = ref_find(id);
            const bool exp = rs && !is_terminal(rs->state);
            const bool got = board.cancel_id(id, now);
            expect(got == exp, "task cancel transition");
            if (got) rs->state = kTaskCancelled;
        } else if (op == 3) {
            const uint32_t id = static_cast<uint32_t>(1 + (xorshift(seed) % (next_id + 2)));
            RefSlot* rs = ref_find(id);
            const bool exp = rs && rs->state == kTaskPending;
            const bool got = board.start(id, now);
            expect(got == exp, "task start transition");
            if (got) rs->state = kTaskRunning;
        } else if (op == 4 || op == 5) {
            const uint32_t id = static_cast<uint32_t>(1 + (xorshift(seed) % (next_id + 2)));
            const int step = static_cast<int>(xorshift(seed) % 7) - 1;
            const uint16_t code = (xorshift(seed) % 3 == 0) ? 1 : 0;
            ClearTaskSlot* slot = board.find(id);
            const bool running = slot && slot->state == kTaskRunning;
            const bool got = op == 4 ? board.complete_step(id, step, code, now)
                                     : board.skip_step(id, step, code, now);
            if (!running) expect(!got, "task step requires running task");
            if (got && slot) {
                const ClearPipelineOut sum = slot->pipeline.summary();
                expect(slot->ok == sum.ok && slot->failed == sum.failed && slot->skipped == sum.skipped &&
                           slot->blocked == sum.blocked && slot->pending == sum.pending &&
                           slot->failed_mask == sum.failed_mask,
                       "task summary synced");
                if (sum.failed > 0 || slot->pipeline.failed()) {
                    expect(slot->state == kTaskFailed, "task failed state");
                    RefSlot* rs = ref_find(id);
                    if (rs) rs->state = kTaskFailed;
                } else if (slot->pipeline.done()) {
                    expect(slot->state == kTaskDone, "task done state");
                    RefSlot* rs = ref_find(id);
                    if (rs) rs->state = kTaskDone;
                } else {
                    expect(slot->state == kTaskRunning, "task running after partial step");
                }
            }
        } else if (op == 6) {
            const uint32_t id = static_cast<uint32_t>(1 + (xorshift(seed) % (next_id + 2)));
            const bool got = board.finalize(id, now, static_cast<uint32_t>(iter), static_cast<uint32_t>(iter / 3),
                                            "final");
            expect(got == (ref_find(id) != nullptr), "task finalize existing");
            if (got) {
                ClearTaskSlot* slot = board.find(id);
                RefSlot* rs = ref_find(id);
                expect(slot && slot->rows == static_cast<uint32_t>(iter) && slot->breaks == static_cast<uint32_t>(iter / 3),
                       "task finalize counters");
                if (slot && rs && rs->state == kTaskRunning) {
                    const ClearPipelineOut sum = slot->pipeline.summary();
                    if (sum.failed > 0 || slot->pipeline.failed()) rs->state = kTaskFailed;
                    else if (slot->pipeline.done()) rs->state = kTaskDone;
                }
            }
        } else if (op == 7) {
            const uint32_t id = static_cast<uint32_t>(1 + (xorshift(seed) % (next_id + 2)));
            const int step = static_cast<int>(xorshift(seed) % 7) - 1;
            const bool got = board.begin_step(id, step, now);
            if (!got) {
                const RefSlot* rs = ref_find(id);
                bool should = false;
                if (rs && rs->state == kTaskRunning && step >= 0 && step < kClearStepCount) {
                    ClearTaskSlot* sl = board.find(id);
                    const uint8_t st = sl->pipeline.state(step);
                    should = sl->pipeline.requested(step) &&
                             (st == kClearStepPending || st == kClearStepFailed || st == kClearStepBlocked);
                }
                expect(!should, "task begin rejected for valid running step");
            } else {
                const ClearTaskSlot* slot = board.find(id);
                expect(slot && slot->state == kTaskRunning && slot->pipeline.state(step) == kClearStepRunning,
                       "task begin sets step running");
            }
        }
        // Slot list, ordering, state, and pipeline invariants.
        expect(board.count() == static_cast<int>(ref.size()), "task count matches model");
        expect(board.next_id() == next_id, "task next_id monotonic");
        for (size_t i = 0; i < ref.size(); ++i) {
            const ClearTaskSlot& s = board.at(static_cast<int>(i));
            expect(s.id == ref[i].id && s.state == ref[i].state, "task slot state matches model");
            expect(s.state <= kTaskCancelled, "task state in domain");
            if (is_terminal(s.state)) expect(s.ended_us >= s.created_us, "task terminal timing");
            if (s.state == kTaskCancelled) expect(s.pipeline.requested() == 0, "task cancelled pipeline cleared");
            if (s.state == kTaskPending) expect(s.pipeline.requested() != 0, "task pending pipeline requested");
            expect(s.pipeline.requested() <= kClearStepsAll, "task pipeline step mask");
        }
        for (uint32_t id = 1; id < next_id; ++id) {
            const bool in_ref = ref_find(id) != nullptr;
            expect((board.find(id) != nullptr) == in_ref, "task find matches model");
        }
        ++transitions;
    }
    std::printf("[formal] clearing task transitions=%d\n", transitions);
}

// ---------------------------------------------------------------------------
// 12. Federated clearing merge: conservation, tagging, error atomicity, and
//     duplicate account-id retention across systems.
// ---------------------------------------------------------------------------
void check_federation_clearing_model() {
    using namespace trading_ops;
    uint64_t seed = 0xfedc1ea2c1eaull;
    std::size_t nkeys = 0;
    const char* const* keys = fed_clear_total_keys(nkeys);
    expect(nkeys > 0 && nkeys <= 64, "federation total key capacity");
    const char* const bad_pages[] = {
        "",
        "not json",
        "[]",
        "{\"code\":1,\"msg\":\"boom\"}",
        "{\"code\":0}",
        "{\"code\":0,\"accounts\":{}}",
        "{\"code\":0,\"accounts\":[{\"id\":\"x\"}",
    };
    int good_pages = 0;
    int bad_pages_n = 0;
    for (int round = 0; round < 80; ++round) {
        std::vector<FedJson> accounts;
        long long stamp = 0;
        FedClearTotals all;
        long long direct_v[64]{};
        bool direct_set[64]{};
        long long direct_recon = 0;
        long long direct_accounts = 0;
        long long direct_stamp = 0;
        const int sysn = 1 + static_cast<int>(xorshift(seed) % 4);
        for (int s = 0; s < sysn; ++s) {
            const std::string sys = "s" + std::to_string(s);
            const std::string sname = "Sys" + std::to_string(s + 1);
            const bool fail = (xorshift(seed) % 5 == 0);
            if (fail) {
                const char* body = bad_pages[xorshift(seed) % (sizeof bad_pages / sizeof bad_pages[0])];
                const size_t old_n = accounts.size();
                const long long old_stamp = stamp;
                FedClearPageMerge pm = fed_clear_merge_page(body, sys, sname, accounts, stamp);
                expect(!pm.ok && !pm.error.empty(), "federation bad page rejected with error");
                expect(accounts.size() == old_n && stamp == old_stamp, "federation bad page atomic");
                FedJson visited;
                std::string err;
                expect(!fed_json_visit_array(body, "accounts", [&](const FedJson&) {}, &visited, &err) &&
                           !err.empty(),
                       "federation visit bad page rejected");
                ++bad_pages_n;
                continue;
            }
            FedJson root;
            root.type = FedJson::kObj;
            fed_json_put(root, "code", fed_json_make_int(0));
            FedJson arr;
            arr.type = FedJson::kArr;
            const int acct_n = 1 + static_cast<int>(xorshift(seed) % 3);
            long long page_v[64]{};
            bool page_set[64]{};
            long long page_recon = 0;
            long long page_stamp = 0;
            int page_accounts = 0;
            for (int a = 0; a < acct_n; ++a) {
                FedJson obj;
                obj.type = FedJson::kObj;
                const std::string id = (round % 2 == 0) ? "default" : ("acct" + std::to_string(a));
                fed_json_put(obj, "id", fed_json_make_str(id));
                for (std::size_t k = 0; k < nkeys; ++k) {
                    if (xorshift(seed) % 6 == 0) continue;
                    const long long val = static_cast<long long>(xorshift(seed) % 20001) - 10000;
                    fed_json_put(obj, keys[k], fed_json_make_int(val));
                    page_set[k] = true;
                    page_v[k] += val;
                }
                const long long rd = static_cast<long long>(xorshift(seed) % 11) - 5;
                fed_json_put(obj, "recon_diff", fed_json_make_int(rd));
                page_recon += rd;
                const long long astamp = static_cast<long long>(xorshift(seed) % 1000000);
                fed_json_put(obj, "stamp_us", fed_json_make_int(astamp));
                if (astamp > page_stamp) page_stamp = astamp;
                FedJson nested;
                nested.type = FedJson::kArr;
                nested.arr.push_back(fed_json_make_str("keep"));
                fed_json_put(obj, "nested", std::move(nested));
                arr.arr.push_back(std::move(obj));
                ++page_accounts;
            }
            if (round % 7 == 0) {
                FedJson scalar;
                scalar.type = FedJson::kStr;
                scalar.text = "skip";
                arr.arr.push_back(std::move(scalar));
            }
            fed_json_put(root, "accounts", std::move(arr));
            const std::string body = fed_json_dump(root);
            const size_t old_n = accounts.size();
            const long long old_stamp = stamp;
            FedClearPageMerge pm = fed_clear_merge_page(body, sys, sname, accounts, stamp);
            expect(pm.ok && pm.error.empty(), "federation good page accepted");
            expect(pm.accounts == page_accounts && accounts.size() == old_n + static_cast<size_t>(page_accounts),
                   "federation page account count");
            expect(stamp == (page_stamp > old_stamp ? page_stamp : old_stamp), "federation page stamp max");
            expect(pm.totals.accounts == page_accounts && pm.totals.recon_diff == page_recon,
                   "federation page rollup counts");
            for (std::size_t k = 0; k < nkeys; ++k) {
                expect(pm.totals.set[k] == page_set[k] && pm.totals.v[k] == page_v[k],
                       "federation page rollup field");
            }
            for (size_t i = old_n; i < accounts.size(); ++i) {
                const FedJson& a = accounts[i];
                const FedJson* orig_id = a.get("id");
                expect(a.type == FedJson::kObj && orig_id && orig_id->type == FedJson::kStr, "tagged id preserved");
                expect(fed_json_text(a.get("_sys")) == sys && fed_json_text(a.get("_sysName")) == sname,
                       "tagged system identity");
                expect(fed_json_text(a.get("_native_id")) == fed_json_text(orig_id), "tagged native id");
                const FedJson* nested = a.get("nested");
                expect(nested && nested->type == FedJson::kArr && nested->arr.size() == 1 &&
                           fed_json_text(&nested->arr[0]) == "keep",
                       "tagged nested field preserved");
                int sys_keys = 0;
                for (const auto& kv : a.obj)
                    if (kv.first == "_sys") ++sys_keys;
                expect(sys_keys == 1, "tagged routing key unique");
            }
            all.merge(pm.totals);
            for (std::size_t k = 0; k < nkeys; ++k) {
                if (!page_set[k]) continue;
                direct_set[k] = true;
                direct_v[k] += page_v[k];
            }
            direct_recon += page_recon;
            direct_accounts += page_accounts;
            direct_stamp = page_stamp > direct_stamp ? page_stamp : direct_stamp;
            ++good_pages;
            // The array visitor visits every object row (including ignored scalars).
            int visited = 0;
            std::string err;
            expect(fed_json_visit_array(body, "accounts",
                                        [&](const FedJson& v) {
                                            if (v.type == FedJson::kObj) ++visited;
                                        },
                                        nullptr, &err),
                   "federation visit good page");
            expect(visited == page_accounts, "federation visit object count");
        }
        expect(all.accounts == direct_accounts && direct_accounts == static_cast<long long>(accounts.size()),
               "federation merge account conservation");
        expect(all.recon_diff == direct_recon, "federation merge recon conservation");
        for (std::size_t k = 0; k < nkeys; ++k) {
            expect(all.set[k] == direct_set[k] && all.v[k] == direct_v[k], "federation merge field conservation");
        }
        expect(stamp == direct_stamp, "federation merge stamp max");
    }
    // Duplicate native account ids from different systems remain distinguishable.
    std::vector<FedJson> dup;
    long long dup_stamp = 0;
    for (int s = 0; s < 2; ++s) {
        FedJson root;
        root.type = FedJson::kObj;
        fed_json_put(root, "code", fed_json_make_int(0));
        FedJson arr;
        arr.type = FedJson::kArr;
        FedJson obj;
        obj.type = FedJson::kObj;
        fed_json_put(obj, "id", fed_json_make_str("default"));
        fed_json_put(obj, "equity", fed_json_make_int(s == 0 ? 100 : 200));
        arr.arr.push_back(std::move(obj));
        fed_json_put(root, "accounts", std::move(arr));
        FedClearPageMerge pm = fed_clear_merge_page(fed_json_dump(root), "node" + std::to_string(s + 1),
                                                    "Node" + std::to_string(s + 1), dup, dup_stamp);
        expect(pm.ok, "federation duplicate-id page");
    }
    expect(dup.size() == 2 && fed_json_text(dup[0].get("_sys")) == "node1" &&
               fed_json_text(dup[1].get("_sys")) == "node2" &&
               fed_json_text(dup[0].get("_native_id")) == "default" &&
               fed_json_text(dup[1].get("_native_id")) == "default" &&
               fed_json_i64(dup[0].get("equity")) == 100 && fed_json_i64(dup[1].get("equity")) == 200,
           "federation duplicate native ids retained");
    std::printf("[formal] federation clearing merge good_pages=%d bad_pages=%d\n", good_pages, bad_pages_n);
}

void check_clearing_model() {
    using namespace pitlane;
    // Phase A: exhaustive bounded action sequences (7^4) on one product.
    const int alphabet = 7;
    int exhaustive_steps = 0;
    for (int code = 0; code < 2401; ++code) {
        ClearingBook book;
        book.reset(1, 0);
        RefClearing ref;
        book.set_cash(1000000);
        ref.set_cash(1000000);
        book.set_shares(1000);
        ref.set_shares(1000);
        const ClrMark report_marks[1]{{1, 103000, 101000}};
        int rem = code;
        for (int step = 0; step < 4; ++step) {
            const int act = rem % alphabet;
            rem /= alphabet;
            const int64_t now = 1000000 + step + 1;
            if (act == 0 || act == 1 || act == 2 || act == 3) {
                ClrFillIn f{};
                f.acct = 1;
                f.name = 1;
                f.ccy = 0;
                if (act == 0) {
                    f.side = 1;
                    f.qty = 3;
                    f.px = 100000;
                    f.mult = 10;
                    f.margin_ppm = 100000;
                    f.fee_ppm = 200;
                } else if (act == 1) {
                    f.side = 2;
                    f.qty = 2;
                    f.px = 101000;
                    f.mult = 10;
                    f.margin_ppm = 100000;
                    f.fee_ppm = 200;
                    f.close_fee_ppm = 100;
                    f.close_today_fee_ppm = 300;
                    f.stamp_ppm = 1000;
                    f.allow_short = true;
                } else if (act == 2) {
                    f.side = 1;
                    f.qty = 1;
                    f.px = 102000;
                    f.mult = 10;
                    f.margin_ppm = 100000;
                    f.fee_ppm = 150;
                    f.min_fee = 500;
                    f.allow_short = true;
                } else {
                    f.side = 2;
                    f.qty = 5;
                    f.px = 99000;
                    f.mult = 10;
                    f.margin_ppm = 100000;
                    f.fee_ppm = 200;
                    f.close_fee_ppm = 100;
                    f.close_today_fee_ppm = 300;
                    f.stamp_ppm = 500;
                    f.allow_short = true;
                }
                const ClrFillOut got = book.apply(f, now);
                const ClrFillOut exp = ref.apply(f, now);
                expect_fill_out(got, exp, "exhaustive");
            } else if (act == 4) {
                const ClrMark sm[1]{{1, 101500, 101800}};
                book.settle(now, sm, 1);
                ref.settle(now, sm, 1);
            } else if (act == 5) {
                const ClrCashMove got = book.deposit(5000, 0, now);
                const ClrCashMove exp = ref.book_cash(kClrDeposit, 5000, 0, now);
                expect_cash_move(got, exp, "exhaustive");
            } else {
                const ClrCashMove got = book.withdraw(2000, 0, now);
                const ClrCashMove exp = ref.book_cash(kClrWithdraw, 2000, 0, now);
                expect_cash_move(got, exp, "exhaustive");
            }
            ClearingReport got{};
            book.report(report_marks, 1, 1, got);
            const ClearingReport exp = ref.expected_report(report_marks, 1, 1, 1);
            expect_clearing_report(got, exp, "exhaustive");
            ++exhaustive_steps;
        }
    }
    std::printf("[formal] clearing exhaustive steps=%d\n", exhaustive_steps);

    // Phase B: randomized full-feature trace with multi-product / multi-currency.
    ClearingBook book;
    book.reset(7, 0);
    RefClearing ref;
    book.set_cash(5000000);
    ref.set_cash(5000000);
    book.set_shares(1000);
    ref.set_shares(1000);
    const int usd = book.ccy_id("USD");
    expect(usd > 0, "clearing USD ccy slot");
    ref.register_ccy(usd);
    book.set_rate(static_cast<uint8_t>(usd), 7200000);
    ref.set_rate(usd, 7200000);
    uint64_t seed = 0xc1ea2f00d5eedull;
    int events = 0;
    std::vector<std::pair<uint32_t, int64_t>> corp_hist;
    for (int iter = 0; iter < 700; ++iter) {
        const int op = static_cast<int>(xorshift(seed) % 100);
        const int64_t now = 2000000 + iter * 1000;
        if (op < 55) {
            ClrFillIn f{};
            f.acct = 7;
            f.name = 1 + static_cast<uint32_t>(xorshift(seed) % 3);
            f.side = static_cast<uint8_t>(1 + (xorshift(seed) % 2));
            f.qty = static_cast<int64_t>(1 + (xorshift(seed) % 10));
            f.px = static_cast<int64_t>(80000 + (xorshift(seed) % 50000));
            const int mv = static_cast<int>(xorshift(seed) % 3);
            f.mult = mv == 0 ? 1 : (mv == 1 ? 10 : 100);
            const int mm = static_cast<int>(xorshift(seed) % 3);
            f.margin_ppm = mm == 0 ? 0 : (mm == 1 ? 100000 : 200000);
            const int fp = static_cast<int>(xorshift(seed) % 3);
            f.fee_ppm = fp == 0 ? 0 : (fp == 1 ? 100 : 300);
            f.close_fee_ppm = (xorshift(seed) % 2) ? -1 : static_cast<int64_t>(50 + (xorshift(seed) % 200));
            f.close_today_fee_ppm = (xorshift(seed) % 3) ? -1 : static_cast<int64_t>(300 + (xorshift(seed) % 200));
            f.stamp_ppm = (xorshift(seed) % 3) ? 0 : 500;
            f.min_fee = (xorshift(seed) % 4) ? 0 : 300;
            f.allow_short = (xorshift(seed) % 3) != 0;
            f.ccy = (xorshift(seed) % 4 == 0) ? static_cast<uint8_t>(usd) : 0;
            const ClrFillOut got = book.apply(f, now);
            const ClrFillOut exp = ref.apply(f, now);
            expect_fill_out(got, exp, "random");
        } else if (op < 67) {
            const uint8_t kind = (xorshift(seed) % 2) ? kClrDeposit : kClrWithdraw;
            const int64_t amt = (xorshift(seed) % 5 == 0) ? static_cast<int64_t>(0 - (xorshift(seed) % 5))
                                                           : static_cast<int64_t>(100 + (xorshift(seed) % 5000));
            const uint8_t ccy = (xorshift(seed) % 4 == 0) ? static_cast<uint8_t>(usd) : 0;
            const ClrCashMove got = ref.book_cash(kind, amt, ccy, now);
            const ClrCashMove real = kind == kClrDeposit ? book.deposit(amt, ccy, now) : book.withdraw(amt, ccy, now);
            expect_cash_move(real, got, "random");
            if (iter == 200) {
                book.set_rate(static_cast<uint8_t>(usd), 0);
                ref.set_rate(usd, 0);
                const ClrCashMove bad = book.deposit(1000, static_cast<uint8_t>(usd), now + 1);
                const ClrCashMove bad_ref = ref.book_cash(kClrDeposit, 1000, static_cast<uint8_t>(usd), now + 1);
                expect_cash_move(bad, bad_ref, "missing fx");
                book.set_rate(static_cast<uint8_t>(usd), 7200000);
                ref.set_rate(usd, 7200000);
            }
        } else if (op < 75) {
            const int64_t amt = static_cast<int64_t>(xorshift(seed) % 500) - 200;
            if (xorshift(seed) % 2) {
                const uint8_t kind = static_cast<uint8_t>(1 + (xorshift(seed) % 4));
                book.accrue_expense(kind, amt, now);
                ref.accrue_expense(kind, amt, now);
            } else {
                book.accrue_interest(amt, now);
                ref.accrue_interest(amt, now);
            }
        } else if (op < 83) {
            const int64_t sh = static_cast<int64_t>(1 + (xorshift(seed) % 100));
            const bool do_sub = (xorshift(seed) % 2) != 0;
            const bool real = do_sub ? book.subscribe(sh, now) : book.redeem(sh, now);
            const bool exp = do_sub ? ref.subscribe(sh, now) : ref.redeem(sh, now);
            expect(real == exp, "clearing subscribe/redeem return");
        } else if (op < 92) {
            ClrCorp c{};
            c.name = 1 + static_cast<uint32_t>(xorshift(seed) % 3);
            if (!corp_hist.empty() && (xorshift(seed) % 4 == 0)) {
                size_t back = 1 + static_cast<size_t>(xorshift(seed) % 8);
                if (back > corp_hist.size()) back = corp_hist.size();
                const auto& h = corp_hist[corp_hist.size() - back];
                c.name = h.first;
                c.event_id = h.second;
            } else {
                c.event_id = ++events;
                corp_hist.push_back({c.name, c.event_id});
            }
            c.kind = static_cast<uint8_t>(1 + (xorshift(seed) % 5));
            c.per10_cash = static_cast<int64_t>(xorshift(seed) % 1000);
            c.per10_stock = static_cast<int64_t>(xorshift(seed) % 20);
            static const int64_t ratios[7][2] = {{1, 1}, {2, 1}, {1, 2}, {3, 2}, {0, 1}, {1, 0}, {5, 1}};
            const int ri = static_cast<int>(xorshift(seed) % 7);
            c.num = ratios[ri][0];
            c.den = ratios[ri][1];
            c.tax_ppm = (xorshift(seed) % 2) ? 100000 : 50000;
            const ClrCorpOut got = book.apply_corp(c, now);
            const ClrCorpOut exp = ref.apply_corp(c, now);
            expect_corp_out(got, exp, "random");
        } else {
            ClrMark marks[3]{};
            int nm = 0;
            const int mask = static_cast<int>(xorshift(seed) % 8);
            for (int i = 0; i < 3; ++i) {
                if (!(mask & (1 << i))) continue;
                marks[nm].name = static_cast<uint32_t>(i + 1);
                const int64_t l = (xorshift(seed) % 6 == 0) ? 0 : static_cast<int64_t>(80000 + (xorshift(seed) % 60000));
                marks[nm].last = l;
                marks[nm].settle = (xorshift(seed) % 3 == 0)
                                       ? 0
                                       : static_cast<int64_t>(80000 + (xorshift(seed) % 60000));
                ++nm;
            }
            book.settle(now, marks, nm);
            ref.settle(now, marks, nm);
        }
        ClrMark rmarks[3]{};
        const int nmask = static_cast<int>(xorshift(seed) % 8);
        int rn = 0;
        for (int i = 0; i < 3; ++i) {
            if (!(nmask & (1 << i)) && iter != 0) continue;
            rmarks[rn].name = static_cast<uint32_t>(i + 1);
            rmarks[rn].last = (xorshift(seed) % 8 == 0) ? 0 : static_cast<int64_t>(80000 + (xorshift(seed) % 60000));
            rmarks[rn].settle = (xorshift(seed) % 3 == 0) ? 0
                                                          : static_cast<int64_t>(80000 + (xorshift(seed) % 60000));
            ++rn;
        }
        ClearingReport got{};
        book.report(rmarks, rn, 1, got);
        const ClearingReport exp = ref.expected_report(rmarks, rn, 1, 7);
        expect_clearing_report(got, exp, "random");
    }
    // Ring and reconcile behaviour after the random trace.
    ClrMark final_marks[3]{{1, 100000, 99000}, {2, 105000, 104000}, {3, 95000, 96000}};
    ClearingReport rep{};
    book.report(final_marks, 3, 1, rep);
    const ClearingReport ref_rep = ref.expected_report(final_marks, 3, 1, 7);
    expect_clearing_report(rep, ref_rep, "post-random");
    ClrTrade tr[200]{};
    const int nt = book.trades_since(0, tr, 200);
    const int exp_ring = static_cast<int>(ref.trades.size()) < 64 ? static_cast<int>(ref.trades.size()) : 64;
    expect(nt == exp_ring, "clearing trades ring count");
    if (nt == exp_ring) {
        const size_t base = ref.trades.size() - static_cast<size_t>(nt);
        for (int i = 0; i < nt; ++i) {
            const ClrTrade& a = tr[i];
            const ClrTrade& b = ref.trades[base + static_cast<size_t>(i)];
            expect(a.seq == b.seq && a.name == b.name && a.side == b.side && a.qty == b.qty && a.px == b.px &&
                       a.fee == b.fee && a.realized == b.realized && a.closed_today == b.closed_today &&
                       a.closed_yday == b.closed_yday,
                   "clearing trades ring entry");
        }
    }
    const int64_t since = book.trade_seq() - 10;
    ClrTrade tail[200]{};
    const int ntail = book.trades_since(since, tail, 200);
    expect(ntail == 10, "clearing trades_since tail");
    if (ntail > 0) expect(tail[0].seq == since + 1 && tail[ntail - 1].seq == book.trade_seq(), "clearing trades seq order");
    ClrCashMove cm[200]{};
    const int ncm = book.cash_moves_since(0, cm, 200);
    const int exp_cm = static_cast<int>(ref.moves.size()) < 64 ? static_cast<int>(ref.moves.size()) : 64;
    expect(ncm == exp_cm, "clearing cash ring count");
    if (ncm > 0 && exp_cm == ncm) {
        const size_t base = ref.moves.size() - static_cast<size_t>(ncm);
        expect(cm[0].seq == ref.moves[base].seq && cm[ncm - 1].seq == ref.moves.back().seq,
               "clearing cash ring sequence");
    }
    // Day ring capacity: 40 settles leave the newest 32 days.
    for (int i = 0; i < 40; ++i) {
        ClrMark sm[3]{{1, 100000 + i * 10, 100000 + i * 10},
                      {2, 105000 + i * 10, 105000 + i * 10},
                      {3, 95000 + i * 10, 95000 + i * 10}};
        book.settle(5000000 + i * 1000000, sm, 3);
        ref.settle(5000000 + i * 1000000, sm, 3);
    }
    ClearingReport dreport{};
    book.report(final_marks, 3, 1, dreport);
    const ClearingReport dref = ref.expected_report(final_marks, 3, 1, 7);
    expect_clearing_report(dreport, dref, "day-ring");
    expect(dreport.days == kClrMaxDays, "clearing day ring capped");
    // Reconcile: matching, differing, PMS-only, and other-account rows.
    Pms<32> pms;
    const int64_t q1 = ref.net_qty(1);
    if (q1 >= 0) {
        expect(pms.seed(7, 1, q1, 0, 0, 0, q1 > 0 ? 100000 : 0, 0), "pms seed name1");
    } else {
        expect(pms.seed(7, 1, 0, 0, -q1, 0, 0, 100000), "pms seed name1 short");
    }
    const int64_t q2 = ref.net_qty(2) + 5;
    if (q2 >= 0) {
        expect(pms.seed(7, 2, q2, 0, 0, 0, q2 > 0 ? 100000 : 0, 0), "pms seed name2");
    } else {
        expect(pms.seed(7, 2, 0, 0, -q2, 0, 0, 100000), "pms seed name2 short");
    }
    expect(pms.seed(7, 99, 7, 0, 0, 0, 90000, 0), "pms seed name99");
    expect(pms.seed(8, 1, 3, 0, 0, 0, 90000, 0), "pms seed other acct");
    ClearingReport recon_rep{};
    book.report(final_marks, 3, 1, recon_rep);
    book.reconcile(pms, 7, recon_rep);
    int exp_diff = 0;
    int exp_rows = 0;
    for (const auto& a : ref.aggs) {
        if (exp_rows >= kClrMaxNames) break;
        const int64_t clr = ref.net_qty(a.name);
        const PmsPos* p = pms.find(7, a.name);
        const int64_t pm = p ? p->long_qty - p->short_qty : 0;
        expect(recon_rep.recon[exp_rows].name == a.name && recon_rep.recon[exp_rows].clr_qty == clr &&
                   recon_rep.recon[exp_rows].pms_qty == pm && recon_rep.recon[exp_rows].diff == clr - pm,
               "clearing reconcile agg row");
        if (clr - pm != 0) ++exp_diff;
        ++exp_rows;
    }
    if (exp_rows < kClrMaxNames && pms.find(7, 99)) {
        expect(recon_rep.recon[exp_rows].name == 99 && recon_rep.recon[exp_rows].clr_qty == 0 &&
                   recon_rep.recon[exp_rows].pms_qty == 7 && recon_rep.recon[exp_rows].diff == -7,
               "clearing reconcile pms-only row");
        ++exp_diff;
        ++exp_rows;
    }
    expect(recon_rep.recon_rows == exp_rows, "clearing reconcile rows");
    expect(recon_rep.recon_diff_rows == exp_diff, "clearing reconcile diff rows");
    // ClearingBoard double buffer round trip.
    ClearingBoard board;
    for (int i = 0; i < 20; ++i) {
        ClearingReport snap = dreport;
        snap.acct = static_cast<uint32_t>(i);
        snap.cash_in = dreport.cash_in + i;
        board.publish(snap);
    }
    ClearingReport snap{};
    expect(board.read(snap), "clearing board read");
    expect(snap.acct == 19 && snap.cash_in == dreport.cash_in + 19 && snap.equity == dreport.equity,
           "clearing board latest snapshot");
    // Seed / rebase / set_shares baseline semantics.
    ClearingBook seeded;
    seeded.reset(9, 0);
    seeded.set_cash(100000);
    ClearingReport sr{};
    seeded.report(nullptr, 0, 0, sr);
    expect(sr.equity == 100000 && sr.pre_equity == 100000 && sr.today_pnl == 0, "clearing opening report");
    seeded.set_shares(1000);
    seeded.seed_lot(5, -1, 2, 150000, 10, 100000, 0, false);
    const ClrMark smarks[1]{{5, 140000, 145000}};
    seeded.report(smarks, 1, 0, sr);
    expect(sr.rows == 1 && sr.row[0].name == 5 && sr.row[0].short_qty == 2 && sr.row[0].short_yday == 2 &&
               sr.row[0].short_today == 0 && sr.row[0].avg_short == 150000 && sr.row[0].unrealized == 20 &&
               sr.row[0].unrealized_settle == 10 && sr.row[0].margin == 28,
           "clearing seeded lot report");
    expect(sr.shares == 1000 && sr.unit_nav == sr.equity * kClrNavScale / 1000, "clearing seeded NAV");
    seeded.rebase_capital(200000, 200000);
    seeded.report(smarks, 1, 0, sr);
    expect(sr.cash_in == 200000 && sr.pre_equity == 200000, "clearing rebase capital");
    // Boundary rejects leave state untouched.
    ClearingBook guarded;
    guarded.reset(3, 0);
    guarded.set_cash(10000);
    ClearingReport g0{};
    guarded.report(nullptr, 0, 0, g0);
    ClrFillIn badf{};
    badf.acct = 3;
    badf.name = 1;
    badf.side = 1;
    badf.qty = 0;
    badf.px = 100000;
    const ClrFillOut bo = guarded.apply(badf, 1);
    expect(bo.fee == 0 && bo.opened_qty == 0 && bo.closed_qty == 0, "clearing reject zero qty fill");
    const ClrCashMove bw = guarded.withdraw(20000, 0, 2);
    expect(bw.seq == 0 && bw.amount == 0, "clearing reject overdraw");
    const ClrCashMove bz = guarded.deposit(0, 0, 3);
    expect(bz.seq == 0, "clearing reject zero deposit");
    ClrCorp badc{};
    badc.name = 1;
    badc.event_id = 1;
    badc.kind = kClrMerge;
    badc.num = 2;
    badc.den = 1;
    expect(!guarded.apply_corp(badc, 4).applied, "clearing reject expanding merge");
    ClearingReport g1{};
    guarded.report(nullptr, 0, 0, g1);
    expect(g0.equity == g1.equity && g0.cash_balance == g1.cash_balance && g1.rows == 0, "clearing rejects leave state");
    std::printf("[formal] clearing random trace ops=700\n");
}

void check_clearing_state_model() {
    using namespace pitlane;
    char path[256];
    std::snprintf(path, sizeof path, "/tmp/pitlane_clr_state_%d.bin", static_cast<int>(::getpid()));
    ::unlink(path);
    ClearingBook book;
    book.reset(4, 1);
    book.set_cash(50000);
    book.set_base_ccy("CNY");
    book.set_shares(50000);
    const ClrMark marks[2]{{1, 35500, 35400}, {2, 900, 905}};
    ClrFillIn f{};
    f.acct = 4;
    f.name = 1;
    f.side = 1;
    f.qty = 3;
    f.px = 35000;
    f.mult = 1000;
    f.margin_ppm = 120000;
    f.fee_ppm = 23;
    f.close_today_fee_ppm = 46;
    (void)book.apply(f, 1000000);
    f.name = 2;
    f.side = 1;
    f.qty = 2;
    f.px = 880;
    f.mult = 100;
    f.margin_ppm = 10000;
    (void)book.apply(f, 2000000);
    (void)book.deposit(1234, 0, 3000000);
    ClrCorp corp{};
    corp.name = 1;
    corp.event_id = 77;
    corp.kind = kClrCashDiv;
    corp.per10_cash = 500;
    (void)book.apply_corp(corp, 4000000);
    ClearingReport warm{};
    book.report(marks, 2, 1, warm);
    book.settle(5000000, marks, 2);
    ClearingReport before{};
    book.report(marks, 2, 1, before);
    ClrTrade trades_before[8]{};
    const int nt_before = book.trades_since(0, trades_before, 8);
    expect(book.save_state(path), "clearing state save");
    ClearingBook loaded;
    loaded.reset(4, 1);
    loaded.set_cash(1);
    expect(loaded.load_state(path, 4, 1), "clearing state load");
    ClearingReport after{};
    loaded.report(marks, 2, 1, after);
    expect(std::memcmp(&before, &after, sizeof before) == 0, "clearing state round trip report");
    ClrTrade trades_after[8]{};
    const int nt_after = loaded.trades_since(0, trades_after, 8);
    expect(nt_after == nt_before && nt_after > 0 &&
               std::memcmp(trades_before, trades_after, static_cast<std::size_t>(nt_before) * sizeof(ClrTrade)) == 0,
           "clearing state round trip trades");
    // A second save rotates the previous good primary to .bak.
    char bak[1200];
    std::snprintf(bak, sizeof bak, "%s.bak", path);
    ::unlink(bak);
    expect(book.save_state(path), "clearing state save second");
    ClearingBook backup;
    backup.reset(4, 1);
    expect(backup.load_state(bak, 4, 1), "clearing state backup load");
    ClearingReport bak_report{};
    backup.report(marks, 2, 1, bak_report);
    expect(std::memcmp(&before, &bak_report, sizeof before) == 0, "clearing state backup round trip report");
    ClearingBook mismatch;
    mismatch.reset(5, 1);
    expect(!mismatch.load_state(path, 5, 1), "clearing state rejects another account");
    std::FILE* fp = std::fopen(path, "r+b");
    expect(fp != nullptr, "clearing state open for corruption");
    if (fp) {
        int byte = 0;
        (void)std::fread(&byte, 1, 1, fp);
        (void)std::fseek(fp, 0, SEEK_SET);
        byte ^= 0x5A;
        (void)std::fwrite(&byte, 1, 1, fp);
        std::fclose(fp);
        ClearingBook bad;
        bad.reset(4, 1);
        expect(!bad.load_state(path, 4, 1), "clearing state rejects corrupt file");
        // The corrupt primary must not poison the backup: recovery from .bak
        // still yields the last good snapshot.
        expect(backup.load_state(bak, 4, 1), "clearing state backup survives corrupt primary");
    }
    ::unlink(path);
    ::unlink(bak);
    std::printf("[formal] clearing state save/load + backup rotate + corrupt reject\n");
}

void check_factor_gate_model() {
    using namespace pitlane;
    // Exhaustive verdict model: enumerate every threshold boundary combination
    // and compare with an independently written reference predicate.
    FactorGateCfg cfg{};
    cfg.min_oos_samples = 10;
    cfg.min_rank_ic_ppm = 200;
    cfg.min_hit_ppm = 520;
    cfg.max_turnover_ppm = 800;
    cfg.min_fold_pass = 3;
    cfg.min_neighbors = 5;
    cfg.max_decay_ppm = 300;
    cfg.min_score_ppm = 100;
    const int64_t ns[3] = {9, 10, 11};
    const int64_t rks[3] = {199, 200, 201};
    const int64_t hits[3] = {519, 520, 521};
    const int64_t tos[3] = {799, 800, 801};
    const int64_t fps[3] = {2, 3, 4};
    const int64_t nbs[3] = {4, 5, 6};
    const int64_t deltas[3] = {299, 300, 301};
    const int64_t scores[3] = {99, 100, 101};
    int combos = 0;
    for (int a = 0; a < 3; ++a) {
        for (int b = 0; b < 3; ++b) {
            for (int c = 0; c < 3; ++c) {
                for (int d = 0; d < 3; ++d) {
                    for (int e = 0; e < 3; ++e) {
                        for (int f = 0; f < 3; ++f) {
                            for (int g = 0; g < 3; ++g) {
                                for (int h = 0; h < 3; ++h) {
                                    FactorGateMetrics m{};
                                    m.oos_n = ns[a];
                                    m.oos_rank_ic_ppm = rks[b];
                                    m.oos_hit_ppm = hits[c];
                                    m.oos_turnover_ppm = tos[d];
                                    m.fold_pass = static_cast<int>(fps[e]);
                                    m.neighbor_pass = static_cast<int>(nbs[f]);
                                    m.is_rank_ic_ppm = rks[b] + deltas[g];
                                    m.oos_score_ppm = scores[h];
                                    m.oos_ic_ppm = 0;
                                    m.fold_n = 4;
                                    m.neighbor_n = 9;
                                    const uint32_t got = gate_verdict(cfg, m);
                                    uint32_t want = 0;
                                    if (m.oos_n < cfg.min_oos_samples) want |= kGateLowSamples;
                                    if (m.oos_rank_ic_ppm < cfg.min_rank_ic_ppm) want |= kGateLowRankIc;
                                    if (m.oos_hit_ppm < cfg.min_hit_ppm) want |= kGateLowHit;
                                    if (m.oos_turnover_ppm > cfg.max_turnover_ppm) want |= kGateHighTurnover;
                                    if (m.fold_pass < cfg.min_fold_pass) want |= kGateFoldUnstable;
                                    if (m.neighbor_pass < cfg.min_neighbors) want |= kGateNeighborWeak;
                                    if (m.is_rank_ic_ppm - m.oos_rank_ic_ppm > cfg.max_decay_ppm) want |= kGateOverfitDecay;
                                    if (m.oos_score_ppm < cfg.min_score_ppm) want |= kGateLowScore;
                                    expect(got == want, "gate verdict model");
                                    expect((got == 0) == (want == 0), "gate verdict pass iff empty");
                                    ++combos;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // Loosening every threshold can never turn a pass into a fail.
    FactorGateCfg loose = cfg;
    loose.min_oos_samples = 0;
    loose.min_rank_ic_ppm = 0;
    loose.min_hit_ppm = 0;
    loose.max_turnover_ppm = 1000000;
    loose.min_fold_pass = 0;
    loose.min_neighbors = 0;
    loose.max_decay_ppm = INT64_MAX / 4;
    loose.min_score_ppm = 0;
    FactorGateMetrics probe{};
    probe.oos_n = 10;
    probe.oos_rank_ic_ppm = 200;
    probe.oos_hit_ppm = 520;
    probe.oos_turnover_ppm = 800;
    probe.fold_pass = 3;
    probe.neighbor_pass = 5;
    probe.is_rank_ic_ppm = 500;
    probe.oos_score_ppm = 100;
    expect(gate_verdict(cfg, probe) == 0 && gate_verdict(loose, probe) == 0, "gate verdict loosening monotonic");
    char rtext[128]{};
    gate_reasons_text(0, rtext, sizeof rtext);
    expect(std::strcmp(rtext, "pass") == 0, "gate reason text pass");
    gate_reasons_text(kGateLowRankIc | kGateFoldUnstable, rtext, sizeof rtext);
    expect(std::strcmp(rtext, "low_rank_ic,fold_unstable") == 0, "gate reason text bits");

    // Tape replay determinism and sign antisymmetry.
    std::vector<Quote> tape(400);
    for (int i = 0; i < 400; ++i) {
        Quote& q = tape[static_cast<std::size_t>(i)];
        q = Quote{};
        q.name = 1;
        q.exch_us = static_cast<int64_t>(i) * 1000;
        q.local_us = q.exch_us;
        const int64_t px = 1000000 + static_cast<int64_t>(i) * static_cast<int64_t>(i) * 10 + i * 100;
        q.bid_px = px - 100;
        q.ask_px = px + 100;
        q.last_px = px;
        q.bid_qty = 100;
        q.ask_qty = 100;
    }
    FactorGateCfg gcfg{};
    gcfg.min_oos_samples = 10;
    gcfg.min_fold_samples = 5;
    gcfg.min_neighbors = 0;
    gcfg.min_fold_pass = 0;
    gcfg.min_rank_ic_ppm = 0;
    gcfg.min_hit_ppm = 0;
    gcfg.max_turnover_ppm = 1000000;
    gcfg.max_decay_ppm = INT64_MAX / 4;
    gcfg.min_score_ppm = 0;
    FactorGateResult r1{}, r2{}, rs{};
    expect(factor_gate(tape.data(), static_cast<int>(tape.size()), 2, 16, 4, 1, 50000, gcfg, r1),
           "gate replay run");
    expect(factor_gate(tape.data(), static_cast<int>(tape.size()), 2, 16, 4, 1, 50000, gcfg, r2),
           "gate replay run twice");
    expect(r1.checksum == r2.checksum && r1.reasons == r2.reasons && r1.pass == r2.pass &&
               r1.oos_rank_ic_ppm == r2.oos_rank_ic_ppm && r1.fold_min_rank_ic_ppm == r2.fold_min_rank_ic_ppm &&
               r1.fold_med_rank_ic_ppm == r2.fold_med_rank_ic_ppm,
           "gate deterministic");
    expect((r1.pass != 0) == (r1.reasons == 0) && r1.fold_n == 4 && r1.train_end == 200, "gate fields");
    expect(factor_gate(tape.data(), static_cast<int>(tape.size()), 2, 16, 4, -1, 50000, gcfg, rs),
           "gate sign flip");
        const int64_t flip_sum = rs.oos_rank_ic_ppm + r1.oos_rank_ic_ppm;
    expect(r1.oos_rank_ic_ppm > 0 && rs.oos_rank_ic_ppm < 0 && flip_sum > -5000 && flip_sum < 5000 &&
               rs.checksum != r1.checksum,
           "gate sign antisymmetry");
    FactorGateResult bad{};
    FactorGateCfg badcfg = gcfg;
    badcfg.folds = 1;
    expect(!factor_gate(tape.data(), static_cast<int>(tape.size()), 2, 16, 4, 1, 50000, badcfg, bad) &&
               bad.reasons == kGateBadInput && bad.pass == 0,
           "gate bad cfg");
    expect(!factor_gate(nullptr, 0, 2, 16, 4, 1, 50000, gcfg, bad) && bad.reasons == kGateBadInput,
           "gate null tape");

    // Release archive: chained append, newest-first load, approve-only rule and
    // fail-closed tamper detection.
    char path[160];
    std::snprintf(path, sizeof path, "/tmp/pitlane_release_formal_%d.tsv", static_cast<int>(::getpid()));
    ::unlink(path);
    trading_release::ReleaseRow row{};
    std::snprintf(row.approver, sizeof row.approver, "alice");
    std::snprintf(row.tape_path, sizeof row.tape_path, "run/data/t.csv");
    row.tape_rows = 400;
    row.tape_fnv = 0x1234;
    row.kind = 2;
    row.window = 16;
    row.horizon = 4;
    row.sign = 1;
    row.gate_pass = 1;
    row.gate_reasons = 0;
    row.threshold_ppm = 50000;
    row.oos_n = 100;
    row.oos_rank_ic_ppm = 100000;
    row.oos_hit_ppm = 550000;
    row.oos_turnover_ppm = 400000;
    row.oos_score_ppm = 20000;
    row.gate_checksum = 0xabc;
    std::snprintf(row.artifact_path, sizeof row.artifact_path, "/tmp/research.conf");
    row.artifact_fnv = 0xdef;
    row.artifact_bytes = 512;
    char err[128]{};
    trading_release::ReleaseRow a1 = row;
    expect(trading_release::release_append(path, a1, err, sizeof err), "release append one");
    expect(a1.id == 1 && a1.prev_hash == 0 && a1.row_hash != 0, "release row one chain");
    trading_release::ReleaseRow a2 = row;
    std::snprintf(a2.approver, sizeof a2.approver, "bob");
    expect(trading_release::release_append(path, a2, err, sizeof err), "release append two");
    expect(a2.id == 2 && a2.prev_hash == a1.row_hash && a2.row_hash != a1.row_hash, "release row two chain");
    trading_release::ReleaseRow recent[4]{};
    int total = 0;
    expect(trading_release::release_load_recent(path, recent, 4, total, err, sizeof err) && total == 2,
           "release load recent");
    expect(recent[0].id == 2 && std::strcmp(recent[0].approver, "bob") == 0 && recent[1].id == 1 &&
               recent[1].prev_hash == 0 && recent[1].row_hash == a1.row_hash,
           "release load order");
    trading_release::ReleaseRow no1 = row;
    no1.gate_pass = 0;
    expect(!trading_release::release_append(path, no1, err, sizeof err), "release rejects unapproved");
    trading_release::ReleaseRow no2 = row;
    no2.gate_reasons = kGateLowRankIc;
    expect(!trading_release::release_append(path, no2, err, sizeof err), "release rejects failed gate");
    trading_release::ReleaseRow no3 = row;
    no3.approver[0] = 0;
    expect(!trading_release::release_append(path, no3, err, sizeof err), "release rejects empty approver");
    // Corrupt one byte: both load and append must fail closed.
    std::FILE* f = std::fopen(path, "r+b");
    expect(f != nullptr, "release open tamper");
    if (f) {
        int byte = 0;
        (void)std::fseek(f, 8, SEEK_SET);
        const std::size_t rbytes = std::fread(&byte, 1, 1, f);
        (void)std::fseek(f, 8, SEEK_SET);
        byte ^= 0x11;
        const std::size_t wbytes = std::fwrite(&byte, 1, 1, f);
        std::fclose(f);
        expect(rbytes == 1 && wbytes == 1, "release tamper bytes");
    }
    trading_release::ReleaseRow badrow = row;
    expect(!trading_release::release_load_recent(path, recent, 4, total, err, sizeof err),
           "release rejects tamper load");
    expect(!trading_release::release_append(path, badrow, err, sizeof err), "release rejects tamper append");
    ::unlink(path);
    std::printf("[formal] factor gate combos=%d replay + release chain\n", combos);
}

}  // namespace

int main() {
    check_rms_exhaustive();
    check_orderbook_model();
    check_fanring_model();
    check_broadcast_model();
    check_life_exhaustive();
    check_oms_model();
    check_factor_model();
    check_backtest_report_model();
    check_config_diff_model();
    check_option_model();
    check_clear_task_model();
    check_federation_clearing_model();
    check_clearing_model();
    check_clearing_state_model();
    check_factor_gate_model();
    if (g_fails != 0) {
        std::fprintf(stderr, "formal verification checks failed: %d\n", g_fails);
        return 1;
    }
    std::printf("formal verification checks ok\n");
    return 0;
}
