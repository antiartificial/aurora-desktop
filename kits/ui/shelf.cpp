#include "shelf.h"

#include <algorithm>
#include <unordered_map>

namespace aurora {
namespace ui {

namespace {

std::string basename_of(const std::string& path) {
    if (path.empty() || path == "/") return path;
    size_t end = path.size();
    while (end > 1 && path[end - 1] == '/') --end;
    const size_t slash = path.find_last_of('/', end - 1);
    if (slash == std::string::npos) return path.substr(0, end);
    return path.substr(slash + 1, end - slash - 1);
}

ShelfProvenance normalize_provenance(ShelfProvenance prov) {
    if (!prov.known || (prov.app.empty() && prov.verb.empty())) {
        return ShelfProvenance{};
    }
    return prov;
}

std::string format_source(const std::string& app, const std::string& verb) {
    if (!app.empty() && !verb.empty()) return app + " / " + verb;
    return !app.empty() ? app : verb;
}

std::string format_group_label(size_t count, const std::string& app, const std::string& verb) {
    const std::string noun = count == 1 ? "item" : "items";
    if (app.empty() && verb.empty()) {
        return std::to_string(count) + " unattributed " + noun;
    }
    return std::to_string(count) + " " + noun + " from " + format_source(app, verb);
}

}  // namespace

size_t ShelfModel::Stage(const Selection& sel, ShelfProvenance provenance) {
    size_t added = 0;
    for (const SelectionItem& item : sel.items) {
        if (StageItem(item, provenance)) ++added;
    }
    return added;
}

bool ShelfModel::StageItem(SelectionItem item, ShelfProvenance provenance) {
    if (item.path.empty()) return false;
    if (item.name.empty()) item.name = basename_of(item.path);
    ShelfProvenance norm = normalize_provenance(std::move(provenance));

    const auto it = std::find_if(items_.begin(), items_.end(), [&](const ShelfItem& existing) {
        return existing.item.path == item.path;
    });
    if (it != items_.end()) {
        if (it->item.name.empty() && !item.name.empty()) it->item.name = item.name;
        if (it->item.mime.empty() && !item.mime.empty()) it->item.mime = item.mime;
        if (norm.known) {
            it->provenance = std::move(norm);
        }
        return false;
    }

    items_.push_back(ShelfItem{std::move(item), std::move(norm)});
    return true;
}

bool ShelfModel::Remove(const std::string& path) {
    if (path.empty()) return false;
    const auto it = std::find_if(items_.begin(), items_.end(), [&](const ShelfItem& entry) {
        return entry.item.path == path;
    });
    if (it == items_.end()) return false;
    items_.erase(it);
    return true;
}

bool ShelfModel::RemoveAt(size_t index) {
    if (index >= items_.size()) return false;
    items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(index));
    return true;
}

void ShelfModel::Clear() {
    items_.clear();
}

bool ShelfModel::ContainsPath(const std::string& path) const {
    if (path.empty()) return false;
    return std::any_of(items_.begin(), items_.end(), [&](const ShelfItem& entry) {
        return entry.item.path == path;
    });
}

Selection ShelfModel::AsSelection() const {
    Selection sel;
    sel.items.reserve(items_.size());
    for (const ShelfItem& entry : items_) {
        sel.items.push_back(entry.item);
    }
    if (!sel.items.empty()) {
        sel.anchor = 0;
        sel.cursor = 0;
    }
    return sel;
}

std::vector<std::string> ShelfModel::Paths() const {
    std::vector<std::string> out;
    out.reserve(items_.size());
    for (const ShelfItem& entry : items_) {
        out.push_back(entry.item.path);
    }
    return out;
}

std::vector<ProvenanceGroup> ShelfModel::GroupedByProvenance() const {
    std::vector<ProvenanceGroup> groups;
    if (items_.empty()) return groups;

    std::unordered_map<std::string, size_t> group_index;
    std::vector<size_t> unattributed;

    for (size_t i = 0; i < items_.size(); ++i) {
        const ShelfProvenance& prov = items_[i].provenance;
        if (!prov.known || (prov.app.empty() && prov.verb.empty())) {
            unattributed.push_back(i);
            continue;
        }
        std::string key = prov.app;
        key.push_back('\0');
        key.append(prov.verb);
        const auto it = group_index.find(key);
        if (it == group_index.end()) {
            const size_t idx = groups.size();
            group_index.emplace(std::move(key), idx);
            groups.push_back(ProvenanceGroup{"", prov.app, prov.verb, {i}});
        } else {
            groups[it->second].indices.push_back(i);
        }
    }

    for (ProvenanceGroup& g : groups) {
        g.label = format_group_label(g.indices.size(), g.app, g.verb);
    }
    if (!unattributed.empty()) {
        ProvenanceGroup g;
        g.label = format_group_label(unattributed.size(), {}, {});
        g.indices = std::move(unattributed);
        groups.push_back(std::move(g));
    }
    return groups;
}

std::string ShelfModel::Summary() const {
    if (items_.empty()) return {};

    const std::vector<ProvenanceGroup> groups = GroupedByProvenance();
    size_t attributed_groups = 0;
    const ProvenanceGroup* first_attributed = nullptr;
    for (const ProvenanceGroup& g : groups) {
        if (!g.app.empty() || !g.verb.empty()) {
            if (!first_attributed) first_attributed = &g;
            ++attributed_groups;
        }
    }

    if (attributed_groups == 1 && groups.size() == 1) {
        return first_attributed->label;
    }

    const std::string base = std::to_string(items_.size()) +
                             (items_.size() == 1 ? " staged item" : " staged items");
    if (attributed_groups == 1) {
        return base + " · " + first_attributed->label;
    }
    if (attributed_groups > 1) {
        return base + " · " + std::to_string(attributed_groups) + " sources";
    }
    return base;
}

}  // namespace ui
}  // namespace aurora
