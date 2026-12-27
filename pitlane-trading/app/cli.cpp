#include "app/cli.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace trading_app {

void parse_args(int argc, char** argv, Options& out) noexcept {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--full") == 0)
            out.full = true;
        else if (std::strcmp(argv[i], "--serve") == 0)
            out.serve = true;
        else if (std::strcmp(argv[i], "--bench-hot") == 0)
            out.bench = true;
        else if (std::strcmp(argv[i], "--backtest") == 0)
            out.backtest = true;
        else if (std::strcmp(argv[i], "--research") == 0)
            out.research = true;
        else if (std::strcmp(argv[i], "--mp") == 0)
            out.mp = true;
        else if (std::strcmp(argv[i], "--restart") == 0)
            out.restart = true;
        else if (std::strcmp(argv[i], "--reset-desk") == 0)
            out.reset_desk = true;
        else if (std::strcmp(argv[i], "--maker") == 0)
            out.maker = true;
        else if (std::strcmp(argv[i], "--portfolio") == 0) {
            out.portfolio = true;
            out.backtest = true;
        } else if (std::strcmp(argv[i], "--exec-mode") == 0 && i + 1 < argc)
            out.exec_mode = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--exec-bars") == 0 && i + 1 < argc)
            out.exec_bars = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--rebalance-bars") == 0 && i + 1 < argc)
            out.rebalance_bars = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--buckets") == 0 && i + 1 < argc)
            out.buckets = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--rebalance-threshold-ppm") == 0 && i + 1 < argc)
            out.rebalance_threshold_ppm = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--max-spread-ppm") == 0 && i + 1 < argc)
            out.max_spread_ppm = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--min-top-qty") == 0 && i + 1 < argc)
            out.min_top_qty = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--slippage-ppm") == 0 && i + 1 < argc)
            out.slippage_ppm = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--allow-short") == 0 && i + 1 < argc)
            out.allow_short = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--skip-locked") == 0 && i + 1 < argc)
            out.skip_locked = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--data-catalog") == 0 && i + 1 < argc)
            out.data_catalog_dir = argv[++i];
        else if (std::strcmp(argv[i], "--data-dict") == 0)
            out.data_dict = true;
        else if (std::strcmp(argv[i], "--data-preview") == 0 && i + 1 < argc)
            out.data_preview = argv[++i];
        else if (std::strcmp(argv[i], "--data-preview-limit") == 0 && i + 1 < argc)
            out.data_preview_limit = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--data-preview-offset") == 0 && i + 1 < argc)
            out.data_preview_offset = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--data-preview-fields") == 0 && i + 1 < argc)
            out.data_preview_fields = argv[++i];
        else if (std::strcmp(argv[i], "--signal-delay-bars") == 0 && i + 1 < argc)
            out.signal_delay_bars = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--participation-ppm") == 0 && i + 1 < argc)
            out.participation_ppm = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--impact-coeff-ppm") == 0 && i + 1 < argc)
            out.impact_coeff_ppm = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--ref") == 0 && i + 1 < argc)
            out.ref_path = argv[++i];
        else if (std::strcmp(argv[i], "--cross-panel") == 0 && i + 1 < argc)
            out.cross_panel = argv[++i];
        else if (std::strcmp(argv[i], "--cross-groups") == 0 && i + 1 < argc)
            out.cross_groups = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--cross-long-groups") == 0 && i + 1 < argc)
            out.cross_long_groups = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--cross-short-groups") == 0 && i + 1 < argc)
            out.cross_short_groups = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--cross-top-k") == 0 && i + 1 < argc)
            out.cross_top_k = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--cross-preprocess") == 0 && i + 1 < argc)
            out.cross_preprocess = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--cross-fee-ppm") == 0 && i + 1 < argc)
            out.cross_fee_ppm = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--cross-winsor-k") == 0 && i + 1 < argc)
            out.cross_winsor_k = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--config-diff") == 0 && i + 2 < argc) {
            out.config_diff_a = argv[++i];
            out.config_diff_b = argv[++i];
        } else if (std::strcmp(argv[i], "--proc-stats") == 0 && i + 1 < argc)
            out.proc_stats = argv[++i];
        else if (std::strcmp(argv[i], "--option-calc") == 0)
            out.option_calc = true;
        else if (std::strcmp(argv[i], "--opt-type") == 0 && i + 1 < argc)
            out.opt_type = argv[++i][0];
        else if (std::strcmp(argv[i], "--opt-spot") == 0 && i + 1 < argc)
            out.opt_spot = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-strike") == 0 && i + 1 < argc)
            out.opt_strike = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-days") == 0 && i + 1 < argc)
            out.opt_days = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-rate-pct") == 0 && i + 1 < argc)
            out.opt_rate_pct = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-carry-pct") == 0 && i + 1 < argc)
            out.opt_carry_pct = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-vol-pct") == 0 && i + 1 < argc)
            out.opt_vol_pct = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-price") == 0 && i + 1 < argc)
            out.opt_price = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-call-px") == 0 && i + 1 < argc)
            out.opt_call_px = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-put-px") == 0 && i + 1 < argc)
            out.opt_put_px = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--opt-style") == 0 && i + 1 < argc)
            out.opt_style = argv[++i][0];
        else if (std::strcmp(argv[i], "--opt-steps") == 0 && i + 1 < argc)
            out.opt_steps = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--bar-indicators") == 0 && i + 1 < argc)
            out.bar_indicators = argv[++i];
        else if (std::strcmp(argv[i], "--bar-window") == 0 && i + 1 < argc)
            out.bar_window = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--bar-alpha") == 0 && i + 1 < argc)
            out.bar_alpha = std::strtod(argv[++i], nullptr);
        else if (std::strcmp(argv[i], "--bar-periods") == 0 && i + 1 < argc)
            out.bar_periods = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--bar-horizons") == 0 && i + 1 < argc)
            out.bar_horizons = argv[++i];
        else if (std::strcmp(argv[i], "--bar-symbol") == 0 && i + 1 < argc)
            out.bar_symbol = argv[++i];
        else if (std::strcmp(argv[i], "--bar-max-symbols") == 0 && i + 1 < argc)
            out.bar_max_symbols = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--maker-qty") == 0 && i + 1 < argc)
            out.maker_qty = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--maker-join") == 0 && i + 1 < argc)
            out.maker_join = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--maker-min-edge") == 0 && i + 1 < argc)
            out.maker_min_edge = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--maker-adverse") == 0 && i + 1 < argc)
            out.maker_adverse = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--maker-max-ahead-ppm") == 0 && i + 1 < argc)
            out.maker_max_ahead_ppm = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--maker-max-net") == 0 && i + 1 < argc)
            out.maker_max_net = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--maker-cooldown-us") == 0 && i + 1 < argc)
            out.maker_cooldown_us = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--mbo-feed") == 0 && i + 1 < argc)
            out.mbo_feed = argv[++i];
        else if (std::strcmp(argv[i], "--mbo-feed-alt") == 0 && i + 1 < argc)
            out.mbo_feed_alt = argv[++i];
        else if (std::strcmp(argv[i], "--mbo-snapshot") == 0 && i + 1 < argc)
            out.mbo_snapshot = argv[++i];
        else if (std::strcmp(argv[i], "--mbo-venue") == 0 && i + 1 < argc)
            out.mbo_venue = static_cast<uint16_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--mbo-tick") == 0 && i + 1 < argc)
            out.mbo_tick = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--mbo-slots") == 0 && i + 1 < argc)
            out.mbo_slots = static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--role") == 0 && i + 1 < argc)
            out.role = argv[++i];
        else if (std::strcmp(argv[i], "--seat") == 0 && i + 1 < argc)
            out.role_seat = static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--acct") == 0 && i + 1 < argc)
            out.role_acct = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--qty") == 0 && i + 1 < argc)
            out.role_qty = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--gw-id") == 0 && i + 1 < argc)
            out.role_gw = argv[++i];
        else if (std::strcmp(argv[i], "--adapter-conf") == 0 && i + 1 < argc)
            out.role_adapter_conf = argv[++i];
        else if (std::strcmp(argv[i], "--gw-seq") == 0 && i + 1 < argc)
            out.role_cmd_seq = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--cluster") == 0 && i + 1 < argc)
            out.cluster_conf = argv[++i];
        else if (std::strcmp(argv[i], "--md-export") == 0 && i + 1 < argc)
            out.md_export_src = argv[++i];
        else if (std::strcmp(argv[i], "--convert") == 0 && i + 1 < argc)
            out.convert_src = argv[++i];
        else if (std::strcmp(argv[i], "--format") == 0 && i + 1 < argc)
            out.format = argv[++i];
        else if (std::strcmp(argv[i], "--fee-ppm") == 0 && i + 1 < argc)
            out.fee_ppm = std::strtoll(argv[++i], nullptr, 10);
        else if (std::strcmp(argv[i], "--tape") == 0 && i + 1 < argc)
            out.tape_path = argv[++i];
        else if (std::strcmp(argv[i], "--record") == 0 && i + 1 < argc)
            out.record_path = argv[++i];
        else if (std::strcmp(argv[i], "--record-block") == 0 && i + 1 < argc)
            out.record_block_path = argv[++i];
        else if (std::strcmp(argv[i], "--record-mbo") == 0 && i + 1 < argc)
            out.record_mbo_path = argv[++i];
        else if (std::strcmp(argv[i], "--study") == 0 && i + 1 < argc)
            out.study_path = argv[++i];
        else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc)
            out.out_path = argv[++i];
        else if (std::strcmp(argv[i], "--name") == 0 && i + 1 < argc)
            out.name_filter = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--web") == 0 && i + 1 < argc)
            out.web_port = static_cast<uint16_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--web-root") == 0 && i + 1 < argc)
            out.web_root = argv[++i];
        else if (std::strcmp(argv[i], "--ops-conf") == 0 && i + 1 < argc)
            out.ops_conf = argv[++i];
        else if (std::strcmp(argv[i], "--web-bind") == 0 && i + 1 < argc)
            out.web_bind = argv[++i];
        else
            out.conf_path = argv[i];
    }
}

