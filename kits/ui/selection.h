// Toolkit Selection value (docs/aurora-ui.md §4).
//
// Everything downstream consumes one value — commands, previews, drag/drop, and the shelf — so
// single select, Ctrl+Space disjoint toggle, and Shift range extension live in one pure model.
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace aurora {
namespace ui {

struct SelectionItem {
    std::string path;
    std::string name;
    std::string mime;
    bool is_dir = false;

    bool operator==(const SelectionItem& other) const = default;
    bool operator!=(const SelectionItem& other) const = default;
};

struct Selection {
    std::vector<SelectionItem> items;
    int anchor = -1;  // starting row for Shift range extension
    int cursor = -1;  // focused row index (may outlive items when deselected)

    bool Empty() const { return items.empty(); }
    size_t Count() const { return items.size(); }

    std::vector<std::string> Paths() const;
    const SelectionItem* Single() const;
    bool ContainsPath(const std::string& path) const;

    // Replaces selection with a single item at `index`, updating both anchor and cursor.
    void SelectOnly(int index, SelectionItem item);

    // Toggles `item` at `index` for keyboard disjoint multi-select (Ctrl+Space).
    // Returns true if the item is now selected, false if removed or ignored.
    bool Toggle(int index, SelectionItem item);

    // Extends selection across [min(anchor, to_index), max(anchor, to_index)] while preserving
    // `anchor`. If `anchor` is unset (< 0), initializes it from `cursor` (or `to_index`).
    // Items returned with an empty `path` are skipped.
    void ExtendRange(int to_index, const std::function<SelectionItem(int)>& resolver);

    void Clear();

    // Human-readable summary: "" when empty, item name (or basename) when 1, "N items" otherwise.
    std::string Summary() const;

    bool operator==(const Selection& other) const = default;
    bool operator!=(const Selection& other) const = default;
};

}  // namespace ui
}  // namespace aurora
