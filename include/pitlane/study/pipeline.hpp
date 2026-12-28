#pragma once

#include "pitlane/desk/wire.hpp"
#include "pitlane/study/factor.hpp"
#include "pitlane/study/factor_eval.hpp"
#include "pitlane/util/hint.hpp"

#include <cstdint>

namespace pitlane {

// Research→backtest→paper→live staging around one factor engine.
// Research and Backtest feed forward returns into FactorEval; paper/live skip it.

enum class PipeStage : uint8_t { Research = 1, Backtest = 2, Paper = 3, Live = 4 };

template <int Names = 8, int Depth = 256, int EvalCap = 1024>
class FactorPipeline {
public:
    bool set_stage(PipeStage s) noexcept {
        const uint8_t v = static_cast<uint8_t>(s);
        if (v < 1 || v > 4) return false;
        stage_ = s;
        return true;
    }

    PipeStage stage() const noexcept { return stage_; }

    bool add(const FactorSpec& s) noexcept { return engine_.add(s); }

    PITLANE_HOT PITLANE_INLINE bool on_sample(int64_t px, int64_t stamp_us, int64_t fwd_return) noexcept {
        if (!engine_.on_sample(px, stamp_us)) return false;
        if (stage_ == PipeStage::Research || stage_ == PipeStage::Backtest) {
            FactorValue v{};
            if (engine_.value(0, v) && v.ready) (void)eval_.observe(v.value, fwd_return);
        }
        return true;
    }

    PITLANE_HOT PITLANE_INLINE bool on_quote(int64_t bid_px, int64_t ask_px, int64_t bid_qty, int64_t ask_qty,
                                             int64_t stamp_us) noexcept {
        return engine_.on_quote(bid_px, ask_px, bid_qty, ask_qty, stamp_us);
    }

    int eval_size() const noexcept { return eval_.size(); }

    bool eval(typename FactorEval<EvalCap>::Eval& out) const noexcept { return eval_.result(out); }

    bool signal(int slot, int64_t threshold, SigNote& out, uint32_t name, const char* topic,
                int64_t now_us) noexcept {
        FactorValue v{};
        if (!engine_.value(slot, v) || !v.ready) return false;
        if (abs64(v.value) < threshold) return false;
        out = SigNote{};
        fill_signal(out, name, topic, now_us, v.value);
        return true;
    }

    // Same result as signal() for a fresh, uninitialized or already-cleared
    // SigNote. Avoids clearing 896 bytes twice on the per-tick hot path.
    PITLANE_HOT PITLANE_INLINE bool signal_into(int slot, int64_t threshold, SigNote& out, uint32_t name,
                                                const char* topic, int64_t now_us) noexcept {
        FactorValue v{};
        if (!engine_.value(slot, v) || !v.ready) return false;
        if (abs64(v.value) < threshold) return false;
        fill_signal(out, name, topic, now_us, v.value);
        return true;
    }

    // Value-only probe used for a confirmation reading; avoids building a
    // full 896-byte SigNote when only scale=identity and filled=0 are read.
    PITLANE_HOT PITLANE_INLINE bool signal_value(int slot, int64_t threshold, int64_t& value) noexcept {
        FactorValue v{};
        if (!engine_.value(slot, v) || !v.ready) return false;
        if (abs64(v.value) < threshold) return false;
        value = v.value;
        return true;
    }

private:
    PITLANE_INLINE void fill_signal(SigNote& out, uint32_t name, const char* topic, int64_t now_us,
                                    int64_t value) noexcept {
        out.name = name;
        out.seq = ++seq_;
        out.stamp_us = now_us;
        out.computed_us = now_us;
        out.produced_us = now_us;
        out.value = 0;
        out.scale_ppm = kCorpPpm;
        out.corp_ppm = kCorpPpm;
        out.last = 1;
        out.filled = 0;
        out.pad0 = 0;
        out.n_read = 0;
        sig_copy(out.freq, static_cast<int>(sizeof out.freq), "tick");
        (void)sig_add_reading(out, topic, value, 1000000, 0);
    }
    static int64_t abs64(int64_t v) noexcept { return v == INT64_MIN ? INT64_MAX : (v < 0 ? -v : v); }

    FactorEngine<Names, Depth> engine_{};
    FactorEval<EvalCap> eval_{};
    PipeStage stage_{PipeStage::Research};
    int32_t seq_{0};
};

}  // namespace pitlane