void print_usage() noexcept {
    std::fprintf(stderr,
                 "usage: pitlane_trading is the pitlane application (console + CLI)\n"
                 "  CLI research/backtest: --research|--backtest [--tape FILE] [--study FILE] [--out FILE] [--name N] "
                 "[--fee-ppm N] [--maker] conf/paper.conf\n"
                 "  maker knobs: --maker-qty N --maker-join N --maker-min-edge N --maker-adverse N "
                 "--maker-max-ahead-ppm N --maker-max-net N --maker-cooldown-us N\n"
                 "  portfolio backtest: --portfolio [--exec-mode 0..3] [--exec-bars N] [--rebalance-bars N] "
                 "[--buckets N] [--rebalance-threshold-ppm N] [--max-spread-ppm N] [--min-top-qty N] "
                 "[--slippage-ppm N] [--allow-short 0|1] [--skip-locked 0|1]\n"
                 "  data catalog: --data-catalog DIR\n"
                 "  data preview: --data-preview PATH [--data-preview-limit N] [--data-preview-offset N] [--data-preview-fields a,b]\n"
                 "  data dictionary: --data-dict\n"
                 "  portfolio risk: --signal-delay-bars N --participation-ppm N --impact-coeff-ppm N --ref FILE\n"
                 "  cross-section: --cross-panel PANEL [--cross-groups N] [--cross-long-groups N] [--cross-short-groups N] "
                 "[--cross-top-k N] [--cross-preprocess MASK] [--cross-fee-ppm N] [--cross-winsor-k N]\n"
                 "  config diff: --config-diff OLD NEW\n"
                 "  process stats: --proc-stats PID|self\n"
                 "  option calc: --option-calc --opt-type C|P --opt-spot S --opt-strike K --opt-days D "
                 "[--opt-rate-pct R] [--opt-carry-pct Q] [--opt-vol-pct V | --opt-price P] "
                 "[--opt-style E|A] [--opt-steps N] [--opt-call-px C --opt-put-px P]\n"
                 "  bar indicators: --bar-indicators PATH [--bar-window N] [--bar-alpha A] [--bar-periods N] "
                 "[--bar-horizons 5,10,20,60,120] [--bar-symbol SYM] [--bar-max-symbols N]\n"
                 "  access layer: --mbo-feed TAPE|UNIX_SOCKET|udp://GROUP:PORT "
                 "[--mbo-feed-alt UNIX_SOCKET|udp://GROUP:PORT] "
                 "--mbo-snapshot FILE --mbo-venue N --mbo-tick N --mbo-slots N\n"
                 "  CLI export/record: --md-export DIR|FILE --out PATH [--format csv|parquet]  |  "
                 "--convert SRC --out DST [--name N]\n"
                 "  tape formats: .parquet/.csv quote interchange, .plt block, .mbo depth; "
                 "--record|--record-block|--record-mbo FILE\n"
                 "  console host: --full|--serve|--backtest --web PORT [--ops-conf FILE] conf.conf\n"
                 "  multi-process: --mp [--restart] [--reset-desk] [--web PORT] conf.conf\n"
                 "  one role: --role md|engine|td|strat|signal|collector|collector-host [--cluster FILE] conf.conf\n"
                 "  strategy process: --role strat --seat N [--name NAME] [--acct N] [--qty QTY] conf.conf\n"
                 "Factor research/backtest/seat share FactorStrategy; --maker uses queue_policy.\n"
                 "FullFlow is the OMS/console host (VenueHub feeds SOR).\n"
                 "live confs name adapter = <name>; settings load from conf/adapters/<name>.conf "
                 "(or adapter_conf = FILE)\n");
}

}  // namespace trading_app
