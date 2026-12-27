#include "commands.h"

#include <algorithm>
#include <cctype>
#include <limits>

namespace aurora {
namespace ui {

namespace {

constexpr uint32_t kAccelModsMask = 0x0Fu;  // Shift | Ctrl | Alt | Logo

uint32_t normalize_key(uint32_t key) {
    if (key >= 'A' && key <= 'Z') return key | 0x20u;
    return key;
}

std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string trim_ascii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::vector<std::string> split_tokens(const std::string& lower, bool split_punct) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&] {
        if (!cur.empty()) {
            out.push_back(std::move(cur));
            cur.clear();
        }
    };
    for (unsigned char c : lower) {
        const bool sep = std::isspace(c) ||
                         (split_punct && (c == '.' || c == '/' || c == '-' || c == '_' ||
                                          c == ':' || c == '+' || c == ',' || c == '(' ||
                                          c == ')'));
        if (sep) flush();
        else cur.push_back(static_cast<char>(c));
    }
    flush();
    return out;
}

// Optimal string alignment (Damerau-Levenshtein with adjacent transpositions), bounded by `limit`.
// Returns `limit + 1` when the true distance exceeds `limit`.
int bounded_osa_distance(const std::string& a, const std::string& b, int limit) {
    const int n = static_cast<int>(a.size());
    const int m = static_cast<int>(b.size());
    if (std::abs(n - m) > limit) return limit + 1;
    if (n == 0) return m;
    if (m == 0) return n;

    std::vector<int> prev2(static_cast<size_t>(m + 1), 0);
    std::vector<int> prev1(static_cast<size_t>(m + 1), 0);
    std::vector<int> cur(static_cast<size_t>(m + 1), 0);
    for (int j = 0; j <= m; ++j) prev1[static_cast<size_t>(j)] = j;

    for (int i = 1; i <= n; ++i) {
        cur[0] = i;
        int row_min = cur[0];
        for (int j = 1; j <= m; ++j) {
            const int cost = a[static_cast<size_t>(i - 1)] == b[static_cast<size_t>(j - 1)] ? 0 : 1;
            int val = std::min({
                prev1[static_cast<size_t>(j)] + 1,      // deletion
                cur[static_cast<size_t>(j - 1)] + 1,    // insertion
                prev1[static_cast<size_t>(j - 1)] + cost
            });
            if (i > 1 && j > 1 &&
                a[static_cast<size_t>(i - 1)] == b[static_cast<size_t>(j - 2)] &&
                a[static_cast<size_t>(i - 2)] == b[static_cast<size_t>(j - 1)]) {
                val = std::min(val, prev2[static_cast<size_t>(j - 2)] + 1);  // transposition
            }
            cur[static_cast<size_t>(j)] = val;
            if (val < row_min) row_min = val;
        }
        if (row_min > limit) return limit + 1;
        prev2.swap(prev1);
        prev1.swap(cur);
    }
    return prev1[static_cast<size_t>(m)];
}

// Returns > 0 if `needle` is a subsequence of `haystack`, rewarding word-boundary and contiguous
// hits. Returns 0 if not a subsequence.
int subsequence_score(const std::string& needle, const std::string& haystack,
                      bool require_boundary_for_short) {
    if (needle.empty() || needle.size() > haystack.size()) return 0;
    size_t ni = 0;
    int boundary_hits = 0;
    int contiguous_hits = 0;
    size_t prev_match = std::string::npos;

    for (size_t hi = 0; hi < haystack.size() && ni < needle.size(); ++hi) {
        if (haystack[hi] != needle[ni]) continue;
        const bool at_boundary =
            hi == 0 || !std::isalnum(static_cast<unsigned char>(haystack[hi - 1]));
        if (at_boundary) ++boundary_hits;
        if (prev_match != std::string::npos && hi == prev_match + 1) ++contiguous_hits;
        prev_match = hi;
        ++ni;
    }
    if (ni != needle.size()) return 0;
    if (require_boundary_for_short && needle.size() < 3 && boundary_hits == 0) return 0;
    return 35 + boundary_hits * 8 + contiguous_hits * 4;
}

struct HaystackToken {
    std::string text;
    int field_bonus = 0;
};

int score_token(const std::string& qt, const std::vector<HaystackToken>& tokens,
                const std::string& title_lower, const std::string& combined_lower) {
    int best = 0;
    const int max_dist = qt.size() >= 5 ? 2 : (qt.size() >= 3 ? 1 : 0);

    for (const HaystackToken& ht : tokens) {
        int s = 0;
        if (ht.text == qt) {
            s = 120 + ht.field_bonus;
        } else if (ht.text.rfind(qt, 0) == 0) {
            s = 95 + ht.field_bonus;
        } else if (ht.text.find(qt) != std::string::npos) {
            s = 70 + (ht.field_bonus / 2);
        } else {
            if (max_dist > 0) {
                int dist = bounded_osa_distance(qt, ht.text, max_dist);
                // Also allow typo-tolerant prefix match against a longer candidate token
                // (e.g. "navgate" matching "navigate", "prview" matching "preview").
                if (dist > max_dist && ht.text.size() > qt.size()) {
                    const size_t min_p = qt.size() > 1 ? qt.size() - 1 : 1;
                    const size_t max_p = std::min(ht.text.size(), qt.size() + 1);
                    for (size_t p = min_p; p <= max_p; ++p) {
                        const int pd = bounded_osa_distance(qt, ht.text.substr(0, p), max_dist);
                        if (pd < dist) dist = pd;
                    }
                }
                if (dist == 1) s = 55 + (ht.field_bonus / 2);
                else if (dist == 2) s = 35 + (ht.field_bonus / 3);
            }
            if (s == 0 && qt.size() >= 2) {
                const int sub = subsequence_score(qt, ht.text, false);
                if (sub > 0) s = sub + (ht.field_bonus / 3);
            }
        }
        if (s > best) best = s;
    }

    if (best == 0 && qt.size() >= 2) {
        const int sub_title = subsequence_score(qt, title_lower, true);
        if (sub_title > 0) best = sub_title + 10;
        else {
            const int sub_all = subsequence_score(qt, combined_lower, true);
            if (sub_all > 0) best = sub_all;
        }
    }
    return best;
}

int score_palette_candidate(const std::string& trimmed_query_lower,
                            const std::vector<std::string>& q_tokens,
                            const PaletteItem& item) {
    if (q_tokens.empty()) return item.enabled ? 100 : 1;

    const std::string title_lc = to_lower_ascii(item.title);
    const std::string cat_lc = to_lower_ascii(item.category);
    const std::string id_lc = to_lower_ascii(item.id);
    const std::string sc_lc = to_lower_ascii(item.shortcut);
    const std::string combined_lc = title_lc + " " + cat_lc + " " + id_lc + " " + sc_lc;

    std::vector<HaystackToken> h_tokens;
    for (const std::string& t : split_tokens(title_lc, true)) h_tokens.push_back({t, 30});
    for (const std::string& t : split_tokens(cat_lc, true)) h_tokens.push_back({t, 12});
    for (const std::string& t : split_tokens(id_lc, true)) h_tokens.push_back({t, 10});
    for (const std::string& t : split_tokens(sc_lc, true)) h_tokens.push_back({t, 6});

    int total = 0;
    for (const std::string& qt : q_tokens) {
        const int ts = score_token(qt, h_tokens, title_lc, combined_lc);
        if (ts <= 0) return 0;  // every query token must match
        total += ts;
    }

    if (!trimmed_query_lower.empty()) {
        if (title_lc == trimmed_query_lower) total += 90;
        else if (title_lc.rfind(trimmed_query_lower, 0) == 0) total += 55;
        else if (title_lc.find(trimmed_query_lower) != std::string::npos) total += 30;
    }

    return total;
}

EnableState eval_command(const Command& cmd, const Selection& sel) {
    if (!cmd.check) return EnableState::Enabled();
    EnableState st = cmd.check(sel);
    if (!st.enabled && st.reason.empty()) st.reason = "Command is currently unavailable";
    return st;
}

const char* kHex = "0123456789abcdef";

void put_u_escape(std::string* out, uint32_t cp) {
    out->append("\\u");
    out->push_back(kHex[(cp >> 12) & 0xf]);
    out->push_back(kHex[(cp >> 8) & 0xf]);
    out->push_back(kHex[(cp >> 4) & 0xf]);
    out->push_back(kHex[cp & 0xf]);
}

void put_json_string(std::string* out, const std::string& s) {
    out->push_back('"');
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"': out->append("\\\""); break;
            case '\\': out->append("\\\\"); break;
            case '\b': out->append("\\b"); break;
            case '\f': out->append("\\f"); break;
            case '\n': out->append("\\n"); break;
            case '\r': out->append("\\r"); break;
            case '\t': out->append("\\t"); break;
            case '<': out->append("\\u003c"); break;
            case '>': out->append("\\u003e"); break;
            case '&': out->append("\\u0026"); break;
            default:
                if (c < 0x20) {
                    put_u_escape(out, c);
                } else if (c == 0xe2 && i + 2 < s.size() &&
                           static_cast<unsigned char>(s[i + 1]) == 0x80 &&
                           (static_cast<unsigned char>(s[i + 2]) == 0xa8 ||
                            static_cast<unsigned char>(s[i + 2]) == 0xa9)) {
                    put_u_escape(out, static_cast<unsigned char>(s[i + 2]) == 0xa8 ? 0x2028 : 0x2029);
                    i += 2;
                } else {
                    out->push_back(static_cast<char>(c));
                }
        }
    }
    out->push_back('"');
}

}  // namespace

