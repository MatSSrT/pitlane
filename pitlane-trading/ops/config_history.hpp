// Configuration history helpers: deterministic line diff for operator config
// preview/rollback and safe snapshot key derivation. Cold path only.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace trading_ops {

struct DiffStats {
    int adds{0};
    int dels{0};
    bool changed{false};
    bool truncated{false};
};

inline uint32_t conf_fnv1a(const char* p, int n) noexcept {
    uint32_t h = 2166136261u;
    if (!p) return h;
    for (int i = 0; i < n; ++i) {
        h ^= static_cast<unsigned char>(p[i]);
        h *= 16777619u;
    }
    return h;
}

// Encodes a process name for use as one snapshot directory component.
inline void conf_key_encode(const char* name, char* out, int cap) noexcept {
    if (!out || cap <= 0) return;
    int o = 0;
    const auto put = [&](char c) {
        if (o + 1 < cap) out[o++] = c;
    };
    for (const char* p = name ? name : ""; p && *p && o + 4 < cap; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                          c == '_' || c == '-' || c == '.';
        if (safe) {
            put(static_cast<char>(c));
        } else {
            static const char hex[] = "0123456789abcdef";
            put('_');
            put(hex[(c >> 4) & 15]);
            put(hex[c & 15]);
        }
    }
    out[o] = 0;
    if (o == 0 && cap > 1) std::snprintf(out, static_cast<std::size_t>(cap), "app");
}

inline void conf_split_lines(const char* text, int len, std::vector<std::string>& out) noexcept {
    out.clear();
    if (!text || len <= 0) return;
    int start = 0;
    for (int i = 0; i < len; ++i) {
        if (text[i] == '\n') {
            int e = i;
            if (e > start && text[e - 1] == '\r') --e;
            out.emplace_back(text + start, static_cast<std::size_t>(e - start));
            start = i + 1;
        }
    }
    if (start < len) {
        int e = len;
        if (e > start && text[e - 1] == '\r') --e;
        out.emplace_back(text + start, static_cast<std::size_t>(e - start));
    }
}

