#include "commands.h"
#include "../render/present.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace aurora::ui;

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        ++checks;                                                              \
        if (!(cond)) {                                                         \
            ++fails;                                                           \
            std::printf("  FAIL %s:%d: ", __FILE__, __LINE__);                 \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
        }                                                                      \
    } while (0)

static Selection single_file_selection() {
    Selection sel;
    sel.SelectOnly(0, SelectionItem{"/home/arti/photo.png", "photo.png", "image/png", false});
    return sel;
}

int main() {
    // 1. CommandEffectName matches ADR 0009 strings.
    CHECK(std::string(CommandEffectName(CommandEffect::Read)) == "read", "Read -> read");
    CHECK(std::string(CommandEffectName(CommandEffect::Write)) == "write", "Write -> write");
    CHECK(std::string(CommandEffectName(CommandEffect::Destructive)) == "destructive",
          "Destructive -> destructive");
    CHECK(std::string(CommandEffectName(CommandEffect::External)) == "external",
          "External -> external");

    // 2. Register, duplicate/empty refusal, stable order.
    CommandRegistry reg;
    int runs_open = 0;
    int runs_trash = 0;
    int runs_new_tab = 0;
    int runs_up = 0;
    std::string last_opened;

    CHECK(!reg.Register(Command{"", "Empty", "Test", CommandEffect::Read, {}, {}, {}}),
          "empty id is rejected");

    CHECK(reg.Register(Command{
        "navigate.up",
        "Go Up",
        "Navigation",
        CommandEffect::Read,
        Shortcut{AU_MOD_ALT, 0x1e, "Alt+Up"},
        nullptr,
        [&](const Selection&) { ++runs_up; },
    }), "registers navigate.up");

    CHECK(reg.Register(Command{
        "tab.new",
        "New Tab",
        "Tabs",
        CommandEffect::Read,
        Shortcut{AU_MOD_CTRL, 't', "Ctrl+T"},
        nullptr,
        [&](const Selection&) { ++runs_new_tab; },
    }), "registers tab.new");

    CHECK(reg.Register(Command{
        "file.open",
        "Open",
        "File",
        CommandEffect::External,
        Shortcut{0, 0, "Enter"},
        [](const Selection& s) {
            if (s.Single() == nullptr) {
                return EnableState::Disabled("Select exactly one item first");
            }
            return EnableState::Enabled();
        },
        [&](const Selection& s) {
            ++runs_open;
            if (const SelectionItem* item = s.Single()) last_opened = item->path;
        },
    }), "registers file.open");

    CHECK(reg.Register(Command{
        "file.trash",
        "Move to Trash",
        "File",
        CommandEffect::Destructive,
        Shortcut{AU_MOD_CTRL, 'd', "Ctrl+D"},
        [](const Selection& s) {
            if (s.Empty()) return EnableState::Disabled("Select one or more items first");
            return EnableState::Enabled();
        },
        [&](const Selection&) { ++runs_trash; },
    }), "registers file.trash");

    // Duplicate refusal preserves original entry.
    CHECK(!reg.Register(Command{
        "tab.new",
        "Duplicate Tab",
        "Tabs",
        CommandEffect::Write,
        {},
        nullptr,
        nullptr,
    }), "duplicate id is rejected");

    CHECK(reg.Size() == 4, "registry holds 4 commands, got %zu", reg.Size());
    CHECK(reg.All().size() == 4 && reg.All()[0].id == "navigate.up" &&
              reg.All()[1].id == "tab.new" && reg.All()[2].id == "file.open" &&
              reg.All()[3].id == "file.trash",
          "All() preserves stable registration order");
    CHECK(reg.Find("tab.new") != nullptr && reg.Find("tab.new")->title == "New Tab",
          "Find() returns original command after duplicate refusal");
    CHECK(reg.Find("missing.cmd") == nullptr, "Find() returns nullptr for unknown id");

    // 3. InvokeById enforces check(sel) and returns explicit refusal reason.
    const Selection empty_sel;
    const Selection one_sel = single_file_selection();

    const EnableState refused_open = reg.InvokeById("file.open", empty_sel);
    CHECK(!refused_open.enabled && refused_open.reason == "Select exactly one item first",
          "InvokeById refuses disabled command with reason");
    CHECK(runs_open == 0, "refused command does not execute");

    const EnableState ok_open = reg.InvokeById("file.open", one_sel);
    CHECK(ok_open.enabled && ok_open.reason.empty(), "InvokeById runs enabled command");
    CHECK(runs_open == 1 && last_opened == "/home/arti/photo.png",
          "InvokeById forwards Selection to run()");

    const EnableState unknown = reg.InvokeById("no.such.command", one_sel);
    CHECK(!unknown.enabled && !unknown.reason.empty(), "unknown command returns disabled + reason");

    // 4. DispatchShortcut (case folding, lock-bit masking, check enforcement, unbound key==0).
    const DispatchResult tab_hit =
        reg.DispatchShortcut(AU_MOD_CTRL | AU_MOD_CAPS | AU_MOD_NUM, 'T', empty_sel);
    CHECK(tab_hit.matched && tab_hit.state.enabled && tab_hit.command_id == "tab.new",
          "DispatchShortcut folds case and ignores Caps/Num lock");
    CHECK(runs_new_tab == 1, "DispatchShortcut invoked tab.new");

    const DispatchResult up_hit = reg.DispatchShortcut(AU_MOD_ALT, 0x1e, empty_sel);
    CHECK(up_hit.matched && up_hit.state.enabled && runs_up == 1,
          "DispatchShortcut matches special Alt+Up raw_char");

    const DispatchResult trash_refused = reg.DispatchShortcut(AU_MOD_CTRL, 'd', empty_sel);
    CHECK(trash_refused.matched && !trash_refused.state.enabled &&
              trash_refused.state.reason == "Select one or more items first",
          "DispatchShortcut refuses disabled command with reason");
    CHECK(runs_trash == 0, "disabled shortcut does not execute");

    const DispatchResult trash_ok = reg.DispatchShortcut(AU_MOD_CTRL, 'd', one_sel);
    CHECK(trash_ok.matched && trash_ok.state.enabled && runs_trash == 1,
          "DispatchShortcut runs command once selection satisfies check");

    const DispatchResult zero_key = reg.DispatchShortcut(0, 0, one_sel);
    CHECK(!zero_key.matched, "key == 0 never matches unbound commands");

    const DispatchResult miss = reg.DispatchShortcut(AU_MOD_CTRL, 'z', one_sel);
    CHECK(!miss.matched, "unregistered shortcut does not match");

    // 5. SearchPalette: disabled visibility, ranking, word-order, subsequence, typos, extra entries.
    int jumped_downloads = 0;
    int opened_tab_pic = 0;
    int opened_query = 0;
    const std::vector<PaletteItem> extras = {
        PaletteItem{"place:/home/arti/Downloads", "Downloads", "Place", "", CommandEffect::Read,
                    true, "", 0, [&] { ++jumped_downloads; }},
        PaletteItem{"place:/home/arti/.local/share/Trash/files", "Trash", "Place", "",
                    CommandEffect::Read, true, "", 0, nullptr},
        PaletteItem{"recent:/home/arti/Projects/aurora", "Projects/aurora", "Recent", "",
                    CommandEffect::Read, true, "", 0, nullptr},
        PaletteItem{"tab:2", "Pictures (Tab 2)", "Tab", "", CommandEffect::Read,
                    true, "", 0, [&] { ++opened_tab_pic; }},
        PaletteItem{"query:recent-images", "Recent Images", "Query", "", CommandEffect::Read,
                    true, "", 0, [&] { ++opened_query; }},
        PaletteItem{"query:broken", "Broken Query", "Query", "", CommandEffect::Read,
                    false, "syntax error on line 2", 0, [&] { ++opened_query; }},
    };

    // Empty query returns everything, enabled first then disabled.
    const std::vector<PaletteItem> all_empty = reg.SearchPalette("", empty_sel, extras);
    CHECK(all_empty.size() == 10, "empty query returns all 4 commands + 6 extras, got %zu",
          all_empty.size());
    bool saw_disabled = false;
    bool order_ok = true;
    for (const PaletteItem& it : all_empty) {
        if (!it.enabled) saw_disabled = true;
        else if (saw_disabled) order_ok = false;
    }
    CHECK(saw_disabled && order_ok,
          "empty query keeps disabled commands visible and ranks enabled before disabled");

    // Disabled command stays visible for matching query, ranked below enabled match ("Trash" place).
    const std::vector<PaletteItem> trash_res = reg.SearchPalette("trash", empty_sel, extras);
    CHECK(trash_res.size() >= 2, "query 'trash' finds both Place Trash and disabled Move to Trash");
    if (trash_res.size() >= 2) {
        CHECK(trash_res[0].id == "place:/home/arti/.local/share/Trash/files" && trash_res[0].enabled,
              "enabled Trash place ranks above disabled Move to Trash");
        CHECK(trash_res[1].id == "file.trash" && !trash_res[1].enabled &&
                  trash_res[1].disabled_reason == "Select one or more items first",
              "disabled Move to Trash stays visible with explicit reason");
        CHECK(!trash_res[1].invoke, "disabled palette item has empty invoke");
    }

    // Word-order-tolerant + case-insensitive query.
    const std::vector<PaletteItem> rev_tab = reg.SearchPalette("TAB new", empty_sel, extras);
    CHECK(!rev_tab.empty() && rev_tab[0].id == "tab.new",
          "word-order-tolerant 'TAB new' matches New Tab");

    // Typo-tolerant query (transposition + missing vowel).
    const std::vector<PaletteItem> typo_trash = reg.SearchPalette("mvoe trsh", one_sel, extras);
    CHECK(!typo_trash.empty() && typo_trash[0].id == "file.trash" && typo_trash[0].enabled,
          "typo-tolerant 'mvoe trsh' matches enabled Move to Trash");

    const std::vector<PaletteItem> typo_open = reg.SearchPalette("opne", one_sel, extras);
    CHECK(!typo_open.empty() && typo_open[0].id == "file.open",
          "transposition typo 'opne' matches Open");

    // Subsequence query.
    const std::vector<PaletteItem> subseq = reg.SearchPalette("ntb", empty_sel, extras);
    bool found_new_tab = false;
    for (const PaletteItem& it : subseq) {
        if (it.id == "tab.new") found_new_tab = true;
    }
    CHECK(found_new_tab, "subsequence 'ntb' matches New Tab");

    // Extra entries: place, recent, open tab, saved query + invoking through PaletteItem.
    const std::vector<PaletteItem> dl_res = reg.SearchPalette("downlods", empty_sel, extras);
    CHECK(!dl_res.empty() && dl_res[0].id == "place:/home/arti/Downloads",
          "typo-tolerant 'downlods' matches Downloads place");
    if (!dl_res.empty() && dl_res[0].invoke) dl_res[0].invoke();
    CHECK(jumped_downloads == 1, "PaletteItem::invoke runs extra entry callback");

    const std::vector<PaletteItem> tab_res = reg.SearchPalette("picturs tab", empty_sel, extras);
    CHECK(!tab_res.empty() && tab_res[0].id == "tab:2",
          "search finds open tab with typo tolerance");
    if (!tab_res.empty() && tab_res[0].invoke) tab_res[0].invoke();
    CHECK(opened_tab_pic == 1, "invoking tab PaletteItem activates tab");

    const std::vector<PaletteItem> query_res = reg.SearchPalette("images recent", empty_sel, extras);
    CHECK(!query_res.empty() && query_res[0].id == "query:recent-images",
          "word-order search finds saved query");
    if (!query_res.empty() && query_res[0].invoke) query_res[0].invoke();
    CHECK(opened_query == 1, "invoking query PaletteItem runs saved query");

    const std::vector<PaletteItem> broken_res = reg.SearchPalette("broken", empty_sel, extras);
    CHECK(broken_res.size() == 1 && !broken_res[0].enabled &&
              broken_res[0].disabled_reason == "syntax error on line 2" && !broken_res[0].invoke,
          "broken extra entry stays visible with reason and cleared invoke");

    const std::vector<PaletteItem> nonsense = reg.SearchPalette("qxzwv", one_sel, extras);
    CHECK(nonsense.empty(), "unrelated garbage query returns no matches");

    // 6. DescribeJson deterministic export & escaping.
    CommandRegistry json_reg;
    json_reg.Register(Command{
        "file.open",
        "Open & Inspect <Item>",
        "File",
        CommandEffect::External,
        Shortcut{0, 0, "Enter"},
        [](const Selection& s) {
            return s.Empty() ? EnableState::Disabled("No \"selection\"") : EnableState::Enabled();
        },
        nullptr,
    });
    const std::string json_disabled = json_reg.DescribeJson(empty_sel);
    const std::string want_disabled =
        R"({"commands":[{"id":"file.open","title":"Open \u0026 Inspect \u003cItem\u003e",)"
        R"("category":"File","effect":"external","shortcut":"Enter",)"
        R"("enabled":false,"disabled_reason":"No \"selection\""}]})";
    CHECK(json_disabled == want_disabled, "DescribeJson disabled exact match\n  got:  %s\n  want: %s",
          json_disabled.c_str(), want_disabled.c_str());

    const std::string json_enabled = json_reg.DescribeJson(one_sel);
    const std::string want_enabled =
        R"({"commands":[{"id":"file.open","title":"Open \u0026 Inspect \u003cItem\u003e",)"
        R"("category":"File","effect":"external","shortcut":"Enter",)"
        R"("enabled":true,"disabled_reason":""}]})";
    CHECK(json_enabled == want_enabled, "DescribeJson enabled exact match\n  got:  %s\n  want: %s",
          json_enabled.c_str(), want_enabled.c_str());

    std::printf("test_commands: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