const char* CommandEffectName(CommandEffect effect) {
    switch (effect) {
        case CommandEffect::Read: return "read";
        case CommandEffect::Write: return "write";
        case CommandEffect::Destructive: return "destructive";
        case CommandEffect::External: return "external";
    }
    return "read";
}

bool CommandRegistry::Register(Command command) {
    if (command.id.empty()) return false;
    if (index_by_id_.find(command.id) != index_by_id_.end()) return false;
    if (command.title.empty()) command.title = command.id;
    command.shortcut.mods &= kAccelModsMask;
    command.shortcut.key = normalize_key(command.shortcut.key);
    const size_t idx = commands_.size();
    index_by_id_.emplace(command.id, idx);
    commands_.push_back(std::move(command));
    return true;
}

void CommandRegistry::Clear() {
    commands_.clear();
    index_by_id_.clear();
}

const Command* CommandRegistry::Find(const std::string& id) const {
    const auto it = index_by_id_.find(id);
    if (it == index_by_id_.end()) return nullptr;
    return &commands_[it->second];
}

EnableState CommandRegistry::Check(const std::string& id, const Selection& sel) const {
    const Command* cmd = Find(id);
    if (!cmd) return EnableState::Disabled("Unknown command: " + id);
    return eval_command(*cmd, sel);
}