// Builds a bounded unified-style line diff and returns add/delete counts.
// Identical byte content is reported changed=false. For very large files the
// middle is emitted as a replace block so output stays bounded and line based.
inline DiffStats conf_diff(const char* old_text, int old_len, const char* new_text, int new_len, char* out,
                           int cap) noexcept {
    DiffStats st{};
    if (out && cap > 0) out[0] = 0;
    const uint32_t ho = conf_fnv1a(old_text, old_len);
    const uint32_t hn = conf_fnv1a(new_text, new_len);
    st.changed = ho != hn || old_len != new_len;
    if (!st.changed) return st;
    std::vector<std::string> a, b;
    conf_split_lines(old_text, old_len, a);
    conf_split_lines(new_text, new_len, b);
    const int n = static_cast<int>(a.size());
    const int m = static_cast<int>(b.size());
    std::vector<char> ops;  // '=' equal, '-' delete, '+' insert
    ops.reserve(static_cast<std::size_t>(n + m));
    if (n > 600 || m > 600) {
        for (int i = 0; i < n; ++i) ops.push_back('-');
        for (int j = 0; j < m; ++j) ops.push_back('+');
        st.dels = n;
        st.adds = m;
    } else {
        int pre = 0;
        while (pre < n && pre < m && a[static_cast<std::size_t>(pre)] == b[static_cast<std::size_t>(pre)]) ++pre;
        int ae = n, be = m;
        while (ae > pre && be > pre && a[static_cast<std::size_t>(ae - 1)] == b[static_cast<std::size_t>(be - 1)]) {
            --ae;
            --be;
        }
        for (int i = 0; i < pre; ++i) ops.push_back('=');
        const int na = ae - pre;
        const int nb = be - pre;
        if (na > 0 || nb > 0) {
            const std::size_t w = static_cast<std::size_t>(nb + 1);
            std::vector<unsigned short> dp(static_cast<std::size_t>(na + 1) * w, 0);
            for (int i = na - 1; i >= 0; --i) {
                for (int j = nb - 1; j >= 0; --j) {
                    if (a[static_cast<std::size_t>(pre + i)] == b[static_cast<std::size_t>(pre + j)])
                        dp[static_cast<std::size_t>(i) * w + static_cast<std::size_t>(j)] =
                            static_cast<unsigned short>(dp[static_cast<std::size_t>(i + 1) * w + static_cast<std::size_t>(j + 1)] + 1);
                    else {
                        const unsigned short x = dp[static_cast<std::size_t>(i + 1) * w + static_cast<std::size_t>(j)];
                        const unsigned short y = dp[static_cast<std::size_t>(i) * w + static_cast<std::size_t>(j + 1)];
                        dp[static_cast<std::size_t>(i) * w + static_cast<std::size_t>(j)] = x >= y ? x : y;
                    }
                }
            }
            int i = 0, j = 0;
            while (i < na && j < nb) {
                if (a[static_cast<std::size_t>(pre + i)] == b[static_cast<std::size_t>(pre + j)]) {
                    ops.push_back('=');
                    ++i;
                    ++j;
                } else if (dp[static_cast<std::size_t>(i + 1) * w + static_cast<std::size_t>(j)] >=
                           dp[static_cast<std::size_t>(i) * w + static_cast<std::size_t>(j + 1)]) {
                    ops.push_back('-');
                    ++i;
                } else {
                    ops.push_back('+');
                    ++j;
                }
            }
            while (i < na) {
                ops.push_back('-');
                ++i;
            }
            while (j < nb) {
                ops.push_back('+');
                ++j;
            }
        }
        for (int i = ae; i < n; ++i) ops.push_back('=');
        for (char op : ops) {
            if (op == '+') ++st.adds;
            else if (op == '-') ++st.dels;
        }
    }
    if (!out || cap <= 0) return st;
    int total_old = 0, total_new = 0;
    for (char op : ops) {
        if (op != '+') ++total_old;
        if (op != '-') ++total_new;
    }
    int used = 0;
    const auto emit = [&](const char* str, int n) -> bool {
        if (!str || n <= 0) return true;
        if (used + n + 1 >= cap) {
            st.truncated = true;
            return false;
        }
        std::memcpy(out + used, str, static_cast<std::size_t>(n));
        used += n;
        out[used] = 0;
        return true;
    };
    const auto old_before = [&](int idx) {
        int c = 0;
        for (int i = 0; i < idx && i < static_cast<int>(ops.size()); ++i)
            if (ops[static_cast<std::size_t>(i)] != '+') ++c;
        return c;
    };
    const auto new_before = [&](int idx) {
        int c = 0;
        for (int i = 0; i < idx && i < static_cast<int>(ops.size()); ++i)
            if (ops[static_cast<std::size_t>(i)] != '-') ++c;
        return c;
    };
    const int ctx = 2;
    const int sz = static_cast<int>(ops.size());
    int cur = 0;
    bool ok = true;
    while (cur < sz && ok) {
        int first = cur;
        while (first < sz && ops[static_cast<std::size_t>(first)] == '=') ++first;
        if (first >= sz) break;
        int last = first;
        int scan = first;
        while (scan < sz) {
            if (ops[static_cast<std::size_t>(scan)] != '=') {
                last = scan;
                ++scan;
                continue;
            }
            int eq_end = scan;
            while (eq_end < sz && ops[static_cast<std::size_t>(eq_end)] == '=') ++eq_end;
            if (eq_end >= sz || eq_end - scan > 2 * ctx) break;
            scan = eq_end;
        }
        const int hb = first - ctx > 0 ? first - ctx : 0;
        const int he = last + 1 + ctx < sz ? last + 1 + ctx : sz;
        const int old_start = old_before(hb) + 1;
        const int new_start = new_before(hb) + 1;
        int oc = 0, nc = 0;
        for (int k = hb; k < he; ++k) {
            const char op = ops[static_cast<std::size_t>(k)];
            if (op != '+') ++oc;
            if (op != '-') ++nc;
        }
        char hdr[96];
        std::snprintf(hdr, sizeof hdr, "@@ -%d,%d +%d,%d @@\n", old_start, oc, new_start, nc);
        ok = emit(hdr, static_cast<int>(std::strlen(hdr)));
        if (!ok) break;
        int oi = old_before(hb);
        int ni = new_before(hb);
        for (int k = hb; k < he && ok; ++k) {
            const char op = ops[static_cast<std::size_t>(k)];
            char linebuf[1024];
            if (op == '=') {
                std::snprintf(linebuf, sizeof linebuf, " %s\n", a[static_cast<std::size_t>(oi)].c_str());
                ++oi;
                ++ni;
            } else if (op == '-') {
                std::snprintf(linebuf, sizeof linebuf, "-%s\n", a[static_cast<std::size_t>(oi)].c_str());
                ++oi;
            } else {
                std::snprintf(linebuf, sizeof linebuf, "+%s\n", b[static_cast<std::size_t>(ni)].c_str());
                ++ni;
            }
            ok = emit(linebuf, static_cast<int>(std::strlen(linebuf)));
        }
        cur = he;
    }
    if (st.truncated) {
        const char mark[] = "... diff truncated\n";
        if (used + static_cast<int>(sizeof mark) < cap) {
            std::memcpy(out + used, mark, sizeof mark - 1);
            used += static_cast<int>(sizeof mark - 1);
            out[used] = 0;
        }
    }
    // If hashes differ but only a trailing newline/line-ending difference was
    // seen, make that explicit instead of returning an apparently empty diff.
    if (st.adds == 0 && st.dels == 0 && used > 0) {
        const char note[] = "(line ending or trailing newline changed)\n";
        if (used + static_cast<int>(sizeof note) < cap) {
            std::memcpy(out + used, note, sizeof note - 1);
            used += static_cast<int>(sizeof note - 1);
            out[used] = 0;
        }
    }
    return st;
}

}  // namespace trading_ops
