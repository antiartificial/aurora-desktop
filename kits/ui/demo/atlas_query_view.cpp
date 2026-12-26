#include "atlas_query_view.h"

#include "../text_util.h"

#include <BusClient.h>

#include <algorithm>
#include <set>

namespace atlas {
namespace {

std::string basename_of(const std::string& path) {
    if (path.empty()) return {};
    size_t end = path.size();
    while (end > 1 && path[end - 1] == '/') --end;
    const size_t slash = path.find_last_of('/', end - 1);
    if (slash == std::string::npos) return path.substr(0, end);
    if (end == 1 && path[0] == '/') return "/";
    return path.substr(slash + 1, end - slash - 1);
}

std::string parse_viewer_string(const Json& reply) {
    const Json* v = reply.get("viewer");
    if (!v) return {};
    if (v->type() == Json::String) return v->asString();
    if (v->isObject()) {
        const std::string id = v->getString("id");
        if (!id.empty()) return id;
        const std::string kind = v->getString("kind");
        const std::string domain = v->getString("domain");
        if (!kind.empty() && !domain.empty()) return kind + ":" + domain;
        if (!kind.empty()) return kind;
        if (!domain.empty()) return domain;
        return v->getString("rule");
    }
    return {};
}

std::string format_app_verb(const std::string& app, const std::string& verb) {
    if (app.empty() && verb.empty()) return "Unknown";
    if (verb.empty()) return app;
    if (app.empty()) return verb;
    return app + " \xc2\xb7 " + verb;
}

std::string extract_bus_error(const Json& payload, const char* fallback) {
    if (payload.isObject()) {
        const std::string msg = payload.getString("message");
        if (!msg.empty()) return msg;
        const std::string err = payload.getString("error");
        if (!err.empty()) return err;
        const std::string code = payload.getString("code");
        if (!code.empty()) return code;
    }
    return fallback ? std::string(fallback) : std::string("index request failed");
}

void append_unique_strings(const Json* arr, std::vector<std::string>* out) {
    if (!arr || !arr->isArray()) return;
    std::set<std::string> seen(out->begin(), out->end());
    for (const Json& item : arr->items()) {
        if (item.type() != Json::String) continue;
        const std::string& val = item.asString();
        if (!val.empty() && seen.insert(val).second) out->push_back(val);
    }
}

}  // namespace

std::string QueryHitRow::exists_label() const {
    if (!exists_known) return "Unknown";
    return exists ? "Yes" : "Missing";
}

std::string LineageInfo::FormatSummary() const {
    std::string out;
    out += "File: " + aurora::ui::visible_text_controls(file) + "\n";
    if (!viewer.empty()) {
        out += "View: " + aurora::ui::visible_text_controls(viewer) + "\n";
    }
    out += "Versions (" + std::to_string(versions.size()) + "):\n";
    if (versions.empty()) {
        out += "  (no visible provenance versions)\n";
    } else {
        for (const QueryHitRow& v : versions) {
            out += "  #" + std::to_string(v.seq) + " " +
                   aurora::ui::visible_text_controls(v.app_verb);
            if (!v.timestamp.empty()) {
                out += " @ " + aurora::ui::visible_text_controls(v.timestamp);
            }
            out += "\n";
        }
    }
    out += "Derived from (" + std::to_string(derived_from.size()) + "):\n";
    if (derived_from.empty()) {
        out += "  (none recorded)\n";
    } else {
        for (const std::string& p : derived_from) {
            out += "  " + aurora::ui::visible_text_controls(p) + "\n";
        }
    }
    out += "Used in (" + std::to_string(used_in.size()) + "):\n";
    if (used_in.empty()) {
        out += "  (none recorded)\n";
    } else {
        for (const std::string& p : used_in) {
            out += "  " + aurora::ui::visible_text_controls(p) + "\n";
        }
    }
    return out;
}

BusIndexTransport::BusIndexTransport(std::string socket_path)
    : socket_path_(std::move(socket_path)) {}

IndexCallResult BusIndexTransport::Call(const std::string& verb, const Json& payload,
                                        int timeout_ms) {
    IndexCallResult out;
    BusClient client;
    const char* sock = socket_path_.empty() ? nullptr : socket_path_.c_str();
    if (client.Connect(sock) != B_OK) {
        out.error = "Index service is unavailable";
        return out;
    }
    BusEnvelope req;
    req.kind = "request";
    req.to = "index";
    req.verb = verb;
    req.payload = payload;
    BusEnvelope rep;
    const bigtime_t timeout_us = static_cast<bigtime_t>(std::max(100, timeout_ms)) * 1000LL;
    const status_t rc = client.Call(req, &rep, timeout_us);
    if (rc != B_OK) {
        out.error = extract_bus_error(rep.payload, rc == B_TIMED_OUT ? "index request timed out"
                                                                     : "index request failed");
        out.payload = std::move(rep.payload);
        return out;
    }
    out.ok = true;
    out.payload = std::move(rep.payload);
    return out;
}

std::vector<SavedQueryInfo> ParseQueriesReply(const Json& reply) {
    std::vector<SavedQueryInfo> out;
    if (!reply.isObject()) return out;
    const Json* queries = reply.get("queries");
    if (!queries || !queries->isArray()) return out;
    for (const Json& q : queries->items()) {
        if (!q.isObject()) continue;
        SavedQueryInfo info;
        info.name = q.getString("name");
        if (info.name.empty()) continue;
        info.title = q.getString("title");
        info.error = q.getString("error");
        out.push_back(std::move(info));
    }
    return out;
}

QueryHitRow ParseHit(const Json& hit) {
    QueryHitRow row;
    if (!hit.isObject()) return row;
    if (const Json* seq = hit.get("seq")) row.seq = seq->asInt();
    row.file = hit.getString("file");
    row.name = basename_of(row.file);
    row.app = hit.getString("app");
    row.verb = hit.getString("verb");
    row.app_verb = format_app_verb(row.app, row.verb);
    row.timestamp = hit.getString("record_ts");
    if (row.timestamp.empty()) row.timestamp = hit.getString("observed_at");
    if (row.timestamp.empty()) row.timestamp = hit.getString("bus_ts");
    row.mime = hit.getString("mime");
    if (const Json* attested = hit.get("domain_attested")) {
        row.domain_attested = attested->type() == Json::Bool && attested->asBool();
    }
    append_unique_strings(hit.get("inputs"), &row.inputs);

    const Json* obs = hit.get("exists_now");
    if (!obs || !obs->isObject()) obs = hit.get("observed");
    if (obs && obs->isObject()) {
        if (const Json* ex = obs->get("exists"); ex && ex->type() == Json::Bool) {
            row.exists_known = true;
            row.exists = ex->asBool();
        }
        if (const Json* sz = obs->get("size")) row.size = sz->asInt();
    } else if (const Json* ex = hit.get("exists"); ex && ex->type() == Json::Bool) {
        row.exists_known = true;
        row.exists = ex->asBool();
    }
    return row;
}

QueryRunResult ParseRunReply(const Json& reply) {
    QueryRunResult out;
    if (!reply.isObject()) return out;
    if (const Json* q = reply.get("query"); q && q->isObject()) {
        out.query_name = q->getString("name");
        out.query_title = q->getString("title");
    }
    if (const Json* as_of = reply.get("as_of_seq")) out.as_of_seq = as_of->asInt();
    if (const Json* total = reply.get("total")) out.total = total->asInt();
    if (const Json* trunc = reply.get("truncated")) {
        out.truncated = trunc->type() == Json::Bool && trunc->asBool();
    }
    out.viewer = parse_viewer_string(reply);
    if (const Json* hits = reply.get("hits"); hits && hits->isArray()) {
        for (const Json& h : hits->items()) {
            QueryHitRow row = ParseHit(h);
            if (!row.file.empty()) out.hits.push_back(std::move(row));
        }
    }
    if (out.total == 0 && !out.hits.empty()) out.total = static_cast<int64_t>(out.hits.size());
    return out;
}

QueryNextResult ParseNextReply(const Json& reply) {
    QueryNextResult out;
    if (!reply.isObject()) return out;
    if (const Json* as_of = reply.get("as_of_seq")) out.as_of_seq = as_of->asInt();
    out.viewer = parse_viewer_string(reply);
    if (const Json* hits = reply.get("hits"); hits && hits->isArray()) {
        for (const Json& h : hits->items()) {
            QueryHitRow row = ParseHit(h);
            if (!row.file.empty()) out.hits.push_back(std::move(row));
        }
    }
    return out;
}

LineageInfo ParseShowReply(const std::string& file, const Json& reply) {
    LineageInfo info;
    info.file = file;
    if (!reply.isObject()) return info;
    info.viewer = parse_viewer_string(reply);
    if (const Json* versions = reply.get("versions"); versions && versions->isArray()) {
        for (const Json& v : versions->items()) {
            QueryHitRow row = ParseHit(v);
            if (!row.file.empty() || !row.app.empty() || row.seq > 0) {
                info.versions.push_back(std::move(row));
            }
        }
    }
    append_unique_strings(reply.get("derived_from"), &info.derived_from);
    if (info.derived_from.empty() && !info.versions.empty()) {
        // index.show@v1 carries inputs on each version entry; expose the newest version's inputs
        // as derived_from when the top-level derived_from field is omitted.
        const QueryHitRow& newest = info.versions.back();
        info.derived_from = newest.inputs;
    }
    append_unique_strings(reply.get("used_in"), &info.used_in);
    return info;
}

bool QueryViewModel::RefreshQueries(IndexTransport& transport) {
    const IndexCallResult res = transport.Call("index.queries@v1", Json::MakeObject());
    if (!res.ok) {
        last_error_ = res.error.empty() ? "Failed to list saved queries" : res.error;
        return false;
    }
    last_error_.clear();
    ApplyQueries(res.payload);
    return true;
}

bool QueryViewModel::RunQuery(IndexTransport& transport, const std::string& name) {
    if (name.empty()) {
        last_error_ = "Query name is empty";
        return false;
    }
    Json payload = Json::MakeObject();
    payload.set("name", Json::MakeString(name));
    const IndexCallResult res = transport.Call("index.run@v1", payload);
    if (!res.ok) {
        last_error_ = res.error.empty() ? "Failed to run query" : res.error;
        return false;
    }
    last_error_.clear();
    ApplyRun(res.payload);
    if (active_query_.empty()) active_query_ = name;
    if (active_title_.empty()) active_title_ = active_query_;
    return true;
}

bool QueryViewModel::PollNext(IndexTransport& transport, int wait_ms) {
    if (active_query_.empty()) return false;
    Json payload = Json::MakeObject();
    payload.set("name", Json::MakeString(active_query_));
    payload.set("after", Json::MakeInt(as_of_seq_));
    payload.set("wait_ms", Json::MakeInt(std::clamp(wait_ms, 0, 25000)));
    const int timeout_ms = std::max(5000, std::clamp(wait_ms, 0, 25000) + 5000);
    const IndexCallResult res = transport.Call("index.next@v1", payload, timeout_ms);
    if (!res.ok) {
        last_error_ = res.error.empty() ? "Live query poll failed" : res.error;
        return false;
    }
    last_error_.clear();
    ApplyNext(res.payload);
    return true;
}

bool QueryViewModel::LoadLineage(IndexTransport& transport, const std::string& file,
                                 LineageInfo* out) {
    if (!out || file.empty()) return false;
    Json payload = Json::MakeObject();
    payload.set("file", Json::MakeString(file));
    const IndexCallResult res = transport.Call("index.show@v1", payload);
    if (!res.ok) {
        last_error_ = res.error.empty() ? "Failed to inspect lineage" : res.error;
        return false;
    }
    last_error_.clear();
    *out = ParseShowReply(file, res.payload);
    return true;
}

void QueryViewModel::ApplyQueries(const Json& reply) {
    queries_ = ParseQueriesReply(reply);
    const std::string v = parse_viewer_string(reply);
    if (!v.empty()) viewer_ = v;
}

void QueryViewModel::ApplyRun(const Json& reply) {
    QueryRunResult parsed = ParseRunReply(reply);
    active_query_ = parsed.query_name;
    active_title_ = !parsed.query_title.empty() ? parsed.query_title : parsed.query_name;
    viewer_ = parsed.viewer;
    as_of_seq_ = parsed.as_of_seq;
    total_ = parsed.total;
    truncated_ = parsed.truncated;
    rows_.clear();

    // Deduplicate initial hits by path, retaining the highest seq per file.
    for (QueryHitRow& hit : parsed.hits) {
        auto it = std::find_if(rows_.begin(), rows_.end(),
                               [&](const QueryHitRow& r) { return r.file == hit.file; });
        if (it == rows_.end()) {
            rows_.push_back(std::move(hit));
        } else if (hit.seq >= it->seq) {
            *it = std::move(hit);
        }
    }
    Resort();
}

size_t QueryViewModel::ApplyNext(const Json& reply) {
    QueryNextResult parsed = ParseNextReply(reply);
    if (!parsed.viewer.empty()) viewer_ = parsed.viewer;
    if (parsed.as_of_seq > as_of_seq_) as_of_seq_ = parsed.as_of_seq;

    size_t changed = 0;
    for (QueryHitRow& hit : parsed.hits) {
        if (hit.seq > as_of_seq_) as_of_seq_ = hit.seq;
        auto it = std::find_if(rows_.begin(), rows_.end(),
                               [&](const QueryHitRow& r) { return r.file == hit.file; });
        if (it == rows_.end()) {
            rows_.push_back(std::move(hit));
            ++total_;
            ++changed;
        } else if (hit.seq > it->seq) {
            *it = std::move(hit);
            ++changed;
        }
    }
    if (changed > 0) Resort();
    return changed;
}

void QueryViewModel::Clear() {
    active_query_.clear();
    active_title_.clear();
    as_of_seq_ = 0;
    total_ = 0;
    truncated_ = false;
    last_error_.clear();
    rows_.clear();
}

void QueryViewModel::Sort(int col, bool ascending) {
    if (col < 0 || col >= kQueryColCount) return;
    sort_col_ = col;
    sort_asc_ = ascending;
    Resort();
}

void QueryViewModel::Resort() {
    const int col = sort_col_;
    const bool asc = sort_asc_;
    std::stable_sort(rows_.begin(), rows_.end(), [&](const QueryHitRow& a, const QueryHitRow& b) {
        int cmp = 0;
        switch (col) {
            case kQueryColName:
                cmp = a.name.compare(b.name);
                break;
            case kQueryColAppVerb:
                cmp = a.app_verb.compare(b.app_verb);
                break;
            case kQueryColPath:
                cmp = a.file.compare(b.file);
                break;
            case kQueryColTimestamp:
                cmp = a.timestamp.compare(b.timestamp);
                if (cmp == 0) cmp = (a.seq < b.seq) ? -1 : (a.seq > b.seq ? 1 : 0);
                break;
            case kQueryColExists: {
                const int ea = a.exists_known ? (a.exists ? 2 : 1) : 0;
                const int eb = b.exists_known ? (b.exists ? 2 : 1) : 0;
                cmp = (ea < eb) ? -1 : (ea > eb ? 1 : 0);
                break;
            }
            default:
                break;
        }
        if (cmp == 0) cmp = a.file.compare(b.file);
        return asc ? (cmp < 0) : (cmp > 0);
    });
}

const char* QueryViewModel::ColumnTitle(int col) {
    switch (col) {
        case kQueryColName: return "Name";
        case kQueryColAppVerb: return "App / Verb";
        case kQueryColPath: return "Path";
        case kQueryColTimestamp: return "Timestamp";
        case kQueryColExists: return "Exists";
        default: return "";
    }
}

std::string QueryViewModel::CellText(const QueryHitRow& row, int col) {
    switch (col) {
        case kQueryColName: return aurora::ui::visible_text_controls(row.name);
        case kQueryColAppVerb: return aurora::ui::visible_text_controls(row.app_verb);
        case kQueryColPath: return aurora::ui::visible_text_controls(row.file);
        case kQueryColTimestamp: return aurora::ui::visible_text_controls(row.timestamp);
        case kQueryColExists: return row.exists_label();
        default: return {};
    }
}

}  // namespace atlas
