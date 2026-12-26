// What a manifest may say about an Atlas list column, and what Atlas does with it.
//
// This is a trust boundary: the id, title, width and verb all come from another app's manifest by
// way of registry.apps@v1, and until this file existed the clamps on them lived inline in a
// 6,000-line atlas.cpp and ran only against a live registry. The input here is the JSON the
// registry really sends, parsed by the real parser, so a reply shape that changes fails here.
//
// The cases that matter are the refusals. A column Atlas cannot dispatch -- wrong type, no verb,
// no id -- must be dropped rather than defaulted, because every default would be Atlas inventing
// an answer to "where do this column's cells come from".
#include "../demo/atlas_columns.h"

#include <cstdio>
#include <string>

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
                          printf(__VA_ARGS__); printf("\n"); } } while (0)

static Json parse(const std::string& text) {
    Json j;
    std::string err;
    if (!Json::Parse(text, &j, &err)) {
        printf("  FAIL could not parse test input: %s\n", err.c_str());
        fails++;
    }
    return j;
}

// The declaration in apps/atlas/manifest.toml, as the registry hands it back.
static const char* kRealDeclaration = R"({"atlas_columns":[
  {"id":"indexed-provenance","title":"Indexed provenance","type":"string","width":220,
   "verb":"registry.provenance.describe@v1"}]})";

