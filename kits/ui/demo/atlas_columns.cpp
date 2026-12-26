#include "atlas_columns.h"

#include <algorithm>
#include <set>
#include <utility>

namespace atlas {
namespace {

// A declared title is used only if it is short enough to draw in a header. Too long is treated the
// same as absent rather than truncated here, because the list already elides a header it cannot
// fit and a title cut twice reads worse than the fallback the renderer chose.
std::string usable_title(const Json& column) {
    const std::string title = column.getString("title");
    if (title.empty() || title.size() > kMaxTitleChars) return "";
    return title;
}

}  // namespace

Columns ParseAtlasColumns(const Json& app) {
    Columns out;
    const Json* columns = app.get("atlas_columns");
    if (!columns || !columns->isArray()) return out;
    for (const Json& declared : columns->items()) {
        Column c;
        c.id = declared.getString("id");
        if (c.id.empty() || c.id.size() > kMaxIdChars) continue;
        // "string" is not a default: it is the only cell type the list can render, so a column of
        // any other type is a declaration Atlas has no way to honour.
        c.type = declared.getString("type");
        if (c.type != "string") continue;
        c.verb = declared.getString("verb");
        if (c.verb.empty() || c.verb.size() > kMaxVerbChars) continue;
        const Json* width = declared.get("width");
        const double requested = width ? width->asDouble() : static_cast<double>(kDefaultWidth);
        c.width = std::clamp(static_cast<float>(requested), kMinWidth, kMaxWidth);
        c.title = usable_title(declared);
        out.push_back(std::move(c));
    }
    return out;
}

Columns ParseAtlasColumnsForApp(const Json& reply, const std::string& app_id) {
    const Json* apps = reply.get("apps");
    if (!apps || !apps->isArray()) return {};
    for (const Json& app : apps->items()) {
        if (app.getString("id") != app_id) continue;
        return ParseAtlasColumns(app);
    }
    return {};
}

std::string ProviderColumn::display_title() const {
    if (!col.title.empty()) return col.title;
    if (col.id == kProvenanceColumnId && col.verb == kProvenanceColumnVerb)
        return kProvenanceColumnTitle;
    return col.id;
}

std::vector<ProviderColumn> ParseAllAtlasColumns(const Json& reply, size_t max_columns) {
    std::vector<ProviderColumn> out;
    if (max_columns == 0) return out;
    const Json* apps = reply.get("apps");
    if (!apps || !apps->isArray()) return out;
    std::set<std::pair<std::string, std::string>> seen;
    for (const Json& app : apps->items()) {
        const std::string app_id = app.getString("id");
        if (app_id.empty() || app_id.size() > kMaxIdChars) continue;
        Columns cols = ParseAtlasColumns(app);
        for (Column& col : cols) {
            if (!seen.emplace(app_id, col.id).second) continue;
            out.push_back(ProviderColumn{app_id, std::move(col)});
            if (out.size() >= max_columns) return out;
        }
    }
    return out;
}

ProvenanceColumnConfig ProvenanceColumn(const Columns& columns) {
    ProvenanceColumnConfig out;
    for (const Column& c : columns) {
        if (c.id != kProvenanceColumnId || c.verb != kProvenanceColumnVerb) continue;
        out.provenance = true;
        out.title = c.title.empty() ? kProvenanceColumnTitle : c.title;
        out.width = c.width;
        out.verb = c.verb;
        return out;
    }
    return out;
}

}  // namespace atlas
