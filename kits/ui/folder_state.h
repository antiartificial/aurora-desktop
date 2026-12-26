#pragma once

#include "../include/bus/BusJson.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace aurora::ui::folder_state {

inline uint64_t last_used(const Json& value) {
    const Json* stamp = value.isObject() ? value.get("last_used") : nullptr;
    return stamp && stamp->asInt() > 0 ? static_cast<uint64_t>(stamp->asInt()) : 0;
}

// Merge per-folder records by their persisted recency. Each window serializes its local state,
// while `disk` may contain newer edits from another live window. A local record wins only when it
// carries a newer stamp; the output is bounded by both folder count and serialized size.
inline Json MergeRecent(const Json& local, const Json& disk, size_t max_folders, size_t max_bytes) {
    Json merged = Json::MakeObject();
    if (disk.isObject())
        for (const auto& entry : disk.members()) merged.set(entry.first, entry.second);
    if (local.isObject()) {
        for (const auto& entry : local.members()) {
            const Json* previous = merged.get(entry.first);
            // Equality does not establish that this window's in-memory copy is newer. Preserve
            // the serialized record on ties so a stale window cannot replace an equally stamped
            // edit made by another window.
            if (!previous || last_used(entry.second) > last_used(*previous))
                merged.set(entry.first, entry.second);
        }
    }

    std::vector<std::pair<std::string, Json>> ordered(merged.members().begin(), merged.members().end());
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return last_used(a.second) > last_used(b.second);
    });

    Json out = Json::MakeObject();
    size_t encoded = 0;
    for (const auto& entry : ordered) {
        if (out.members().size() >= max_folders) break;
        Json one = Json::MakeObject();
        one.set(entry.first, entry.second);
        const size_t cost = one.Dump().size() - 2; // exclude the temporary object's braces
        const size_t separators = out.members().empty() ? 0 : 1;
        if (encoded + separators + cost + 16 > max_bytes) continue; // outer JSON envelope
        out.set(entry.first, entry.second);
        encoded += separators + cost;
    }
    return out;
}

inline std::vector<std::string> MergeBookmarks(const std::vector<std::string>& base,
                                               const std::vector<std::string>& local,
                                               const std::vector<std::string>& disk) {
    const std::set<std::string> base_set(base.begin(), base.end());
    const std::set<std::string> local_set(local.begin(), local.end());
    std::vector<std::string> merged;
    for (const auto& bookmark : disk) {
        if (!base_set.count(bookmark) &&
            std::find(merged.begin(), merged.end(), bookmark) == merged.end())
            merged.push_back(bookmark); // additions made by another live window
    }
    for (const auto& bookmark : local)
        if (std::find(merged.begin(), merged.end(), bookmark) == merged.end())
            merged.push_back(bookmark);
    merged.erase(std::remove_if(merged.begin(), merged.end(), [&](const std::string& bookmark) {
        return base_set.count(bookmark) && !local_set.count(bookmark);
    }), merged.end());
    return merged;
}

} // namespace aurora::ui::folder_state
