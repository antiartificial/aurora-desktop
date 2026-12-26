// Unit tests for atlas::QueryViewModel over an injectable IndexTransport:
// index.queries@v1 (healthy + broken queries), index.run@v1 (sorting, viewer, exists),
// index.next@v1 (incremental dedup + cursor advance), and index.show@v1 (lineage).
#include "../demo/atlas_query_view.h"

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
                          printf(__VA_ARGS__); printf("\n"); } } while (0)

static Json parse_json(const std::string& text) {
    Json j;
    std::string err;
    if (!Json::Parse(text, &j, &err)) {
        printf("  FAIL invalid JSON fixture: %s\n", err.c_str());
        fails++;
    }
    return j;
}

class StubIndexTransport final : public atlas::IndexTransport {
public:
    struct CallRecord {
        std::string verb;
        Json payload;
        int timeout_ms = 0;
    };
    using Handler = std::function<atlas::IndexCallResult(const std::string&, const Json&, int)>;

    explicit StubIndexTransport(Handler h) : handler_(std::move(h)) {}

    atlas::IndexCallResult Call(const std::string& verb, const Json& payload,
                                int timeout_ms = 5000) override {
        calls.push_back(CallRecord{verb, payload, timeout_ms});
        return handler_(verb, payload, timeout_ms);
    }

    std::vector<CallRecord> calls;

private:
    Handler handler_;
};

