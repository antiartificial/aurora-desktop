#include "selection.h"

#include <algorithm>
#include <unordered_set>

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

}  // namespace

std::vector<std::string> Selection::Paths() const {
    std::vector<std::string> out;
    out.reserve(items.size());
    for (const SelectionItem& item : items) out.push_back(item.path);
    return out;
}

const SelectionItem* Selection::Single() const {
    return items.size() == 1 ? &items.front() : nullptr;
}

bool Selection::ContainsPath(const std::string& path) const {
    if (path.empty()) return false;
    return std::any_of(items.begin(), items.end(),
                       [&](const SelectionItem& item) { return item.path == path; });
}

void Selection::SelectOnly(int index, SelectionItem item) {
    items.clear();
    if (index < 0 || item.path.empty()) {
        anchor = -1;
        cursor = -1;
        return;
    }
    items.push_back(std::move(item));
    anchor = index;
    cursor = index;
}

bool Selection::Toggle(int index, SelectionItem item) {
    cursor = index;
    if (index < 0 || item.path.empty()) return false;

    const auto it = std::find_if(items.begin(), items.end(),
                                 [&](const SelectionItem& cur) { return cur.path == item.path; });
    if (it != items.end()) {
        items.erase(it);
        if (items.empty()) anchor = -1;
        return false;
    }
    items.push_back(std::move(item));
    anchor = index;
    return true;
}

void Selection::ExtendRange(int to_index, const std::function<SelectionItem(int)>& resolver) {
    if (to_index < 0 || !resolver) return;
    if (anchor < 0) anchor = cursor >= 0 ? cursor : to_index;

    const int lo = std::min(anchor, to_index);
    const int hi = std::max(anchor, to_index);

    std::vector<SelectionItem> next;
    next.reserve(static_cast<size_t>(hi - lo + 1));
    std::unordered_set<std::string> seen;
    seen.reserve(static_cast<size_t>(hi - lo + 1));

    for (int i = lo; i <= hi; ++i) {
        SelectionItem resolved = resolver(i);
        if (resolved.path.empty()) continue;
        if (!seen.insert(resolved.path).second) continue;
        next.push_back(std::move(resolved));
    }

    items = std::move(next);
    cursor = to_index;
}

void Selection::Clear() {
    items.clear();
    anchor = -1;
    cursor = -1;
}

std::string Selection::Summary() const {
    if (items.empty()) return {};
    if (items.size() == 1) {
        if (!items[0].name.empty()) return items[0].name;
        return basename_of(items[0].path);
    }
    return std::to_string(items.size()) + " items";
}

}  // namespace ui
}  // namespace aurora
