// Atlas Shelf model (docs/aurora-ui.md §8).
//
// A cross-folder staging area holding SelectionItems gathered before an operation or drop-as-grant.
// Items preserve insertion order, deduplicate by path, and carry optional provenance so the shelf
// can group outputs produced by the same (app, verb) run.
#pragma once

#include "selection.h"

#include <cstddef>
#include <string>
#include <vector>

namespace aurora {
namespace ui {

struct ShelfProvenance {
    std::string app;
    std::string verb;
    std::string event_id;
    bool known = false;

    bool operator==(const ShelfProvenance& other) const = default;
    bool operator!=(const ShelfProvenance& other) const = default;
};

struct ShelfItem {
    SelectionItem item;
    ShelfProvenance provenance;

    bool operator==(const ShelfItem& other) const = default;
    bool operator!=(const ShelfItem& other) const = default;
};

struct ProvenanceGroup {
    std::string label;
    std::string app;
    std::string verb;
    std::vector<size_t> indices;

    bool operator==(const ProvenanceGroup& other) const = default;
    bool operator!=(const ProvenanceGroup& other) const = default;
};

class ShelfModel {
public:
    // Stages every valid item in `sel` with optional provenance, deduplicating by path.
    // Returns the number of newly staged items.
    size_t Stage(const Selection& sel, ShelfProvenance provenance = {});

    // Stages a single item, deduplicating by path while preserving order. If an item with the
    // same path is already staged, updates its provenance when newly known (and fills missing
    // display metadata) without moving its slot. Returns true if a new item was added.
    bool StageItem(SelectionItem item, ShelfProvenance provenance = {});

    // Removes the item matching `path` while preserving order of remaining items.
    bool Remove(const std::string& path);

    // Removes the item at `index` if in range.
    bool RemoveAt(size_t index);

    void Clear();

    bool Empty() const { return items_.empty(); }
    size_t Count() const { return items_.size(); }
    bool ContainsPath(const std::string& path) const;

    const std::vector<ShelfItem>& Items() const { return items_; }

    // Projects staged items into a toolkit Selection suitable for commands, verbs, or drops.
    Selection AsSelection() const;
    std::vector<std::string> Paths() const;

    // Groups staged items sharing attributed (app, verb) provenance in first-seen order,
    // separating unattributed items cleanly into a trailing group.
    std::vector<ProvenanceGroup> GroupedByProvenance() const;

    // Concise human summary for the shelf header (empty when the shelf has no items).
    std::string Summary() const;

private:
    std::vector<ShelfItem> items_;
};

}  // namespace ui
}  // namespace aurora