int main() {
    // 1. index.queries@v1 preserves both healthy and broken/error queries distinctly.
    {
        atlas::QueryViewModel vm;
        StubIndexTransport tx([](const std::string& verb, const Json&, int) {
            CHECK(verb == "index.queries@v1", "expected index.queries@v1");
            return atlas::IndexCallResult{
                true,
                parse_json(R"({
                  "viewer":{"kind":"session","id":"uid1000:atlas"},
                  "queries":[
                    {"name":"recent-exports","title":"Recent exports"},
                    {"name":"broken-q","error":"line 2: unexpected token"},
                    {"name":"untitled"}
                  ]})"),
                ""};
        });

        CHECK(vm.RefreshQueries(tx), "RefreshQueries succeeds");
        CHECK(vm.Queries().size() == 3, "expected 3 queries, got %zu", vm.Queries().size());
        CHECK(vm.Viewer() == "uid1000:atlas", "viewer parsed: %s", vm.Viewer().c_str());
        if (vm.Queries().size() == 3) {
            CHECK(!vm.Queries()[0].broken() && vm.Queries()[0].display_title() == "Recent exports",
                  "healthy query title");
            CHECK(vm.Queries()[1].broken() &&
                      vm.Queries()[1].error == "line 2: unexpected token",
                  "broken query status preserved");
            CHECK(!vm.Queries()[2].broken() && vm.Queries()[2].display_title() == "untitled",
                  "untitled query falls back to name");
        }
    }

    // 2. index.run@v1 parses hits, as_of_seq, viewer, exists_now, sorts all columns, and
    //    sanitizes control characters.
    {
        atlas::QueryViewModel vm;
        StubIndexTransport tx([](const std::string& verb, const Json& payload, int) {
            CHECK(verb == "index.run@v1", "expected index.run@v1");
            CHECK(payload.getString("name") == "recent-exports", "query name passed");
            return atlas::IndexCallResult{
                true,
                parse_json(R"({
                  "query":{"name":"recent-exports","title":"Recent exports"},
                  "as_of_seq":10,
                  "total":2,
                  "truncated":false,
                  "viewer":"session",
                  "hits":[
                    {"seq":5,"file":"/home/u/zeta.png","app":"org.aurora.lumen","verb":"export@v1",
                     "record_ts":"2026-11-07T10:00:00Z","exists_now":{"exists":true,"size":1024}},
                    {"seq":8,"file":"/home/u/alpha\u202Efdp.exe","app":"org.aurora.conv","verb":"run@v1",
                     "record_ts":"2026-11-07T12:00:00Z","exists_now":{"exists":false}}
                  ]})"),
                ""};
        });

        CHECK(vm.RunQuery(tx, "recent-exports"), "RunQuery succeeds");
        CHECK(vm.ActiveQuery() == "recent-exports" && vm.ActiveTitle() == "Recent exports",
              "active query metadata set");
        CHECK(vm.AsOfSeq() == 10 && vm.Total() == 2 && !vm.Truncated(), "cursor and counts parsed");
        CHECK(vm.Rows().size() == 2, "two hit rows");

        // Default sort is Timestamp descending -> seq 8 (12:00) before seq 5 (10:00).
        CHECK(vm.Rows()[0].seq == 8 && vm.Rows()[1].seq == 5, "default sort timestamp desc");
        CHECK(atlas::QueryViewModel::CellText(vm.Rows()[0], atlas::kQueryColName).find("<U+202E>") !=
                  std::string::npos,
              "RLO escaped in query Name cell");
        CHECK(atlas::QueryViewModel::CellText(vm.Rows()[0], atlas::kQueryColExists) == "Missing",
              "exists=false displays Missing");
        CHECK(atlas::QueryViewModel::CellText(vm.Rows()[1], atlas::kQueryColExists) == "Yes",
              "exists=true displays Yes");

        // Sort by Name ascending -> alpha... before zeta.png.
        vm.Sort(atlas::kQueryColName, true);
        CHECK(vm.Rows()[0].file.find("alpha") != std::string::npos, "name asc puts alpha first");

        // Sort by Exists descending -> Yes before Missing.
        vm.Sort(atlas::kQueryColExists, false);
        CHECK(vm.Rows()[0].exists && !vm.Rows()[1].exists, "exists desc puts Yes first");

        // 3. Incremental index.next@v1 updates: deduplicates by path/seq and advances as_of_seq.
        StubIndexTransport next_tx([](const std::string& verb, const Json& payload, int) {
            CHECK(verb == "index.next@v1", "expected index.next@v1");
            CHECK(payload.get("after") && payload.get("after")->asInt() == 10,
                  "after passed as previous as_of_seq");
            return atlas::IndexCallResult{
                true,
                parse_json(R"({
                  "as_of_seq":15,
                  "hits":[
                    {"seq":5,"file":"/home/u/zeta.png","app":"old","verb":"old@v1",
                     "record_ts":"2026-11-07T09:00:00Z"},
                    {"seq":12,"file":"/home/u/zeta.png","app":"org.aurora.lumen","verb":"resize@v1",
                     "record_ts":"2026-11-07T14:00:00Z","exists_now":{"exists":true}},
                    {"seq":14,"file":"/home/u/beta.pdf","app":"org.aurora.docs","verb":"render@v1",
                     "record_ts":"2026-11-07T15:00:00Z"}
                  ]})"),
                ""};
        });

        CHECK(vm.PollNext(next_tx, 0), "PollNext succeeds");
        CHECK(vm.AsOfSeq() == 15, "as_of_seq advanced to 15, got %lld",
              static_cast<long long>(vm.AsOfSeq()));
        CHECK(vm.Rows().size() == 3, "zeta updated in place and beta added, total 3, got %zu",
              vm.Rows().size());
        bool found_updated_zeta = false;
        bool found_beta_unknown_exists = false;
        for (const auto& r : vm.Rows()) {
            if (r.file == "/home/u/zeta.png") {
                found_updated_zeta = (r.seq == 12 && r.verb == "resize@v1");
            }
            if (r.file == "/home/u/beta.pdf") {
                found_beta_unknown_exists = (r.exists_label() == "Unknown");
            }
        }
        CHECK(found_updated_zeta, "newer seq replaced older zeta.png without duplicate");
        CHECK(found_beta_unknown_exists, "absent exists_now yields Unknown");

        // Empty poll still advances as_of_seq monotonically.
        StubIndexTransport empty_next([](const std::string&, const Json& payload, int) {
            CHECK(payload.get("after")->asInt() == 15, "next poll uses updated cursor 15");
            return atlas::IndexCallResult{true, parse_json(R"({"as_of_seq":19,"hits":[]})"), ""};
        });
        CHECK(vm.PollNext(empty_next, 0) && vm.AsOfSeq() == 19, "empty poll advances as_of_seq");
    }

    // 4. index.show@v1 lineage parsing (versions, derived_from, used_in, formatted summary).
    {
        atlas::QueryViewModel vm;
        StubIndexTransport show_tx([](const std::string& verb, const Json& payload, int) {
            CHECK(verb == "index.show@v1", "expected index.show@v1");
            CHECK(payload.getString("file") == "/home/u/out.png", "file path sent");
            return atlas::IndexCallResult{
                true,
                parse_json(R"({
                  "viewer":"session",
                  "versions":[
                    {"seq":3,"file":"/home/u/out.png","app":"org.aurora.lumen","verb":"resize@v1",
                     "record_ts":"2026-11-07T08:00:00Z","inputs":["/home/u/raw.png"]},
                    {"seq":9,"file":"/home/u/out.png","app":"org.aurora.lumen","verb":"export@v1",
                     "record_ts":"2026-11-07T09:00:00Z","inputs":["/home/u/raw.png","/home/u/lut.cube"]}
                  ],
                  "used_in":["/home/u/slide.pdf"]
                })"),
                ""};
        });
        atlas::LineageInfo lineage;
        CHECK(vm.LoadLineage(show_tx, "/home/u/out.png", &lineage), "LoadLineage succeeds");
        CHECK(lineage.versions.size() == 2, "2 versions parsed");
        CHECK(lineage.derived_from.size() == 2 && lineage.derived_from[0] == "/home/u/raw.png",
              "derived_from inferred from latest version inputs when omitted");
        CHECK(lineage.used_in.size() == 1 && lineage.used_in[0] == "/home/u/slide.pdf",
              "used_in parsed");
        const std::string summary = lineage.FormatSummary();
        CHECK(summary.find("Versions (2)") != std::string::npos &&
                  summary.find("/home/u/lut.cube") != std::string::npos &&
                  summary.find("/home/u/slide.pdf") != std::string::npos,
              "summary includes versions, derived_from, and used_in");

        // Explicit derived_from field also respected.
        const atlas::LineageInfo explicit_lin = atlas::ParseShowReply(
            "/x", parse_json(R"({"versions":[],"derived_from":["/src/a"],"used_in":["/dst/b"]})"));
        CHECK(explicit_lin.derived_from.size() == 1 && explicit_lin.derived_from[0] == "/src/a",
              "explicit derived_from parsed");
    }

    // 5. Transport failure records error cleanly.
    {
        atlas::QueryViewModel vm;
        StubIndexTransport err_tx([](const std::string&, const Json&, int) {
            return atlas::IndexCallResult{false, Json(), "indexd offline"};
        });
        CHECK(!vm.RefreshQueries(err_tx) && vm.LastError() == "indexd offline",
              "error propagated on failure");
    }

    printf("test_atlas_query_view: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
