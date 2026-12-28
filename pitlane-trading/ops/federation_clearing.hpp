#pragma once

// Multi-system clearing coordination helpers.
//
// The console backend keeps each trading system's clearing book authoritative.
// When a console host coordinates several systems, it fans clearing actions
// out to every configured system and merges the returned JSON so one page can
// run snapshots, settle, drive tasks, and inspect reports across systems while
// still exposing each system's own success/failure status. This header holds
// the dependency-free JSON tree parser, serializer, and merge helpers used for
// that aggregation (the console server has no JSON library).

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "ops/federation.hpp"

namespace trading_ops {

struct FedJson {
    enum Type : uint8_t { kNull, kBool, kNum, kStr, kArr, kObj };
    Type type{kNull};
    bool boolean{false};
    bool integer{false};
    long long i64{0};
    double num{0.0};
    std::string text;  // string value, or the original token for numbers
    std::vector<FedJson> arr;
    std::vector<std::pair<std::string, FedJson>> obj;

    const FedJson* get(const char* key) const noexcept {
        if (type != kObj || !key) return nullptr;
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
    bool is_num() const noexcept { return type == kNum; }
    bool is_str() const noexcept { return type == kStr; }
    bool is_arr() const noexcept { return type == kArr; }
    bool is_obj() const noexcept { return type == kObj; }
};

inline long long fed_json_i64(const FedJson* v, long long def = 0) noexcept {
    if (!v || v->type != FedJson::kNum) return def;
    return v->i64;
}

inline std::string fed_json_text(const FedJson* v) {
    if (!v) return "";
    if (v->type == FedJson::kStr) return v->text;
    if (v->type == FedJson::kNum) return v->text;
    return "";
}

inline FedJson fed_json_make_str(const std::string& s) {
    FedJson v;
    v.type = FedJson::kStr;
    v.text = s;
    return v;
}

inline FedJson fed_json_make_int(long long n) {
    FedJson v;
    v.type = FedJson::kNum;
    v.integer = true;
    v.i64 = n;
    v.num = static_cast<double>(n);
    v.text = std::to_string(n);
    return v;
}

inline void fed_json_put(FedJson& obj, const char* key, FedJson value) {
    if (obj.type != FedJson::kObj || !key) return;
    for (auto& kv : obj.obj) {
        if (kv.first == key) {
            kv.second = std::move(value);
            return;
        }
    }
    obj.obj.emplace_back(key, std::move(value));
}

namespace fed_json_detail {

struct Parser {
    const std::string& s;
    std::size_t p{0};
    int depth{0};

