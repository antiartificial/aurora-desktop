// Pure multi-tab workspace model for Atlas.
//
// Supports both folder tabs (path, history/forward stacks, filter, view mode, selection) and
// saved-query tabs (query name, title, live cursor as_of_seq). Always preserves at least one tab
// and exposes ShowTabBar() == (Count() > 1) so the default single-tab layout stays untouched.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace atlas {

enum class TabKind {
    Folder,
    Query,
};

struct TabState {
    uint64_t id = 0;
    TabKind kind = TabKind::Folder;

    // Folder tab state.
    std::string path;
    std::vector<std::string> history;
    std::vector<std::string> forward;
    std::string filter;
    int view_mode = 0;  // 0 list, 1 icons, 2 masonry
    std::vector<std::string> selection;
    std::string cursor_identity;

    // Saved-query tab state.
    std::string query_name;
    std::string query_title;
    int64_t as_of_seq = 0;
};

class TabModel {
public:
    explicit TabModel(const std::string& initial_path = "/", int initial_view_mode = 0);

    size_t NewFolderTab(const std::string& path, int view_mode = 0, bool activate = true);
    size_t NewQueryTab(const std::string& query_name, const std::string& query_title = "",
                       int64_t as_of_seq = 0, bool activate = true);

    // Closes the tab at `index`. Refuses and returns false if only 1 tab remains or index is out
    // of range.
    bool CloseTab(size_t index);
    bool CloseActiveTab();

    bool ActivateTab(size_t index);
    size_t NextTab();
    size_t PrevTab();

    size_t Count() const { return tabs_.size(); }
    bool ShowTabBar() const { return tabs_.size() > 1; }
    size_t ActiveIndex() const { return active_; }

    const TabState& Active() const { return tabs_[active_]; }
    TabState& Active() { return tabs_[active_]; }

    const TabState& At(size_t index) const { return tabs_[index]; }
    TabState& At(size_t index) { return tabs_[index]; }
    const std::vector<TabState>& Tabs() const { return tabs_; }

    static std::string FormatTabTitle(const TabState& tab, const std::string& home_path = "");
    std::string TitleAt(size_t index, const std::string& home_path = "") const;

private:
    uint64_t next_id_ = 1;
    std::vector<TabState> tabs_;
    size_t active_ = 0;
};

}  // namespace atlas
