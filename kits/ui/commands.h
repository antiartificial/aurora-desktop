// Unified Command Registry & Keyboard Palette (docs/aurora-ui.md §7).
//
// One registry feeds menus, shortcuts, the keyboard palette, and accessibility/agent inspection.
// Disabled commands remain visible with their explicit reason instead of disappearing.
#pragma once

#include "selection.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace aurora {
namespace ui {

// Authority / side-effect class matching ADR 0009 ("read" | "write" | "destructive" | "external").
enum class CommandEffect : uint8_t { Read, Write, Destructive, External };

const char* CommandEffectName(CommandEffect effect);

struct Shortcut {
    uint32_t mods = 0;    // AU_MOD_* bitmask (Shift=1, Ctrl=2, Alt=4, Logo=8)
    uint32_t key = 0;     // folded raw_char (e.g. 'k', 0x1e) or 0 when unbound
    std::string display;  // human-readable legend (e.g. "Ctrl+K", "Alt+Up")
};

struct EnableState {
    bool enabled = true;
    std::string reason;

    static EnableState Enabled() { return EnableState{true, {}}; }
    static EnableState Disabled(std::string why) { return EnableState{false, std::move(why)}; }
};

struct Command {
    std::string id;
    std::string title;
    std::string category;
    CommandEffect effect = CommandEffect::Read;
    Shortcut shortcut;
    std::function<EnableState(const Selection&)> check;
    std::function<void(const Selection&)> run;
};

struct PaletteItem {
    std::string id;
    std::string title;
    std::string category;
    std::string shortcut;
    CommandEffect effect = CommandEffect::Read;
    bool enabled = true;
    std::string disabled_reason;
    int score = 0;
    std::function<void()> invoke;
};

struct DispatchResult {
    bool matched = false;
    EnableState state{true, {}};
    std::string command_id;
};

class CommandRegistry {
public:
    // Registers a command in stable order. Rejects empty or duplicate IDs and returns false.
    bool Register(Command command);

    const std::vector<Command>& All() const { return commands_; }
    size_t Size() const { return commands_.size(); }
    void Clear();

    const Command* Find(const std::string& id) const;

    // Evaluates a command's enable predicate against `sel` without running it.
    EnableState Check(const std::string& id, const Selection& sel) const;

    // Checks `check(sel)` before calling `run(sel)`. Refused calls never run and return the reason.
    EnableState InvokeById(const std::string& id, const Selection& sel) const;

    // Matches registered shortcut (ignoring Caps/Num lock bits, folding ASCII letter case) and
    // enforces `check(sel)` before invoking `run(sel)`.
    DispatchResult DispatchShortcut(uint32_t mods, uint32_t key, const Selection& sel) const;

    // Case-insensitive, word-order-tolerant, subsequence + bounded edit-distance typo-tolerant
    // search across all registered commands plus `extra_entries` (places, recent locations, open
    // tabs, saved queries). Disabled items stay visible with their `disabled_reason`, ranked below
    // enabled matches.
    std::vector<PaletteItem> SearchPalette(
        const std::string& query, const Selection& sel,
        const std::vector<PaletteItem>& extra_entries = {}) const;

    // Deterministic JSON description of all registered commands evaluated against `sel`
    // (`id`, `title`, `category`, `effect`, `shortcut`, `enabled`, `disabled_reason`).
    std::string DescribeJson(const Selection& sel) const;

private:
    std::vector<Command> commands_;
    std::unordered_map<std::string, size_t> index_by_id_;
};

}  // namespace ui
}  // namespace aurora