    void ws() noexcept {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) ++p;
    }
    bool literal(const char* lit) noexcept {
        const std::size_t n = std::strlen(lit);
        if (s.compare(p, n, lit) != 0) return false;
        p += n;
        return true;
    }
    static void utf8_append(std::string& out, unsigned cp) {
        if (cp <= 0x7f) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7ff) {
            out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else if (cp <= 0xffff) {
            out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        }
    }
    bool hex4(unsigned& out) noexcept {
        if (p + 4 > s.size()) return false;
        unsigned v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s[p++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
            else return false;
        }
        out = v;
        return true;
    }
    bool parse_str(std::string& out) {
        if (p >= s.size() || s[p] != '"') return false;
        ++p;
        while (p < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[p++]);
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (p >= s.size()) return false;
            const char e = s[p++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    unsigned cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xd800 && cp <= 0xdbff && p + 1 < s.size() && s[p] == '\\' && s[p + 1] == 'u') {
                        p += 2;
                        unsigned lo = 0;
                        if (!hex4(lo) || lo < 0xdc00 || lo > 0xdfff) return false;
                        cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                    }
                    utf8_append(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool parse_value(FedJson& out) {
        if (++depth > 96) return false;
        ws();
        if (p >= s.size()) return false;
        const char c = s[p];
        bool ok = false;
        if (c == '{') {
            out.type = FedJson::kObj;
            ++p;
            ws();
            if (p < s.size() && s[p] == '}') {
                ++p;
                ok = true;
            } else {
                for (;;) {
                    ws();
                    std::string key;
                    if (!parse_str(key)) return false;
                    ws();
                    if (p >= s.size() || s[p] != ':') return false;
                    ++p;
                    FedJson val;
                    if (!parse_value(val)) return false;
                    out.obj.emplace_back(std::move(key), std::move(val));
                    ws();
                    if (p < s.size() && s[p] == ',') {
                        ++p;
                        continue;
                    }
                    if (p < s.size() && s[p] == '}') {
                        ++p;
                        ok = true;
                        break;
                    }
                    return false;
                }
            }
            --depth;
            return ok;
        }
        if (c == '[') {
            out.type = FedJson::kArr;
            ++p;
            ws();
            if (p < s.size() && s[p] == ']') {
                ++p;
                --depth;
                return true;
            }
            for (;;) {
                FedJson val;
                if (!parse_value(val)) return false;
                out.arr.push_back(std::move(val));
                ws();
                if (p < s.size() && s[p] == ',') {
                    ++p;
                    continue;
                }
                if (p < s.size() && s[p] == ']') {
                    ++p;
                    break;
                }
                return false;
            }
            --depth;
            return true;
        }
        if (c == '"') {
            out.type = FedJson::kStr;
            ok = parse_str(out.text);
            --depth;
            return ok;
        }
        if (c == 't') {
            if (!literal("true")) return false;
            out.type = FedJson::kBool;
            out.boolean = true;
            --depth;
            return true;
        }
        if (c == 'f') {
            if (!literal("false")) return false;
            out.type = FedJson::kBool;
            out.boolean = false;
            --depth;
            return true;
        }
        if (c == 'n') {
            if (!literal("null")) return false;
            out.type = FedJson::kNull;
            --depth;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const std::size_t start = p;
            bool is_int = true;
            if (s[p] == '-') ++p;
            while (p < s.size() && s[p] >= '0' && s[p] <= '9') ++p;
            if (p < s.size() && s[p] == '.') {
                is_int = false;
                ++p;
                while (p < s.size() && s[p] >= '0' && s[p] <= '9') ++p;
            }
            if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
                is_int = false;
                ++p;
                if (p < s.size() && (s[p] == '+' || s[p] == '-')) ++p;
                while (p < s.size() && s[p] >= '0' && s[p] <= '9') ++p;
            }
            if (p == start) return false;
            out.type = FedJson::kNum;
            out.text = s.substr(start, p - start);
            out.integer = is_int;
            out.i64 = is_int ? std::strtoll(out.text.c_str(), nullptr, 10) : 0;
            out.num = std::strtod(out.text.c_str(), nullptr);
            --depth;
            return true;
        }
        return false;
    }
};

inline void write_value(const FedJson& v, std::string& out) {
    switch (v.type) {
        case FedJson::kNull: out += "null"; break;
        case FedJson::kBool: out += v.boolean ? "true" : "false"; break;
        case FedJson::kNum: out += v.text.empty() ? "0" : v.text; break;
        case FedJson::kStr:
            out.push_back('"');
            out += fed_json_escape(v.text);
            out.push_back('"');
            break;
        case FedJson::kArr:
            out.push_back('[');
            for (std::size_t i = 0; i < v.arr.size(); ++i) {
                if (i) out.push_back(',');
                write_value(v.arr[i], out);
            }
            out.push_back(']');
            break;
        case FedJson::kObj:
            out.push_back('{');
            for (std::size_t i = 0; i < v.obj.size(); ++i) {
                if (i) out.push_back(',');
                out.push_back('"');
                out += fed_json_escape(v.obj[i].first);
                out += "\":";
                write_value(v.obj[i].second, out);
            }
            out.push_back('}');
            break;
    }
}

}  // namespace fed_json_detail

inline bool fed_json_parse(const std::string& body, FedJson& out) {
    fed_json_detail::Parser ps{body};
    ps.ws();
    if (!ps.parse_value(out)) return false;
    ps.ws();
    return ps.p == body.size();
}

inline std::string fed_json_dump(const FedJson& v) {
    std::string out;
    fed_json_detail::write_value(v, out);
    return out;
}

inline void fed_json_append_dump(std::string& out, const FedJson& v) {
    fed_json_detail::write_value(v, out);
}

// Numeric account fields summed across the merged clearing snapshot and in
// each system's own rollup. Keep this list in sync with the renderer.
inline const char* const* fed_clear_total_keys(std::size_t& n) noexcept {
    static const char* const keys[] = {
        "cash_in",       "deposits",      "withdrawals",  "cash_balance",   "cash_flow",
        "equity",        "equity_settle", "available",    "realized",       "unrealized",
        "realized_settle", "unrealized_settle", "today_pnl", "total_pnl",  "fees",
        "commission",    "stamp",         "margin",       "market_value",   "trades",
        "turnover",      "day_realized",  "day_fees",     "day_trades",     "day_turnover",
        "income",        "expense",       "net_flow",     "shares",         "shares_in",
        "shares_out",    "mgmt_fee",      "custody_fee",  "sales_fee",      "fin_interest",
    };
    n = sizeof keys / sizeof keys[0];
    return keys;
}

struct FedClearTotals {
    bool set[64]{};
    long long v[64]{};
    long long accounts{0};
    long long failed{0};
    long long recon_diff{0};

    void add_account(const FedJson& a) {
        ++accounts;
        const FedJson* rd = a.get("recon_diff");
        if (rd && rd->type == FedJson::kNum) recon_diff += rd->i64;
        std::size_t n = 0;
        const char* const* keys = fed_clear_total_keys(n);
        for (std::size_t i = 0; i < n && i < 64; ++i) {
            const FedJson* x = a.get(keys[i]);
            if (!x || x->type != FedJson::kNum) continue;
            set[i] = true;
            v[i] += x->i64;
        }
    }

