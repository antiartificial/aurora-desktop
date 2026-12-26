#include "atlas_tabs.h"

#include "../text_util.h"

namespace atlas {
namespace {

constexpr size_t kMaxTabTitleBytes = 64;

std::string bound_title(const std::string& raw) {
    std::string clean = aurora::ui::visible_text_controls(raw);
    if (clean.size() <= kMaxTabTitleBytes) return clean;
    const size_t cut = aurora::ui::utf8_back(clean, kMaxTabTitleBytes);
    clean.resize(cut);
    clean += "\xe2\x80\xa6";
    return clean;
}

}  // namespace

TabModel::TabModel(const std::string& initial_path, int initial_view_mode) {
    TabState tab;
    tab.id = next_id_++;
    tab.kind = TabKind::Folder;
    tab.path = initial_path.empty() ? "/" : initial_path;
    tab.view_mode = initial_view_mode;
    tabs_.push_back(std::move(tab));
    active_ = 0;
}

size_t TabModel::NewFolderTab(const std::string& path, int view_mode, bool activate) {
    TabState tab;
    tab.id = next_id_++;
    tab.kind = TabKind::Folder;
    tab.path = path.empty() ? "/" : path;
    tab.view_mode = view_mode;
    tabs_.push_back(std::move(tab));
    const size_t idx = tabs_.size() - 1;
    if (activate) active_ = idx;
    return idx;
}

size_t TabModel::NewQueryTab(const std::string& query_name, const std::string& query_title,
                             int64_t as_of_seq, bool activate) {
    TabState tab;
    tab.id = next_id_++;
    tab.kind = TabKind::Query;
    tab.query_name = query_name;
    tab.query_title = query_title;
    tab.as_of_seq = as_of_seq;
    tabs_.push_back(std::move(tab));
    const size_t idx = tabs_.size() - 1;
    if (activate) active_ = idx;
    return idx;
}

bool TabModel::CloseTab(size_t index) {
    if (tabs_.size() <= 1 || index >= tabs_.size()) return false;
    tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(index));
    if (active_ >= tabs_.size()) {
        active_ = tabs_.size() - 1;
    } else if (index < active_) {
        --active_;
    }
    return true;
}

bool TabModel::CloseActiveTab() {
    return CloseTab(active_);
}

bool TabModel::ActivateTab(size_t index) {
    if (index >= tabs_.size()) return false;
    active_ = index;
    return true;
}

size_t TabModel::NextTab() {
    if (tabs_.empty()) return 0;
    active_ = (active_ + 1) % tabs_.size();
    return active_;
}

size_t TabModel::PrevTab() {
    if (tabs_.empty()) return 0;
    active_ = (active_ + tabs_.size() - 1) % tabs_.size();
    return active_;
}

std::string TabModel::FormatTabTitle(const TabState& tab, const std::string& home_path) {
    if (tab.kind == TabKind::Query) {
        const std::string& label = !tab.query_title.empty() ? tab.query_title : tab.query_name;
        if (label.empty()) return "Saved query";
        return bound_title("Query: " + label);
    }
    if (!home_path.empty() && tab.path == home_path) return "Home";
    if (tab.path.empty() || tab.path == "/") return "Filesystem";
    size_t end = tab.path.size();
    while (end > 1 && tab.path[end - 1] == '/') --end;
    const size_t slash = tab.path.find_last_of('/', end - 1);
    const std::string leaf = (slash == std::string::npos)
                                 ? tab.path.substr(0, end)
                                 : tab.path.substr(slash + 1, end - slash - 1);
    return bound_title(leaf.empty() ? "Filesystem" : leaf);
}

std::string TabModel::TitleAt(size_t index, const std::string& home_path) const {
    if (index >= tabs_.size()) return {};
    return FormatTabTitle(tabs_[index], home_path);
}

}  // namespace atlas
