#include "atlas_column_dispatch.h"

#include "../text_util.h"

#include <algorithm>
#include <set>

namespace atlas {
namespace {

std::string trim_trailing_newlines(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

bool extract_cell_string(const Json& obj, std::string* out, bool* known_out) {
    if (!obj.isObject()) return false;
    if (const Json* known = obj.get("known")) {
        if (known->type() == Json::Bool && !known->asBool()) {
            *known_out = false;
            return true;
        }
    }
    const char* keys[] = {"value", "text", "summary", "stdout", "output"};
    for (const char* k : keys) {
        const Json* v = obj.get(k);
        if (v && v->type() == Json::String) {
            *out = trim_trailing_newlines(v->asString());
            *known_out = !out->empty();
            return true;
        }
    }
    if (const Json* result = obj.get("result")) {
        if (result->type() == Json::String) {
            *out = trim_trailing_newlines(result->asString());
            *known_out = !out->empty();
            return true;
        }
        if (result->isObject()) {
            return extract_cell_string(*result, out, known_out);
        }
    }
    return false;
}

}  // namespace

std::string SanitizeColumnCell(const std::string& raw, size_t max_bytes) {
    std::string text = aurora::ui::visible_text_controls(raw);
    if (max_bytes == 0) return {};
    if (text.size() <= max_bytes) return text;
    const size_t cut = aurora::ui::utf8_back(text, max_bytes);
    text.resize(cut);
    text += "\xe2\x80\xa6";
    return text;
}

ColumnDispatcher::ColumnDispatcher(std::vector<ProviderColumn> columns) {
    SetColumns(std::move(columns));
}

void ColumnDispatcher::SetColumns(std::vector<ProviderColumn> columns) {
    std::lock_guard<std::mutex> lock(mu_);
    columns_ = std::move(columns);
    visible_.clear();
    for (const ProviderColumn& col : columns_) {
        visible_[col.key()] = false;
    }
    cache_.clear();
    pending_.clear();
    ++generation_;
}

std::vector<ProviderColumn> ColumnDispatcher::AllColumns() const {
    std::lock_guard<std::mutex> lock(mu_);
    return columns_;
}

std::vector<ProviderColumn> ColumnDispatcher::ActiveColumns() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<ProviderColumn> out;
    for (const ProviderColumn& col : columns_) {
        const auto it = visible_.find(col.key());
        if (it != visible_.end() && it->second) out.push_back(col);
    }
    return out;
}

bool ColumnDispatcher::FindColumn(const std::string& col_key, ProviderColumn* out) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const ProviderColumn& col : columns_) {
        if (col.key() == col_key) {
            if (out) *out = col;
            return true;
        }
    }
    return false;
}

bool ColumnDispatcher::SetVisible(const std::string& col_key, bool visible) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = visible_.find(col_key);
    if (it == visible_.end()) return false;
    it->second = visible;
    return true;
}

bool ColumnDispatcher::IsVisible(const std::string& col_key) const {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = visible_.find(col_key);
    return it != visible_.end() && it->second;
}

size_t ColumnDispatcher::VisibleCount() const {
    std::lock_guard<std::mutex> lock(mu_);
    size_t n = 0;
    for (const auto& [k, v] : visible_) {
        (void)k;
        if (v) ++n;
    }
    return n;
}

void ColumnDispatcher::SetDirectory(const std::string& dir_path) {
    std::lock_guard<std::mutex> lock(mu_);
    directory_ = dir_path;
    ++generation_;
    cache_.clear();
    pending_.clear();
}

std::string ColumnDispatcher::Directory() const {
    std::lock_guard<std::mutex> lock(mu_);
    return directory_;
}

uint64_t ColumnDispatcher::Generation() const {
    std::lock_guard<std::mutex> lock(mu_);
    return generation_;
}

ColumnCellLookup ColumnDispatcher::Lookup(const std::string& col_key,
                                          const std::string& path) const {
    std::lock_guard<std::mutex> lock(mu_);
    const CacheKey key{col_key, path};
    const auto cached = cache_.find(key);
    if (cached != cache_.end()) {
        return ColumnCellLookup{ColumnCellState::Cached, cached->second};
    }
    if (pending_.count(key)) {
        return ColumnCellLookup{ColumnCellState::Pending, "Checking\xe2\x80\xa6"};
    }
    return ColumnCellLookup{ColumnCellState::Missing, ""};
}

std::vector<std::string> ColumnDispatcher::PrepareBatch(const std::string& col_key,
                                                        const std::vector<std::string>& paths,
                                                        uint64_t* out_generation) {
    std::lock_guard<std::mutex> lock(mu_);
    if (out_generation) *out_generation = generation_;
    const auto vis = visible_.find(col_key);
    if (vis == visible_.end()) return {};

    std::vector<std::string> batch;
    std::set<std::string> seen;
    for (const std::string& path : paths) {
        if (path.empty()) continue;
        if (!seen.insert(path).second) continue;
        const CacheKey key{col_key, path};
        if (cache_.count(key) || pending_.count(key)) continue;
        pending_[key] = generation_;
        batch.push_back(path);
        if (batch.size() >= kMaxColumnBatchPaths) break;
    }
    return batch;
}

