// Atlas's list columns that an app declared, rather than Atlas hard-coded.
//
// A manifest declares one with [[extends.atlas.column]] (id, title, type, width, verb) and the
// registry hands the set back on registry.apps@v1 as `atlas_columns`. Atlas renders exactly one
// of them today -- `indexed-provenance` -- and the roadmap's next item is generic third-party
// dispatch, so this is deliberately two pieces rather than one:
//
//   ParseAtlasColumns   every declared column a cell could be fetched for, in declaration order
//   ProvenanceColumn    the single column Atlas's list actually draws right now
//
// Splitting them is the point. The old version of this code was one function that proved the
// manifest's id and verb were the two literals it already knew, so "which columns exist" and
// "which column Atlas draws" were the same answer and there was nowhere to put a second one.
// Generic dispatch is now a change to the renderer, not to the parser.
//
// ParseAtlasColumns takes a decoded reply and touches no socket, which is what makes the
// validation testable: the clamps and refusals below are the whole trust boundary for a value
// another app's manifest chose, and they are checked in tests/test_atlas_columns.cpp against a
// hand-written reply rather than against a live registry.
#pragma once

#include <BusJson.h>

#include <string>
#include <vector>

namespace atlas {

// One column an app declared.
struct Column {
    std::string id;     // non-empty, <= kMaxIdChars
    std::string title;  // EMPTY means no usable title was declared; the caller picks the fallback,
                        // because what reads well in a header is the renderer's business and each
                        // column has a different sensible default (its id, or a known name).
    std::string type;   // "string" only, today; anything else never reaches here
    std::string verb;   // the registry verb that answers a cell for this column
    float width = 220.0f;
};

using Columns = std::vector<Column>;

// Bounds on what another app's manifest may ask for. A declared value outside these is clamped
// where a clamp is meaningful and refused where it is not: a width of 4000 is a bad choice, but an
// unreadably long title or an empty id is a broken declaration.
inline constexpr float kDefaultWidth = 220.0f;
inline constexpr float kMinWidth = 64.0f;
inline constexpr float kMaxWidth = 512.0f;
inline constexpr size_t kMaxIdChars = 64;
inline constexpr size_t kMaxTitleChars = 96;
inline constexpr size_t kMaxVerbChars = 128;

// Every well-formed column `app` declares, in declaration order. `app` is one element of the
// `apps` array of a registry.apps@v1 reply. A malformed column is skipped, not defaulted: a
// column whose verb or type Atlas cannot dispatch has no safe rendering.
Columns ParseAtlasColumns(const Json& app);

// The same, found in a whole reply by app id. Returns empty if the app is absent.
Columns ParseAtlasColumnsForApp(const Json& reply, const std::string& app_id);

// One declared column paired with the app id that owns its provider verb.
struct ProviderColumn {
    std::string app_id;
    Column col;

    // Stable unique identifier within Atlas for visibility, caching, and menu toggles.
    std::string key() const { return app_id + ":" + col.id; }
    // Header text: declared title if usable, known provenance title for the built-in column,
    // otherwise the declared column id.
    std::string display_title() const;
};

inline constexpr size_t kMaxAllColumns = 16;

// Scans every app in a registry.apps@v1 reply and returns all valid declared columns in
// declaration order, deduplicating (app_id, col.id) and bounding total count to `max_columns`.
std::vector<ProviderColumn> ParseAllAtlasColumns(const Json& reply,
                                                 size_t max_columns = kMaxAllColumns);

// What Atlas's list draws today: the provenance column, if this app declared it.
struct ProvenanceColumnConfig {
    bool provenance = false;
    std::string title;
    float width = kDefaultWidth;
    std::string verb;
};

inline constexpr const char* kProvenanceColumnId = "indexed-provenance";
inline constexpr const char* kProvenanceColumnVerb = "registry.provenance.describe@v1";
inline constexpr const char* kProvenanceColumnTitle = "Indexed provenance";

// Picks the provenance column out of a declared set. Both the id and the verb must match: the id
// says which column this is and the verb says who answers it, and accepting a declaration that
// named the column but pointed its cells somewhere else would let a manifest redirect the one
// column Atlas renders.
ProvenanceColumnConfig ProvenanceColumn(const Columns& columns);

}  // namespace atlas
