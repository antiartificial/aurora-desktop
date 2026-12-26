// Saved live-query view model for Atlas over the Aurora `index` bus service.
//
// Speaks index.queries@v1, index.run@v1, index.next@v1 (cursor-based incremental updates), and
// index.show@v1 (file lineage). Core parsing and state transitions live in QueryViewModel with an
// injectable IndexTransport so unit tests verify every wire contract without a live bus.
#pragma once

#include <BusJson.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace atlas {

struct SavedQueryInfo {
    std::string name;
    std::string title;
    std::string error;  // non-empty when the saved query file failed to parse

    bool broken() const { return !error.empty(); }
    std::string display_title() const { return !title.empty() ? title : name; }
};

struct QueryHitRow {
    int64_t seq = 0;
    std::string file;       // raw path from indexd (for open/show/selection identity)
    std::string name;       // basename of `file`
    std::string app;
    std::string verb;
    std::string app_verb;   // formatted "app · verb"
    std::string timestamp;  // record_ts (or observed_at / bus_ts fallback)
    std::string mime;
    bool exists_known = false;
    bool exists = false;
    int64_t size = 0;
    bool domain_attested = false;
    std::vector<std::string> inputs;

    std::string exists_label() const;
};

struct LineageInfo {
    std::string file;
    std::string viewer;
    std::vector<QueryHitRow> versions;
    std::vector<std::string> derived_from;
    std::vector<std::string> used_in;

    // Human-readable multi-line summary for Atlas's preview/inspector pane.
    std::string FormatSummary() const;
};

struct QueryRunResult {
    std::string query_name;
    std::string query_title;
    std::vector<QueryHitRow> hits;
    int64_t total = 0;
    bool truncated = false;
    int64_t as_of_seq = 0;
    std::string viewer;
};

struct QueryNextResult {
    std::vector<QueryHitRow> hits;
    int64_t as_of_seq = 0;
    std::string viewer;
};

struct IndexCallResult {
    bool ok = false;
    Json payload;
    std::string error;
};

// Injectable transport seam talking to the `index` service.
class IndexTransport {
public:
    virtual ~IndexTransport() = default;
    virtual IndexCallResult Call(const std::string& verb, const Json& payload,
                                 int timeout_ms = 5000) = 0;
};

// Production transport over BusClient targeting bus service "index".
class BusIndexTransport final : public IndexTransport {
public:
    explicit BusIndexTransport(std::string socket_path = "");
    IndexCallResult Call(const std::string& verb, const Json& payload,
                         int timeout_ms = 5000) override;

private:
    std::string socket_path_;
};

// Pure wire parsers (validated at the boundary, control-safe).
std::vector<SavedQueryInfo> ParseQueriesReply(const Json& reply);
QueryHitRow ParseHit(const Json& hit);
QueryRunResult ParseRunReply(const Json& reply);
QueryNextResult ParseNextReply(const Json& reply);
LineageInfo ParseShowReply(const std::string& file, const Json& reply);

// Column indices for QueryViewModel rows.
enum QueryColumn : int {
    kQueryColName = 0,
    kQueryColAppVerb = 1,
    kQueryColPath = 2,
    kQueryColTimestamp = 3,
    kQueryColExists = 4,
    kQueryColCount = 5,
};

class QueryViewModel {
public:
    QueryViewModel() = default;

    // Transport-driven operations.
    bool RefreshQueries(IndexTransport& transport);
    bool RunQuery(IndexTransport& transport, const std::string& name);
    bool PollNext(IndexTransport& transport, int wait_ms = 0);
    bool LoadLineage(IndexTransport& transport, const std::string& file, LineageInfo* out);

    // Pure state application (for async Task completions or direct testing).
    void ApplyQueries(const Json& reply);
    void ApplyRun(const Json& reply);
    // Applies incremental hits from index.next@v1, deduplicating by path/seq and advancing
    // as_of_seq monotonically. Returns the number of hits inserted or updated.
    size_t ApplyNext(const Json& reply);

    void Clear();

    void Sort(int col, bool ascending);
    int SortColumn() const { return sort_col_; }
    bool SortAscending() const { return sort_asc_; }

    const std::vector<SavedQueryInfo>& Queries() const { return queries_; }
    const std::vector<QueryHitRow>& Rows() const { return rows_; }
    int64_t AsOfSeq() const { return as_of_seq_; }
    int64_t Total() const { return total_; }
    bool Truncated() const { return truncated_; }
    const std::string& ActiveQuery() const { return active_query_; }
    const std::string& ActiveTitle() const { return active_title_; }
    const std::string& Viewer() const { return viewer_; }
    const std::string& LastError() const { return last_error_; }

    static const char* ColumnTitle(int col);
    static std::string CellText(const QueryHitRow& row, int col);

private:
    void Resort();

    std::vector<SavedQueryInfo> queries_;
    std::string active_query_;
    std::string active_title_;
    std::string viewer_;
    int64_t as_of_seq_ = 0;
    int64_t total_ = 0;
    bool truncated_ = false;
    std::string last_error_;
    std::vector<QueryHitRow> rows_;
    int sort_col_ = kQueryColTimestamp;
    bool sort_asc_ = false;
};

}  // namespace atlas