EnableState CommandRegistry::InvokeById(const std::string& id, const Selection& sel) const {
    const Command* cmd = Find(id);
    if (!cmd) return EnableState::Disabled("Unknown command: " + id);
    EnableState st = eval_command(*cmd, sel);
    if (!st.enabled) return st;
    if (cmd->run) cmd->run(sel);
    return EnableState::Enabled();
}

DispatchResult CommandRegistry::DispatchShortcut(uint32_t mods, uint32_t key,
                                                 const Selection& sel) const {
    const uint32_t norm_key = normalize_key(key);
    if (norm_key == 0) return DispatchResult{false, EnableState::Enabled(), {}};
    const uint32_t norm_mods = mods & kAccelModsMask;

    for (const Command& cmd : commands_) {
        if (cmd.shortcut.key == 0) continue;
        if (cmd.shortcut.mods != norm_mods || cmd.shortcut.key != norm_key) continue;
        EnableState st = eval_command(cmd, sel);
        if (st.enabled && cmd.run) cmd.run(sel);
        return DispatchResult{true, std::move(st), cmd.id};
    }
    return DispatchResult{false, EnableState::Enabled(), {}};
}

std::vector<PaletteItem> CommandRegistry::SearchPalette(
    const std::string& query, const Selection& sel,
    const std::vector<PaletteItem>& extra_entries) const {
    const std::string trimmed_lc = to_lower_ascii(trim_ascii(query));
    const std::vector<std::string> q_tokens = split_tokens(trimmed_lc, false);

    struct ScoredEntry {
        PaletteItem item;
        size_t order = 0;
    };

    std::vector<ScoredEntry> matches;
    matches.reserve(commands_.size() + extra_entries.size());
    size_t seq = 0;

    for (const Command& cmd : commands_) {
        const EnableState st = eval_command(cmd, sel);
        PaletteItem item;
        item.id = cmd.id;
        item.title = cmd.title;
        item.category = cmd.category;
        item.shortcut = cmd.shortcut.display;
        item.effect = cmd.effect;
        item.enabled = st.enabled;
        item.disabled_reason = st.enabled ? std::string() : st.reason;
        if (st.enabled && cmd.run) {
            auto run_fn = cmd.run;
            item.invoke = [run_fn = std::move(run_fn), sel]() { run_fn(sel); };
        }
        const int score = score_palette_candidate(trimmed_lc, q_tokens, item);
        if (score > 0) {
            item.score = score;
            matches.push_back(ScoredEntry{std::move(item), seq});
        }
        ++seq;
    }

    for (const PaletteItem& extra : extra_entries) {
        PaletteItem item = extra;
        if (!item.enabled) {
            if (item.disabled_reason.empty()) item.disabled_reason = "Currently unavailable";
            item.invoke = {};
        } else {
            item.disabled_reason.clear();
        }
        const int score = score_palette_candidate(trimmed_lc, q_tokens, item);
        if (score > 0) {
            item.score = score;
            matches.push_back(ScoredEntry{std::move(item), seq});
        }
        ++seq;
    }

    std::sort(matches.begin(), matches.end(), [](const ScoredEntry& a, const ScoredEntry& b) {
        // Disabled items stay visible, always ranked below enabled matches.
        if (a.item.enabled != b.item.enabled) return a.item.enabled;
        if (a.item.score != b.item.score) return a.item.score > b.item.score;
        return a.order < b.order;
    });

    std::vector<PaletteItem> out;
    out.reserve(matches.size());
    for (ScoredEntry& entry : matches) out.push_back(std::move(entry.item));
    return out;
}

std::string CommandRegistry::DescribeJson(const Selection& sel) const {
    std::string out;
    out.reserve(commands_.size() * 128 + 32);
    out.append("{\"commands\":[");
    for (size_t i = 0; i < commands_.size(); ++i) {
        if (i > 0) out.push_back(',');
        const Command& cmd = commands_[i];
        const EnableState st = eval_command(cmd, sel);
        out.append("{\"id\":");
        put_json_string(&out, cmd.id);
        out.append(",\"title\":");
        put_json_string(&out, cmd.title);
        out.append(",\"category\":");
        put_json_string(&out, cmd.category);
        out.append(",\"effect\":");
        put_json_string(&out, CommandEffectName(cmd.effect));
        out.append(",\"shortcut\":");
        put_json_string(&out, cmd.shortcut.display);
        out.append(",\"enabled\":");
        out.append(st.enabled ? "true" : "false");
        out.append(",\"disabled_reason\":");
        put_json_string(&out, st.enabled ? std::string() : st.reason);
        out.push_back('}');
    }
    out.append("]}");
    return out;
}

}  // namespace ui
}  // namespace aurora
