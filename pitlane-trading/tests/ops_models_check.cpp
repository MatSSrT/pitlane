// Model checks for operator config diff/history helpers and per-process
// resource parsing.

#include "ops/config_history.hpp"
#include "ops/proc_stats.hpp"
#include "ops/data_catalog.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
int g_fails = 0;
void check(bool cond, const char* what) {
    if (cond) return;
    std::fprintf(stderr, "fail: %s\n", what);
    ++g_fails;
}

std::string apply_unified(const std::string& old_text, const char* diff) {
    std::vector<std::string> old_lines;
    trading_ops::conf_split_lines(old_text.data(), static_cast<int>(old_text.size()), old_lines);
    std::vector<std::string> out;
    std::size_t old_pos = 0;
    const char* p = diff;
    while (p && *p) {
        const char* e = std::strchr(p, '\n');
        const std::string line(p, e ? static_cast<std::size_t>(e - p) : std::strlen(p));
        p = e ? e + 1 : p + std::strlen(p);
        if (line.empty()) continue;
        if (line[0] == '@') {
            int os = 0, oc = 0, ns = 0, nc = 0;
            if (std::sscanf(line.c_str(), "@@ -%d,%d +%d,%d @@", &os, &oc, &ns, &nc) == 4 && os > 0) {
                const std::size_t want = static_cast<std::size_t>(os - 1);
                while (old_pos < want && old_pos < old_lines.size()) out.push_back(old_lines[old_pos++]);
            }
        } else if (line[0] == ' ') {
            if (old_pos < old_lines.size()) out.push_back(old_lines[old_pos]);
            ++old_pos;
        } else if (line[0] == '-') {
            ++old_pos;
        } else if (line[0] == '+') {
            out.push_back(line.substr(1));
        }
    }
    while (old_pos < old_lines.size()) out.push_back(old_lines[old_pos++]);
    std::string res;
    for (const auto& l : out) res += l + "\n";
    return res;
}

void test_config_helpers() {
    using namespace trading_ops;
    check(conf_fnv1a("abc", 3) == conf_fnv1a("abc", 3), "fnv deterministic");
    check(conf_fnv1a("abc", 3) != conf_fnv1a("abd", 3), "fnv differs");
    char key[64]{};
    conf_key_encode("app/one:a b", key, sizeof key);
    check(std::strstr(key, "/") == nullptr && std::strstr(key, ":") == nullptr &&
              std::strstr(key, " ") == nullptr && key[0] != 0,
          "safe key encoding");
    char key2[64]{};
    conf_key_encode("console", key2, sizeof key2);
    check(std::strcmp(key2, "console") == 0, "plain key preserved");

    const std::string a = "alpha\nbeta\ngamma\ndelta\n";
    char diff[4096]{};
    auto st = conf_diff(a.data(), static_cast<int>(a.size()), a.data(), static_cast<int>(a.size()), diff, sizeof diff);
    check(!st.changed && st.adds == 0 && st.dels == 0 && diff[0] == 0, "identical diff empty");

    const std::string b = "alpha\nbeta2\nnew\ngamma\ndelta\n";
    st = conf_diff(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), diff, sizeof diff);
    check(st.changed && st.adds == 2 && st.dels == 1, "insert/delete counts");
    check(apply_unified(a, diff) == b, "unified diff applies to new text");
    char small[20]{};
    auto st2 = conf_diff(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), small,
                         sizeof small);
    check(st2.changed && st2.truncated, "small cap marks truncation");
    check(std::strlen(small) < sizeof small, "small cap respected");

    check(conf_diff("x\n", 2, "x", 1, diff, sizeof diff).changed, "trailing newline change detected");

    // Large input falls back to a bounded replace block.
    std::string big_a, big_b;
    for (int i = 0; i < 700; ++i) {
        big_a += "line" + std::to_string(i) + "\n";
        big_b += "other" + std::to_string(i) + "\n";
    }
    st = conf_diff(big_a.data(), static_cast<int>(big_a.size()), big_b.data(), static_cast<int>(big_b.size()), diff,
                   sizeof diff);
    check(st.changed && st.adds == 700 && st.dels == 700 && st.truncated, "large diff bounded");
}

void test_proc_helpers() {
    using namespace trading_ops;
    const char* stat =
        "1234 (pitlane trading) S 1 2 3 4 5 6 7 8 9 10 120 30 0 0 20 0 7 0 100 200 300\n";
    ProcStats ps{};
    proc_parse_stat(stat, static_cast<int>(std::strlen(stat)), ps);
    check(ps.ok && ps.state == 'S' && ps.cpu_ticks == 150 && ps.threads == 7, "proc stat parse");
    ProcStats pm{};
    const char* statm = "1000 256 0 0 0 0 0\n";
    proc_parse_statm(statm, static_cast<int>(std::strlen(statm)), pm);
    check(pm.rss_known && pm.rss_kb > 0, "proc statm rss");
    check(proc_cpu_ppm(0, 1000000, 10, 1100000, 100) == 1000000, "cpu ppm one core");
    check(proc_cpu_ppm(10, 1000000, 5, 2000000, 100) == 0, "cpu ppm backwards zero");
    const ProcStats self = read_proc_stats(::getpid());
    check(self.ok && self.threads >= 1 && self.rss_known && self.rss_kb > 0 && self.fds_known, "self proc stats");
    check(!read_proc_stats(-1).ok, "invalid pid");
}

void test_catalog_option_kinds() {
    using namespace trading_data;
    char kind[48]{};
    char cols[256]{};
    bool ok = false;
    catalog_classify("g.csv", "datetime,symbol,IV,Delta,Gamma,Vega,Theta", kind, sizeof kind, cols, sizeof cols, ok);
    check(ok && std::strcmp(kind, "option-greeks-csv") == 0, "catalog option greeks csv");
    catalog_classify("s.csv", "datetime,maturity,annual_ttm,future_prc,q", kind, sizeof kind, cols, sizeof cols, ok);
    check(ok && std::strcmp(kind, "synthetic-future-csv") == 0, "catalog synthetic future csv");
    catalog_classify("a.csv", "datetime,iv", kind, sizeof kind, cols, sizeof cols, ok);
    check(ok && std::strcmp(kind, "atm-iv-csv") == 0, "catalog atm iv csv");
    catalog_classify("m.csv", "symbol,TRADE_DT,can_buy,margin_rate,can_hold,conver_rate", kind, sizeof kind, cols,
                     sizeof cols, ok);
    check(ok && std::strcmp(kind, "margin-csv") == 0, "catalog margin csv");
}

}  // namespace

int main() {
    test_config_helpers();
    test_proc_helpers();
    test_catalog_option_kinds();
    if (g_fails != 0) {
        std::fprintf(stderr, "ops model checks failed: %d\n", g_fails);
        return 1;
    }
    std::printf("ops model checks ok\n");
    return 0;
}