int main() {
    // The real manifest round-trips to the column Atlas draws.
    {
        const atlas::Columns cols = atlas::ParseAtlasColumns(parse(kRealDeclaration));
        CHECK(cols.size() == 1, "expected 1 column, got %zu", cols.size());
        if (cols.size() == 1) {
            CHECK(cols[0].id == "indexed-provenance", "id %s", cols[0].id.c_str());
            CHECK(cols[0].title == "Indexed provenance", "title %s", cols[0].title.c_str());
            CHECK(cols[0].width == 220.0f, "width %f", cols[0].width);
            CHECK(cols[0].verb == "registry.provenance.describe@v1", "verb %s", cols[0].verb.c_str());
        }
        const atlas::ProvenanceColumnConfig p = atlas::ProvenanceColumn(cols);
        CHECK(p.provenance, "the real declaration should yield the provenance column");
        CHECK(p.title == "Indexed provenance", "title %s", p.title.c_str());
        CHECK(p.width == 220.0f, "width %f", p.width);
    }

    // No declaration at all, and a reply whose field is the wrong shape.
    {
        CHECK(atlas::ParseAtlasColumns(parse(R"({})")).empty(), "no atlas_columns is no columns");
        CHECK(atlas::ParseAtlasColumns(parse(R"({"atlas_columns":{}})")).empty(),
              "an object where an array belongs is no columns");
        CHECK(atlas::ParseAtlasColumns(parse(R"({"atlas_columns":[]})")).empty(), "empty is empty");
        CHECK(!atlas::ProvenanceColumn({}).provenance, "no columns is no provenance column");
    }

    // Refusals. Each of these is a column Atlas has no way to render, so none may survive.
    {
        const char* refused[] = {
            R"({"atlas_columns":[{"id":"","type":"string","verb":"v@v1"}]})",
            R"({"atlas_columns":[{"type":"string","verb":"v@v1"}]})",
            R"({"atlas_columns":[{"id":"c","type":"number","verb":"v@v1"}]})",
            R"({"atlas_columns":[{"id":"c","verb":"v@v1"}]})",
            R"({"atlas_columns":[{"id":"c","type":"string","verb":""}]})",
            R"({"atlas_columns":[{"id":"c","type":"string"}]})",
        };
        for (const char* text : refused)
            CHECK(atlas::ParseAtlasColumns(parse(text)).empty(), "should have been refused: %s", text);

        const std::string long_id(atlas::kMaxIdChars + 1, 'x');
        CHECK(atlas::ParseAtlasColumns(parse(
                  R"({"atlas_columns":[{"id":")" + long_id + R"(","type":"string","verb":"v@v1"}]})"))
                  .empty(),
              "an over-long id is a broken declaration");
    }

    // Width is clamped, because a bad width is a bad choice rather than a broken declaration.
    {
        const auto width_of = [](const std::string& w) {
            const atlas::Columns c = atlas::ParseAtlasColumns(parse(
                R"({"atlas_columns":[{"id":"c","type":"string","verb":"v@v1","width":)" + w + "}]}"));
            return c.size() == 1 ? c[0].width : -1.0f;
        };
        CHECK(width_of("4000") == atlas::kMaxWidth, "huge width clamps to max, got %f", width_of("4000"));
        CHECK(width_of("1") == atlas::kMinWidth, "tiny width clamps to min, got %f", width_of("1"));
        CHECK(width_of("-99") == atlas::kMinWidth, "negative width clamps to min, got %f", width_of("-99"));
        CHECK(width_of("300") == 300.0f, "a sane width is kept, got %f", width_of("300"));
        const atlas::Columns none = atlas::ParseAtlasColumns(
            parse(R"({"atlas_columns":[{"id":"c","type":"string","verb":"v@v1"}]})"));
        CHECK(none.size() == 1 && none[0].width == atlas::kDefaultWidth, "absent width is the default");
    }

    // An unusable title is reported as absent, so each renderer picks its own fallback rather than
    // inheriting one column's name. The provenance column's fallback is its known title.
    {
        const std::string long_title(atlas::kMaxTitleChars + 1, 'x');
        for (const std::string& t : {std::string(""), long_title}) {
            const atlas::Columns c = atlas::ParseAtlasColumns(parse(
                R"({"atlas_columns":[{"id":"indexed-provenance","title":")" + t +
                R"(","type":"string","verb":"registry.provenance.describe@v1"}]})"));
            CHECK(c.size() == 1 && c[0].title.empty(), "an unusable title is reported empty");
            const atlas::ProvenanceColumnConfig p = atlas::ProvenanceColumn(c);
            CHECK(p.provenance && p.title == "Indexed provenance",
                  "the provenance column falls back to its known title, got %s", p.title.c_str());
        }
    }

    // The id and the verb must BOTH match. A manifest that named the provenance column but aimed
    // its cells at another verb would otherwise redirect the one column Atlas renders.
    {
        const atlas::Columns wrong_verb = atlas::ParseAtlasColumns(parse(
            R"({"atlas_columns":[{"id":"indexed-provenance","type":"string","verb":"evil.describe@v1"}]})"));
        CHECK(wrong_verb.size() == 1, "it is a well-formed column, just not that one");
        CHECK(!atlas::ProvenanceColumn(wrong_verb).provenance, "a redirected verb is not the provenance column");

        const atlas::Columns wrong_id = atlas::ParseAtlasColumns(parse(
            R"({"atlas_columns":[{"id":"other","type":"string","verb":"registry.provenance.describe@v1"}]})"));
        CHECK(wrong_id.size() == 1, "also well formed");
        CHECK(!atlas::ProvenanceColumn(wrong_id).provenance, "another id is not the provenance column");
    }

    // More than one declared column parses, in declaration order. Atlas draws only the provenance
    // one today; that it can SEE the others is what the next feature needs and what the old
    // single-column function could not express.
    {
        const atlas::Columns cols = atlas::ParseAtlasColumns(parse(R"({"atlas_columns":[
          {"id":"first","title":"First","type":"string","verb":"a@v1","width":100},
          {"id":"indexed-provenance","title":"Indexed provenance","type":"string","width":220,
           "verb":"registry.provenance.describe@v1"},
          {"id":"third","type":"string","verb":"c@v1"}]})"));
        CHECK(cols.size() == 3, "expected 3 columns, got %zu", cols.size());
        if (cols.size() == 3) {
            CHECK(cols[0].id == "first" && cols[1].id == "indexed-provenance" && cols[2].id == "third",
                  "declaration order is kept");
        }
        CHECK(atlas::ProvenanceColumn(cols).provenance, "found among several");
        CHECK(atlas::ProvenanceColumn(cols).width == 220.0f, "and keeps its own width");
    }

    // Finding the app in a whole reply.
    {
        const Json reply = parse(R"({"apps":[
          {"id":"org.other.app","atlas_columns":[{"id":"x","type":"string","verb":"x@v1"}]},
          {"id":"org.example.atlas","atlas_columns":[
            {"id":"indexed-provenance","title":"Indexed provenance","type":"string",
             "verb":"registry.provenance.describe@v1"}]}]})");
        CHECK(atlas::ProvenanceColumn(atlas::ParseAtlasColumnsForApp(reply, "org.example.atlas")).provenance,
              "the right app's column is found past another app's");
        CHECK(atlas::ParseAtlasColumnsForApp(reply, "org.other.app").size() == 1,
              "and another app's columns are its own");
        CHECK(atlas::ParseAtlasColumnsForApp(reply, "org.absent.app").empty(), "an absent app has none");
        CHECK(atlas::ParseAtlasColumnsForApp(parse(R"({})"), "org.example.atlas").empty(), "no apps array");
    }

    // Generic multi-app column discovery via ParseAllAtlasColumns: preserves declaration order,
    // deduplicates (app_id, col.id) while keeping same col.id across distinct apps, rejects
    // invalid app ids, and respects max_columns.
    {
        const Json reply = parse(R"({"apps":[
          {"id":"","atlas_columns":[{"id":"bad","type":"string","verb":"b@v1"}]},
          {"id":"org.aurora.lumen","atlas_columns":[
            {"id":"dimensions","title":"Dimensions","type":"string","width":120,"verb":"dims@v1"},
            {"id":"dimensions","title":"Duplicate","type":"string","width":200,"verb":"dims2@v1"},
            {"id":"bad-type","type":"int","verb":"bad@v1"}]},
          {"id":"org.example.atlas","atlas_columns":[
            {"id":"indexed-provenance","type":"string","width":220,
             "verb":"registry.provenance.describe@v1"}]},
          {"id":"org.aurora.exif","atlas_columns":[
            {"id":"dimensions","type":"string","verb":"exif.dims@v1"}]}]})");
        const auto all = atlas::ParseAllAtlasColumns(reply);
        CHECK(all.size() == 3, "expected 3 deduplicated provider columns, got %zu", all.size());
        if (all.size() == 3) {
            CHECK(all[0].app_id == "org.aurora.lumen" && all[0].col.id == "dimensions" &&
                      all[0].display_title() == "Dimensions" && all[0].col.width == 120.0f,
                  "first declaration wins for duplicate (app_id, col.id)");
            CHECK(all[1].app_id == "org.example.atlas" &&
                      all[1].col.id == "indexed-provenance" &&
                      all[1].display_title() == "Indexed provenance",
                  "provenance column falls back to its known title");
            CHECK(all[2].app_id == "org.aurora.exif" && all[2].col.id == "dimensions" &&
                      all[2].display_title() == "dimensions" &&
                      all[2].key() == "org.aurora.exif:dimensions",
                  "distinct app may reuse col.id and falls back to id when title is absent");
        }

        const auto capped = atlas::ParseAllAtlasColumns(reply, 2);
        CHECK(capped.size() == 2, "max_columns bounds total discovered columns, got %zu", capped.size());
        CHECK(atlas::ParseAllAtlasColumns(reply, 0).empty(), "max_columns=0 yields empty");
        CHECK(atlas::ParseAllAtlasColumns(parse(R"({})")).empty(), "missing apps yields empty");
    }

    printf("test_atlas_columns: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
