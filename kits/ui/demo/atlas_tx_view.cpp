#include "atlas_tx_view.h"

#include "../text_util.h"

#include <BusClient.h>

#include <algorithm>
#include <cstdio>
#include <set>

namespace atlas {
namespace {

std::string extract_bus_error(const Json& payload, const char* fallback) {
    if (payload.isObject()) {
        std::string msg = payload.getString("message");
        if (msg.empty()) msg = payload.getString("error");
        const std::string code = payload.getString("code");
        const std::string detail = payload.getString("detail");
        if (!code.empty() && msg != code) {
            msg = msg.empty() ? code : (code + ": " + msg);
        }
        if (!detail.empty() && msg.find(detail) == std::string::npos) {
            msg += (msg.empty() ? "" : " \xc2\xb7 ") + detail;
        }
        if (!msg.empty()) return msg;
    }
    return fallback ? std::string(fallback) : std::string("transaction request failed");
}

std::string format_bytes(int64_t bytes) {
    if (bytes < 0) bytes = 0;
    char buf[64];
    if (bytes < 1024) {
        std::snprintf(buf, sizeof(buf), "%lld B", static_cast<long long>(bytes));
        return buf;
    }
    const double kb = static_cast<double>(bytes) / 1024.0;
    if (kb < 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", kb);
        return buf;
    }
    const double mb = kb / 1024.0;
    if (mb < 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", mb);
        return buf;
    }
    const double gb = mb / 1024.0;
    std::snprintf(buf, sizeof(buf), "%.2f GB", gb);
    return buf;
}

int kind_rank(TxChangeKind kind) {
    switch (kind) {
        case TxChangeKind::Added: return 0;
        case TxChangeKind::Modified: return 1;
        case TxChangeKind::Deleted: return 2;
    }
    return 3;
}

bool matches_filter(TxChangeKind kind, TxFilter filter) {
    switch (filter) {
        case TxFilter::All: return true;
        case TxFilter::Added: return kind == TxChangeKind::Added;
        case TxFilter::Modified: return kind == TxChangeKind::Modified;
        case TxFilter::Deleted: return kind == TxChangeKind::Deleted;
    }
    return true;
}

}  // namespace

const char* TxChangeKindName(TxChangeKind kind) {
    switch (kind) {
        case TxChangeKind::Added: return "added";
        case TxChangeKind::Modified: return "modified";
        case TxChangeKind::Deleted: return "deleted";
    }
    return "modified";
}

const char* TxChangeBadge(TxChangeKind kind) {
    switch (kind) {
        case TxChangeKind::Added: return "A";
        case TxChangeKind::Modified: return "M";
        case TxChangeKind::Deleted: return "D";
    }
    return "?";
}

bool ParseTxChangeKind(const std::string& raw, TxChangeKind* out) {
    if (raw == "added") {
        if (out) *out = TxChangeKind::Added;
        return true;
    }
    if (raw == "modified") {
        if (out) *out = TxChangeKind::Modified;
        return true;
    }
    if (raw == "deleted") {
        if (out) *out = TxChangeKind::Deleted;
        return true;
    }
    return false;
}

const char* TxStatusName(TxStatus status) {
    switch (status) {
        case TxStatus::Idle: return "idle";
        case TxStatus::Open: return "open";
        case TxStatus::Committed: return "committed";
        case TxStatus::Discarded: return "discarded";
        case TxStatus::Error: return "error";
    }
    return "error";
}

const char* TxFilterLabel(TxFilter filter) {
    switch (filter) {
        case TxFilter::All: return "All";
        case TxFilter::Added: return "Added";
        case TxFilter::Modified: return "Modified";
        case TxFilter::Deleted: return "Deleted";
    }
    return "All";
}

std::string TxProvenance::FormatBadge() const {
    if (!known) return {};
    const std::string clean_app = aurora::ui::visible_text_controls(app);
    const std::string clean_verb = aurora::ui::visible_text_controls(verb);
    if (clean_app.empty() && clean_verb.empty()) return {};
    if (clean_verb.empty()) return clean_app;
    if (clean_app.empty()) return clean_verb;
    return clean_app + " / " + clean_verb;
}

std::string TxFileChange::TaintBadge() const {
    if (taint.empty()) return {};
    std::string out = "taint: ";
    bool first = true;
    for (const std::string& tag : taint) {
        if (tag.empty()) continue;
        if (!first) out += ", ";
        first = false;
        out += aurora::ui::visible_text_controls(tag);
    }
    return first ? std::string() : out;
}

std::string TxFileChange::ShortDigest() const {
    const std::string& digest = !sha256.empty() ? sha256 : old_sha256;
    if (digest.empty()) return {};
    const std::string clean = aurora::ui::visible_text_controls(digest);
    return clean.size() > 12 ? clean.substr(0, 12) : clean;
}

int64_t TxFileChange::EffectiveSize() const {
    if (kind == TxChangeKind::Deleted && size == 0 && old_size > 0) return old_size;
    return size;
}

std::string TxFileChange::SizeLabel() const {
    if (kind == TxChangeKind::Deleted) {
        return "-" + format_bytes(EffectiveSize());
    }
    if (kind == TxChangeKind::Added) {
        return "+" + format_bytes(size);
    }
    if (old_size > 0 && old_size != size) {
        return format_bytes(old_size) + " \xe2\x86\x92 " + format_bytes(size);
    }
    return format_bytes(size);
}

BusTxTransport::BusTxTransport(std::string socket_path)
    : socket_path_(std::move(socket_path)) {}

TxCallResult BusTxTransport::Call(const std::string& verb, const Json& payload, int timeout_ms) {
    TxCallResult out;
    BusClient client;
    const char* sock = socket_path_.empty() ? nullptr : socket_path_.c_str();
    if (client.Connect(sock) != B_OK) {
        out.error = "Registry service is unavailable";
        return out;
    }
    BusEnvelope req;
    req.kind = "request";
    req.to = "registry";
    req.verb = verb;
    req.payload = payload;
    BusEnvelope rep;
    const bigtime_t timeout_us = static_cast<bigtime_t>(std::max(100, timeout_ms)) * 1000LL;
    const status_t rc = client.Call(req, &rep, timeout_us);
    if (rc != B_OK) {
        out.error = extract_bus_error(
            rep.payload,
            rc == B_TIMED_OUT ? "transaction request timed out" : "transaction request failed");
        out.payload = std::move(rep.payload);
        return out;
    }
    out.ok = true;
    out.payload = std::move(rep.payload);
    return out;
}

std::string FormatTxDiffSummary(const TxDiffCounts& counts) {
    std::string out;
    auto append_part = [&](int n, const char* label) {
        if (n <= 0) return;
        if (!out.empty()) out += ", ";
        out += std::to_string(n);
        out += " ";
        out += label;
    };
    append_part(counts.added, "added");
    append_part(counts.modified, "modified");
    append_part(counts.deleted, "deleted");
    return out.empty() ? std::string("No changes") : out;
}

TxDiffReply ParseTxDiffReply(const Json& reply) {
    TxDiffReply out;
    if (!reply.isObject()) {
        out.error = "transaction diff reply must be a JSON object";
        return out;
    }
    out.tx_id = reply.getString("tx_id");
    if (out.tx_id.empty()) {
        out.error = "transaction diff reply is missing tx_id";
        return out;
    }
    out.base_dir = reply.getString("base_dir");
    out.snapshot_dir = reply.getString("snapshot_dir");
    out.domain = reply.getString("domain");
    out.label = reply.getString("label");
    out.state = reply.getString("state", "open");

    const Json* changes = reply.get("changes");
    if (changes && !changes->isNull()) {
        if (!changes->isArray()) {
            out.error = "transaction diff 'changes' must be a JSON array";
            return out;
        }
        for (const Json& entry : changes->items()) {
            if (!entry.isObject()) {
                out.error = "transaction diff change entry must be a JSON object";
                return out;
            }
            TxFileChange ch;
            if (!ParseTxChangeKind(entry.getString("kind"), &ch.kind)) {
                out.error = "unsupported change kind '" + entry.getString("kind") + "'";
                return out;
            }
            ch.path = entry.getString("path");
            if (ch.path.empty()) {
                out.error = "transaction diff change entry is missing path";
                return out;
            }
            if (const Json* sz = entry.get("size")) ch.size = sz->asInt();
            if (const Json* osz = entry.get("old_size")) ch.old_size = osz->asInt();
            ch.sha256 = entry.getString("sha256");
            ch.old_sha256 = entry.getString("old_sha256");

            if (const Json* prov = entry.get("provenance"); prov && prov->isObject()) {
                ch.provenance.app = prov->getString("app");
                ch.provenance.verb = prov->getString("verb");
                ch.provenance.domain = prov->getString("domain");
                if (const Json* att = prov->get("domain_attested")) {
                    ch.provenance.domain_attested = att->type() == Json::Bool && att->asBool();
                }
                if (const Json* iso = prov->get("isolated")) {
                    ch.provenance.isolated = iso->type() == Json::Bool && iso->asBool();
                }
                ch.provenance.known = !ch.provenance.app.empty() || !ch.provenance.verb.empty();
            }

            if (const Json* taint = entry.get("taint"); taint && taint->isArray()) {
                std::set<std::string> seen;
                for (const Json& t : taint->items()) {
                    if (t.type() != Json::String || t.asString().empty()) continue;
                    if (seen.insert(t.asString()).second) {
                        ch.taint.push_back(t.asString());
                    }
                }
            }

            switch (ch.kind) {
                case TxChangeKind::Added: ++out.counts.added; break;
                case TxChangeKind::Modified: ++out.counts.modified; break;
                case TxChangeKind::Deleted: ++out.counts.deleted; break;
            }
            out.changes.push_back(std::move(ch));
        }
    }

    out.ok = true;
    return out;
}

TxDiffReply ParseTxDiffJson(const std::string& json_text) {
    Json root;
    std::string parse_err;
    if (!Json::Parse(json_text, &root, &parse_err)) {
        TxDiffReply out;
        out.error = parse_err.empty() ? "invalid transaction diff JSON" : parse_err;
        return out;
    }
    return ParseTxDiffReply(root);
}

bool TxDiffViewModel::LoadDiff(TxTransport& transport, const std::string& tx_id) {
    if (tx_id.empty()) {
        status_ = TxStatus::Error;
        last_error_ = "Transaction ID is empty";
        return false;
    }
    Json payload = Json::MakeObject();
    payload.set("tx_id", Json::MakeString(tx_id));
    const TxCallResult res = transport.Call("registry.tx.diff@v1", payload);
    return ApplyDiffResult(tx_id, res);
}

bool TxDiffViewModel::ApplyDiffResult(const std::string& tx_id, const TxCallResult& result) {
    if (!result.ok) {
        tx_id_ = tx_id;
        changes_.clear();
        counts_ = TxDiffCounts{};
        status_ = TxStatus::Error;
        last_error_ = result.error.empty() ? "Failed to load transaction diff" : result.error;
        return false;
    }
    return ApplyDiff(result.payload);
}

bool TxDiffViewModel::ApplyDiff(const Json& reply) {
    TxDiffReply parsed = ParseTxDiffReply(reply);
    if (!parsed.ok) {
        status_ = TxStatus::Error;
        last_error_ = parsed.error.empty() ? "Malformed transaction diff response" : parsed.error;
        return false;
    }
    tx_id_ = std::move(parsed.tx_id);
    base_dir_ = std::move(parsed.base_dir);
    snapshot_dir_ = std::move(parsed.snapshot_dir);
    domain_ = std::move(parsed.domain);
    label_ = std::move(parsed.label);
    changes_ = std::move(parsed.changes);
    counts_ = parsed.counts;
    committed_at_.clear();
    discarded_at_.clear();
    last_error_.clear();

    if (parsed.state == "committed") {
        status_ = TxStatus::Committed;
    } else if (parsed.state == "discarded") {
        status_ = TxStatus::Discarded;
    } else {
        status_ = TxStatus::Open;
    }
    return true;
}

bool TxDiffViewModel::ApplyDiffJson(const std::string& json_text) {
    Json root;
    std::string parse_err;
    if (!Json::Parse(json_text, &root, &parse_err)) {
        status_ = TxStatus::Error;
        last_error_ = parse_err.empty() ? "Invalid transaction diff JSON" : parse_err;
        return false;
    }
    return ApplyDiff(root);
}

bool TxDiffViewModel::guard_open_for_mutation(const char* action_name) {
    if (tx_id_.empty()) {
        last_error_ = std::string("Cannot ") + action_name + ": no transaction loaded";
        return false;
    }
    if (status_ == TxStatus::Committed) {
        last_error_ = std::string("Cannot ") + action_name + ": transaction is already committed";
        return false;
    }
    if (status_ == TxStatus::Discarded) {
        last_error_ = std::string("Cannot ") + action_name + ": transaction is already discarded";
        return false;
    }
    if (status_ != TxStatus::Open) {
        last_error_ = std::string("Cannot ") + action_name + ": transaction is not open";
        return false;
    }
    return true;
}

bool TxDiffViewModel::Commit(TxTransport& transport) {
    if (!guard_open_for_mutation("commit")) return false;
    Json payload = Json::MakeObject();
    payload.set("tx_id", Json::MakeString(tx_id_));
    const TxCallResult res = transport.Call("registry.tx.commit@v1", payload);
    return ApplyCommitResult(res);
}

bool TxDiffViewModel::Discard(TxTransport& transport) {
    if (!guard_open_for_mutation("discard")) return false;
    Json payload = Json::MakeObject();
    payload.set("tx_id", Json::MakeString(tx_id_));
    const TxCallResult res = transport.Call("registry.tx.discard@v1", payload);
    return ApplyDiscardResult(res);
}

bool TxDiffViewModel::ApplyCommitResult(const TxCallResult& result) {
    if (!guard_open_for_mutation("commit")) return false;
    if (!result.ok) {
        status_ = TxStatus::Error;
        last_error_ = result.error.empty() ? "Failed to commit transaction" : result.error;
        return false;
    }
    if (result.payload.isObject()) {
        const std::string st = result.payload.getString("state");
        if (!st.empty() && st != "committed") {
            status_ = TxStatus::Error;
            last_error_ = "Unexpected commit state '" + st + "'";
            return false;
        }
        committed_at_ = result.payload.getString("committed_at");
    }
    status_ = TxStatus::Committed;
    last_error_.clear();
    return true;
}

bool TxDiffViewModel::ApplyDiscardResult(const TxCallResult& result) {
    if (!guard_open_for_mutation("discard")) return false;
    if (!result.ok) {
        status_ = TxStatus::Error;
        last_error_ = result.error.empty() ? "Failed to discard transaction" : result.error;
        return false;
    }
    if (result.payload.isObject()) {
        const std::string st = result.payload.getString("state");
        if (!st.empty() && st != "discarded") {
            status_ = TxStatus::Error;
            last_error_ = "Unexpected discard state '" + st + "'";
            return false;
        }
        discarded_at_ = result.payload.getString("discarded_at");
    }
    status_ = TxStatus::Discarded;
    last_error_.clear();
    return true;
}

void TxDiffViewModel::Clear() {
    tx_id_.clear();
    base_dir_.clear();
    snapshot_dir_.clear();
    domain_.clear();
    label_.clear();
    status_ = TxStatus::Idle;
    committed_at_.clear();
    discarded_at_.clear();
    last_error_.clear();
    changes_.clear();
    counts_ = TxDiffCounts{};
    filter_ = TxFilter::All;
    sort_col_ = TxSortColumn::Path;
    sort_asc_ = true;
}

void TxDiffViewModel::Sort(TxSortColumn col, bool ascending) {
    sort_col_ = col;
    sort_asc_ = ascending;
}

std::vector<TxFileChange> TxDiffViewModel::VisibleChanges() const {
    std::vector<TxFileChange> out;
    out.reserve(changes_.size());
    for (const TxFileChange& ch : changes_) {
        if (matches_filter(ch.kind, filter_)) out.push_back(ch);
    }
    const TxSortColumn col = sort_col_;
    const bool asc = sort_asc_;
    std::stable_sort(out.begin(), out.end(),
                     [col, asc](const TxFileChange& a, const TxFileChange& b) {
                         int cmp = 0;
                         switch (col) {
                             case TxSortColumn::Path:
                                 cmp = a.path.compare(b.path);
                                 break;
                             case TxSortColumn::Kind: {
                                 const int ka = kind_rank(a.kind);
                                 const int kb = kind_rank(b.kind);
                                 cmp = (ka < kb) ? -1 : (ka > kb ? 1 : 0);
                                 break;
                             }
                             case TxSortColumn::Size: {
                                 const int64_t sa = a.EffectiveSize();
                                 const int64_t sb = b.EffectiveSize();
                                 cmp = (sa < sb) ? -1 : (sa > sb ? 1 : 0);
                                 break;
                             }
                         }
                         if (cmp == 0) cmp = a.path.compare(b.path);
                         return asc ? (cmp < 0) : (cmp > 0);
                     });
    return out;
}

std::string TxDiffViewModel::StatusLabel() const {
    switch (status_) {
        case TxStatus::Idle: return "No transaction";
        case TxStatus::Open: return "Open";
        case TxStatus::Committed: return "Committed";
        case TxStatus::Discarded: return "Discarded";
        case TxStatus::Error:
            return last_error_.empty()
                       ? std::string("Error")
                       : ("Error: " + aurora::ui::visible_text_controls(last_error_));
    }
    return "Error";
}

}  // namespace atlas
