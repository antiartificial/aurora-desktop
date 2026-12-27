// Snapshot Transaction Diff view model for Atlas over the Aurora `registry` bus service
// (ADR 0031).
//
// Speaks registry.tx.diff@v1, registry.tx.commit@v1, and registry.tx.discard@v1. Core JSON
// parsing, summary/badge formatting, filtering/sorting, and commit/discard state transitions live
// in TxDiffViewModel over an injectable TxTransport so unit tests verify every wire contract
// without a live bus or btrfs filesystem.
#pragma once

#include <BusJson.h>

#include <cstdint>
#include <string>
#include <vector>

namespace atlas {

enum class TxChangeKind : uint8_t { Added, Modified, Deleted };

const char* TxChangeKindName(TxChangeKind kind);
const char* TxChangeBadge(TxChangeKind kind);
bool ParseTxChangeKind(const std::string& raw, TxChangeKind* out);

enum class TxStatus : uint8_t { Idle, Open, Committed, Discarded, Error };

const char* TxStatusName(TxStatus status);

enum class TxFilter : uint8_t { All, Added, Modified, Deleted };

const char* TxFilterLabel(TxFilter filter);

enum class TxSortColumn : uint8_t { Path, Kind, Size };

struct TxProvenance {
    std::string app;
    std::string verb;
    std::string domain;
    bool domain_attested = false;
    bool isolated = false;
    bool known = false;

    std::string FormatBadge() const;

    bool operator==(const TxProvenance& other) const = default;
    bool operator!=(const TxProvenance& other) const = default;
};

struct TxFileChange {
    TxChangeKind kind = TxChangeKind::Modified;
    std::string path;
    int64_t size = 0;
    int64_t old_size = 0;
    std::string sha256;
    std::string old_sha256;
    TxProvenance provenance;
    std::vector<std::string> taint;

    const char* StatusBadge() const { return TxChangeBadge(kind); }
    std::string ProvenanceBadge() const { return provenance.FormatBadge(); }
    std::string TaintBadge() const;
    std::string ShortDigest() const;
    std::string SizeLabel() const;
    int64_t EffectiveSize() const;

    bool operator==(const TxFileChange& other) const = default;
    bool operator!=(const TxFileChange& other) const = default;
};

struct TxDiffCounts {
    int added = 0;
    int modified = 0;
    int deleted = 0;

    int total() const { return added + modified + deleted; }

    bool operator==(const TxDiffCounts& other) const = default;
    bool operator!=(const TxDiffCounts& other) const = default;
};

struct TxDiffReply {
    bool ok = false;
    std::string tx_id;
    std::string base_dir;
    std::string snapshot_dir;
    std::string domain;
    std::string label;
    std::string state;
    std::vector<TxFileChange> changes;
    TxDiffCounts counts;
    std::string error;
};

struct TxCallResult {
    bool ok = false;
    Json payload;
    std::string error;
};

// Injectable transport seam talking to the `registry` service for snapshot transactions.
class TxTransport {
public:
    virtual ~TxTransport() = default;
    virtual TxCallResult Call(const std::string& verb, const Json& payload,
                              int timeout_ms = 10000) = 0;
};

// Production transport over BusClient targeting bus service "registry".
class BusTxTransport final : public TxTransport {
public:
    explicit BusTxTransport(std::string socket_path = "");
    TxCallResult Call(const std::string& verb, const Json& payload,
                      int timeout_ms = 10000) override;

private:
    std::string socket_path_;
};

// Pure wire parsers validated at the boundary.
TxDiffReply ParseTxDiffReply(const Json& reply);
TxDiffReply ParseTxDiffJson(const std::string& json_text);
std::string FormatTxDiffSummary(const TxDiffCounts& counts);

class TxDiffViewModel {
public:
    TxDiffViewModel() = default;

    // Transport-driven operations.
    bool LoadDiff(TxTransport& transport, const std::string& tx_id);
    bool Commit(TxTransport& transport);
    bool Discard(TxTransport& transport);

    // Pure state application (for async Task completions or direct unit tests).
    bool ApplyDiff(const Json& reply);
    bool ApplyDiffJson(const std::string& json_text);
    bool ApplyDiffResult(const std::string& tx_id, const TxCallResult& result);
    bool ApplyCommitResult(const TxCallResult& result);
    bool ApplyDiscardResult(const TxCallResult& result);

    void Clear();

    // Filtering and sorting over parsed change entries.
    void SetFilter(TxFilter filter) { filter_ = filter; }
    TxFilter Filter() const { return filter_; }

    void Sort(TxSortColumn col, bool ascending = true);
    TxSortColumn SortColumn() const { return sort_col_; }
    bool SortAscending() const { return sort_asc_; }

    std::vector<TxFileChange> VisibleChanges() const;

    // State predicates & formatted labels.
    bool CanCommit() const { return !tx_id_.empty() && status_ == TxStatus::Open; }
    bool CanDiscard() const { return !tx_id_.empty() && status_ == TxStatus::Open; }

    std::string Summary() const { return FormatTxDiffSummary(counts_); }
    std::string StatusLabel() const;

    const std::string& TxId() const { return tx_id_; }
    const std::string& BaseDir() const { return base_dir_; }
    const std::string& SnapshotDir() const { return snapshot_dir_; }
    const std::string& Domain() const { return domain_; }
    const std::string& Label() const { return label_; }
    TxStatus Status() const { return status_; }
    const TxDiffCounts& Counts() const { return counts_; }
    const std::vector<TxFileChange>& Changes() const { return changes_; }
    const std::string& LastError() const { return last_error_; }
    const std::string& CommittedAt() const { return committed_at_; }
    const std::string& DiscardedAt() const { return discarded_at_; }

private:
    bool guard_open_for_mutation(const char* action_name);

    std::string tx_id_;
    std::string base_dir_;
    std::string snapshot_dir_;
    std::string domain_;
    std::string label_;
    TxStatus status_ = TxStatus::Idle;
    std::string committed_at_;
    std::string discarded_at_;
    std::string last_error_;
    std::vector<TxFileChange> changes_;
    TxDiffCounts counts_;
    TxFilter filter_ = TxFilter::All;
    TxSortColumn sort_col_ = TxSortColumn::Path;
    bool sort_asc_ = true;
};

}  // namespace atlas