void ColumnDispatcher::CancelPending(const std::string& col_key, uint64_t generation,
                                     const std::vector<std::string>& paths) {
    std::lock_guard<std::mutex> lock(mu_);
    for (const std::string& path : paths) {
        const auto it = pending_.find(CacheKey{col_key, path});
        if (it != pending_.end() && it->second == generation) pending_.erase(it);
    }
}

bool ColumnDispatcher::CompleteBatch(const std::string& col_key, uint64_t generation,
                                     const std::vector<std::string>& requested_paths,
                                     const std::map<std::string, std::string>& results) {
    std::lock_guard<std::mutex> lock(mu_);
    bool updated = false;
    for (const std::string& path : requested_paths) {
        const CacheKey key{col_key, path};
        const auto it = pending_.find(key);
        if (it != pending_.end() && it->second == generation) pending_.erase(it);
        if (generation == generation_) {
            const auto found = results.find(path);
            cache_[key] = found != results.end() ? found->second : std::string("Unavailable");
            updated = true;
        }
    }
    return updated;
}

bool ColumnDispatcher::IsProvenanceColumn(const ProviderColumn& column) {
    return column.col.verb == kProvenanceColumnVerb;
}

std::map<std::string, std::string> ColumnDispatcher::ExecuteBatch(
    ColumnTransport& transport, const ProviderColumn& column,
    const std::vector<std::string>& paths) {
    std::map<std::string, std::string> values;
    if (paths.empty()) return values;

    if (IsProvenanceColumn(column)) {
        Json request_paths = Json::MakeArray();
        for (const std::string& path : paths) request_paths.push(Json::MakeString(path));
        Json payload = Json::MakeObject();
        payload.set("paths", std::move(request_paths));

        const ColumnCallResult res = transport.Call("registry", column.col.verb, payload);
        if (res.ok && res.payload.isObject()) {
            const Json* descriptions = res.payload.get("descriptions");
            if (descriptions && descriptions->isArray() &&
                descriptions->items().size() == paths.size()) {
                for (size_t i = 0; i < paths.size(); ++i) {
                    const Json& item = descriptions->items()[i];
                    std::string text = "Unknown";
                    const Json* known = item.get("known");
                    if (known && known->type() == Json::Bool && known->asBool()) {
                        const std::string app = item.getString("app");
                        const std::string verb = item.getString("verb");
                        text = app.empty() ? "Recorded" : app;
                        if (!verb.empty()) text += " \xc2\xb7 " + verb;
                        text = SanitizeColumnCell(text);
                    }
                    values.emplace(paths[i], std::move(text));
                }
                return values;
            }
        }
        for (const std::string& path : paths) values.emplace(path, "Unavailable");
        return values;
    }

    // Third-party read-only column verb: invoke through registry.invoke@v1 per path so
    // grants, isolation, and manifest policy stay on the single execution boundary.
    for (const std::string& path : paths) {
        Json payload = Json::MakeObject();
        payload.set("app", Json::MakeString(column.app_id));
        payload.set("verb", Json::MakeString(column.col.verb));
        payload.set("input", Json::MakeString(path));

        const ColumnCallResult res = transport.Call("registry", "registry.invoke@v1", payload);
        if (!res.ok || !res.payload.isObject()) {
            values.emplace(path, "Unavailable");
            continue;
        }
        const Json* ok_flag = res.payload.get("ok");
        if (ok_flag && ok_flag->type() == Json::Bool && !ok_flag->asBool()) {
            values.emplace(path, "Unavailable");
            continue;
        }
        std::string extracted;
        bool known = false;
        if (!extract_cell_string(res.payload, &extracted, &known)) {
            values.emplace(path, "Unknown");
        } else if (!known) {
            values.emplace(path, "Unknown");
        } else {
            values.emplace(path, SanitizeColumnCell(extracted));
        }
    }
    return values;
}

size_t ColumnDispatcher::FetchSync(ColumnTransport& transport, const std::string& col_key,
                                   const std::vector<std::string>& paths) {
    ProviderColumn col;
    if (!FindColumn(col_key, &col)) return 0;
    uint64_t generation = 0;
    const std::vector<std::string> batch = PrepareBatch(col_key, paths, &generation);
    if (batch.empty()) return 0;
    const std::map<std::string, std::string> results = ExecuteBatch(transport, col, batch);
    CompleteBatch(col_key, generation, batch, results);
    return batch.size();
}

}  // namespace atlas
