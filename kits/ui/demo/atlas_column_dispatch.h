// Generic column-provider dispatch for Atlas list views.
//
// Owns the pure state machine and transport seam for manifest-declared [[extends.atlas.column]]
// providers: visibility toggles, per-(column_key, path) caching, generation-tagged in-flight
// deduplication, and response sanitization. Keeping the transport injectable lets unit tests
// exercise both built-in provenance batches and third-party read-only verbs without a live bus.
#pragma once

#include "atlas_columns.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace atlas {

inline constexpr size_t kMaxColumnCellBytes = 160;
inline constexpr size_t kMaxColumnBatchPaths = 256;

// Escapes control and bidi formatting codepoints and bounds cell length on a UTF-8 boundary.
std::string SanitizeColumnCell(const std::string& raw, size_t max_bytes = kMaxColumnCellBytes);

struct ColumnCallResult {
    bool ok = false;
    Json payload;
    std::string error;
};

// Transport seam for column metadata lookups. Production code bridges this to BusClient;
// unit tests inject deterministic stubs.
class ColumnTransport {
public:
    virtual ~ColumnTransport() = default;
    virtual ColumnCallResult Call(const std::string& service,
                                  const std::string& verb,
                                  const Json& payload) = 0;
};

enum class ColumnCellState {
    Cached,
    Pending,
    Missing,
};

struct ColumnCellLookup {
    ColumnCellState state = ColumnCellState::Missing;
    std::string text;
};

class ColumnDispatcher {
public:
    explicit ColumnDispatcher(std::vector<ProviderColumn> columns = {});

    void SetColumns(std::vector<ProviderColumn> columns);
    std::vector<ProviderColumn> AllColumns() const;
    std::vector<ProviderColumn> ActiveColumns() const;
    bool FindColumn(const std::string& col_key, ProviderColumn* out) const;

    bool SetVisible(const std::string& col_key, bool visible);
    bool IsVisible(const std::string& col_key) const;
    size_t VisibleCount() const;

    // Resets directory scope, invalidating cached cells and bumping the generation so late
    // completions from the previous directory cannot populate the new one.
    void SetDirectory(const std::string& dir_path);
    std::string Directory() const;
    uint64_t Generation() const;

    // Non-blocking lookup for the render path.
    ColumnCellLookup Lookup(const std::string& col_key, const std::string& path) const;

    // Reserves up to `kMaxColumnBatchPaths` uncached, non-pending paths for `col_key` under the
    // current generation. Returns the deduplicated batch to fetch on a worker thread.
    std::vector<std::string> PrepareBatch(const std::string& col_key,
                                          const std::vector<std::string>& paths,
                                          uint64_t* out_generation);

    // Releases pending reservations if a worker could not be launched.
    void CancelPending(const std::string& col_key, uint64_t generation,
                       const std::vector<std::string>& paths);

    // Commits worker results into the cache if `generation` is still current. Always clears
    // matching in-flight entries. Returns true if any cached entry was written for the current
    // directory generation.
    bool CompleteBatch(const std::string& col_key, uint64_t generation,
                       const std::vector<std::string>& requested_paths,
                       const std::map<std::string, std::string>& results);

    // Executes one batch synchronously against `transport` without touching dispatcher state.
    // Built-in provenance uses registry.provenance.describe@v1 with `{paths: [...]}`; third-party
    // verbs dispatch read-only lookups via registry.invoke@v1 (and accept batched replies).
    static std::map<std::string, std::string> ExecuteBatch(
        ColumnTransport& transport, const ProviderColumn& column,
        const std::vector<std::string>& paths);

    // Synchronous convenience helper: PrepareBatch -> ExecuteBatch -> CompleteBatch.
    // Returns the number of paths fetched (0 if all were already cached or in-flight).
    size_t FetchSync(ColumnTransport& transport, const std::string& col_key,
                     const std::vector<std::string>& paths);

private:
    using CacheKey = std::pair<std::string, std::string>;

    static bool IsProvenanceColumn(const ProviderColumn& column);

    mutable std::mutex mu_;
    std::vector<ProviderColumn> columns_;
    std::map<std::string, bool> visible_;
    std::string directory_;
    uint64_t generation_ = 1;
    std::map<CacheKey, std::string> cache_;
    std::map<CacheKey, uint64_t> pending_;
};

}  // namespace atlas