    void merge(const FedClearTotals& o) {
        accounts += o.accounts;
        recon_diff += o.recon_diff;
        std::size_t n = 0;
        const char* const* keys = fed_clear_total_keys(n);
        (void)keys;
        for (std::size_t i = 0; i < 64 && i < n; ++i) {
            if (!o.set[i]) continue;
            set[i] = true;
            v[i] += o.v[i];
        }
    }

    void write(std::string& out) const {
        out += "{";
        out += "\"accounts\":" + std::to_string(accounts);
        std::size_t n = 0;
        const char* const* keys = fed_clear_total_keys(n);
        for (std::size_t i = 0; i < n && i < 64; ++i) {
            if (!set[i]) continue;
            out += ",\"";
            out += keys[i];
            out += "\":";
            out += std::to_string(v[i]);
        }
        out += ",\"recon_diff\":" + std::to_string(recon_diff);
        out += "}";
    }
};

// Adds routing identity fields to a clearing row copied from one system.
// `_native_id` keeps the original account id while `_sys` tells the console
// which system owns it; the original fields stay untouched for API clients.
inline void fed_clear_tag_account(FedJson& row, const std::string& sys, const std::string& sys_name) {
    if (row.type != FedJson::kObj) return;
    FedJson native = row.get("id") ? *row.get("id") : fed_json_make_str("");
    fed_json_put(row, "_sys", fed_json_make_str(sys));
    fed_json_put(row, "_sysName", fed_json_make_str(sys_name));
    fed_json_put(row, "_native_id", std::move(native));
}

struct FedClearPageMerge {
    bool ok{false};
    int accounts{0};
    std::string error;
    FedClearTotals totals;
};

// Parses one system's clearing page and stages the tagged account rows. The
// caller's vectors are only mutated when the page is valid, so an offline or
// malformed remote can never leave a half-merged account list.
inline FedClearPageMerge fed_clear_merge_page(const std::string& body, const std::string& sys,
                                              const std::string& sys_name, std::vector<FedJson>& accounts,
                                              long long& stamp_us) {
    FedClearPageMerge res;
    FedJson root;
    if (!fed_json_parse(body, root) || root.type != FedJson::kObj) {
        res.error = "invalid JSON response";
        return res;
    }
    const FedJson* code = root.get("code");
    if (code && code->type == FedJson::kNum && code->i64 != 0) {
        const FedJson* msg = root.get("msg");
        res.error = msg && msg->type == FedJson::kStr ? msg->text : ("error code " + code->text);
        return res;
    }
    const FedJson* arr = root.get("accounts");
    if (!arr || arr->type != FedJson::kArr) {
        res.error = "missing accounts";
        return res;
    }
    std::vector<FedJson> staged;
    staged.reserve(arr->arr.size());
    long long local_stamp = stamp_us;
    FedClearTotals totals;
    for (const auto& a0 : arr->arr) {
        if (a0.type != FedJson::kObj) continue;
        totals.add_account(a0);
        if (const auto* st = a0.get("stamp_us")) {
            if (st->type == FedJson::kNum && st->i64 > local_stamp) local_stamp = st->i64;
        }
        FedJson a = a0;
        fed_clear_tag_account(a, sys, sys_name);
        staged.push_back(std::move(a));
    }
    res.accounts = static_cast<int>(staged.size());
    accounts.insert(accounts.end(), std::make_move_iterator(staged.begin()),
                    std::make_move_iterator(staged.end()));
    stamp_us = local_stamp;
    res.totals = totals;
    res.ok = true;
    return res;
}

// Extracts the objects of a top-level array field (e.g. "accounts", "tasks").
// Calls `fn(FedJson&)` for each row. Returns false on malformed or failed JSON.
template <typename Fn>
inline bool fed_json_visit_array(const std::string& body, const char* field, Fn&& fn, FedJson* root_out = nullptr,
                                 std::string* error = nullptr) {
    FedJson root;
    if (!fed_json_parse(body, root) || root.type != FedJson::kObj) {
        if (error) *error = "invalid JSON response";
        return false;
    }
    const FedJson* code = root.get("code");
    if (code && code->type == FedJson::kNum && code->i64 != 0) {
        if (error) {
            const FedJson* msg = root.get("msg");
            *error = msg && msg->type == FedJson::kStr ? msg->text : ("error code " + code->text);
        }
        return false;
    }
    const FedJson* arr = root.get(field);
    if (!arr || arr->type != FedJson::kArr) {
        if (error) *error = std::string("missing ") + field;
        return false;
    }
    for (const auto& item : arr->arr) {
        FedJson copy = item;
        fn(copy);
    }
    if (root_out) *root_out = std::move(root);
    return true;
}

}  // namespace trading_ops
