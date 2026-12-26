// Unit tests for atlas::ColumnDispatcher: generic column-provider visibility, caching,
// generation-tagged in-flight deduplication, built-in provenance batching, third-party verb
// dispatch, cell sanitization, and Unknown vs Unavailable semantics.
#include "../demo/atlas_column_dispatch.h"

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

class StubColumnTransport final : public atlas::ColumnTransport {
public:
    struct CallRecord {
        std::string service;
        std::string verb;
        Json payload;
    };
    using Handler = std::function<atlas::ColumnCallResult(
        const std::string&, const std::string&, const Json&)>;

    explicit StubColumnTransport(Handler h) : handler_(std::move(h)) {}

    atlas::ColumnCallResult Call(const std::string& service, const std::string& verb,
                                 const Json& payload) override {
        calls.push_back(CallRecord{service, verb, payload});
        return handler_(service, verb, payload);
    }

    std::vector<CallRecord> calls;

private:
    Handler handler_;
};

int main() {
    const atlas::ProviderColumn prov{
        "org.example.atlas",
        atlas::Column{"indexed-provenance", "Indexed provenance", "string",
                      atlas::kProvenanceColumnVerb, 220.0f},
    };
    const atlas::ProviderColumn dims{
        "org.aurora.lumen",
        atlas::Column{"dimensions", "Dimensions", "string", "describe@v1", 140.0f},
    };

    // 1. Visibility toggles start off and expose only active columns.
    {
        atlas::ColumnDispatcher disp({prov, dims});
        CHECK(disp.AllColumns().size() == 2, "two columns registered");
        CHECK(disp.ActiveColumns().empty() && disp.VisibleCount() == 0, "all columns start hidden");
        CHECK(!disp.SetVisible("missing:col", true), "unknown column key rejected");
        CHECK(disp.SetVisible(dims.key(), true), "known column key toggles on");
        CHECK(disp.IsVisible(dims.key()) && !disp.IsVisible(prov.key()), "only dims visible");
        CHECK(disp.ActiveColumns().size() == 1 && disp.ActiveColumns()[0].key() == dims.key(),
              "ActiveColumns reflects visibility");
        CHECK(disp.SetVisible(prov.key(), true) && disp.ActiveColumns().size() == 2,
              "both columns active in declaration order");
        CHECK(disp.ActiveColumns()[0].key() == prov.key() &&
                  disp.ActiveColumns()[1].key() == dims.key(),
              "declaration order preserved when toggling out of order");
    }

    // 2. Built-in provenance batches paths, distinguishes Unknown vs Unavailable, and sanitizes.
    {
        atlas::ColumnDispatcher disp({prov});
        disp.SetDirectory("/tmp/work");
        disp.SetVisible(prov.key(), true);

        StubColumnTransport ok_tx([](const std::string& svc, const std::string& verb,
                                     const Json& payload) {
            CHECK(svc == "registry", "provenance targets registry");
            CHECK(verb == atlas::kProvenanceColumnVerb, "provenance uses describe verb");
            const Json* paths = payload.get("paths");
            CHECK(paths && paths->isArray() && paths->items().size() == 2, "batched 2 paths");
            return atlas::ColumnCallResult{
                true,
                parse_json(R"({"descriptions":[
                  {"path":"/tmp/work/a.png","known":true,"app":"org.aurora.lumen","verb":"resize\u202E@v1"},
                  {"path":"/tmp/work/b.txt","known":false}]})"),
                ""};
        });

        const size_t fetched = disp.FetchSync(
            ok_tx, prov.key(), {"/tmp/work/a.png", "/tmp/work/b.txt", "/tmp/work/a.png"});
        CHECK(fetched == 2, "duplicate path deduplicated in batch, got %zu", fetched);
        CHECK(ok_tx.calls.size() == 1, "one batched bus call for provenance");

        const auto a = disp.Lookup(prov.key(), "/tmp/work/a.png");
        const auto b = disp.Lookup(prov.key(), "/tmp/work/b.txt");
        CHECK(a.state == atlas::ColumnCellState::Cached, "a.png cached");
        CHECK(a.text.find("<U+202E>") != std::string::npos,
              "RLO control escaped in provenance cell: %s", a.text.c_str());
        CHECK(b.state == atlas::ColumnCellState::Cached && b.text == "Unknown",
              "known:false maps to Unknown, got %s", b.text.c_str());

        // Re-fetching already cached paths does zero work.
        CHECK(disp.FetchSync(ok_tx, prov.key(), {"/tmp/work/a.png", "/tmp/work/b.txt"}) == 0,
              "cached paths are not refetched");
        CHECK(ok_tx.calls.size() == 1, "no extra transport calls on cache hit");

        // Transport failure yields Unavailable (distinct from Unknown).
        StubColumnTransport fail_tx([](const std::string&, const std::string&, const Json&) {
            return atlas::ColumnCallResult{false, Json(), "bus down"};
        });
        disp.FetchSync(fail_tx, prov.key(), {"/tmp/work/c.png"});
        const auto c = disp.Lookup(prov.key(), "/tmp/work/c.png");
        CHECK(c.state == atlas::ColumnCellState::Cached && c.text == "Unavailable",
              "failed call yields Unavailable, got %s", c.text.c_str());
    }

    // 3. Third-party read-only column verb dispatches via registry.invoke@v1, bounds cell length,
    //    and isolates caches per column_key.
    {
        atlas::ColumnDispatcher disp({prov, dims});
        disp.SetDirectory("/tmp/media");
        disp.SetVisible(dims.key(), true);

        const std::string very_long(300, 'A');
        StubColumnTransport tx([&](const std::string& svc, const std::string& verb,
                                   const Json& payload) {
            CHECK(svc == "registry" && verb == "registry.invoke@v1",
                  "third-party verb uses registry.invoke@v1");
            CHECK(payload.getString("app") == "org.aurora.lumen", "app passed");
            CHECK(payload.getString("verb") == "describe@v1", "verb passed");
            const std::string input = payload.getString("input");
            if (input == "/tmp/media/photo.png") {
                return atlas::ColumnCallResult{
                    true, parse_json(R"({"ok":true,"result":{"value":"1920x1080\n"}})"), ""};
            }
            if (input == "/tmp/media/long.png") {
                Json r = Json::MakeObject();
                r.set("ok", Json::MakeBool(true));
                r.set("value", Json::MakeString(very_long));
                return atlas::ColumnCallResult{true, std::move(r), ""};
            }
            if (input == "/tmp/media/empty.bin") {
                return atlas::ColumnCallResult{true, parse_json(R"({"ok":true,"result":{}})"), ""};
            }
            return atlas::ColumnCallResult{
                true, parse_json(R"({"ok":false,"error":"unsupported_type"})"), ""};
        });

        disp.FetchSync(tx, dims.key(),
                       {"/tmp/media/photo.png", "/tmp/media/long.png",
                        "/tmp/media/empty.bin", "/tmp/media/denied.bin"});
        CHECK(disp.Lookup(dims.key(), "/tmp/media/photo.png").text == "1920x1080",
              "trailing newline trimmed cleanly");
        const std::string long_cell = disp.Lookup(dims.key(), "/tmp/media/long.png").text;
        CHECK(long_cell.size() <= atlas::kMaxColumnCellBytes + 3 &&
                  long_cell.ends_with("\xe2\x80\xa6"),
              "long cell bounded with ellipsis, size=%zu", long_cell.size());
        CHECK(disp.Lookup(dims.key(), "/tmp/media/empty.bin").text == "Unknown",
              "ok reply without value is Unknown");
        CHECK(disp.Lookup(dims.key(), "/tmp/media/denied.bin").text == "Unavailable",
              "ok:false reply is Unavailable");
        CHECK(disp.Lookup(prov.key(), "/tmp/media/photo.png").state == atlas::ColumnCellState::Missing,
              "other column's cache is isolated for the same path");
    }

    // 4. Generation-tagged in-flight deduplication and stale-completion rejection.
    {
        atlas::ColumnDispatcher disp({dims});
        disp.SetDirectory("/dir1");
        disp.SetVisible(dims.key(), true);

        uint64_t gen1 = 0;
        const auto batch1 = disp.PrepareBatch(dims.key(), {"/dir1/x"}, &gen1);
        CHECK(batch1.size() == 1, "first PrepareBatch reserves /dir1/x");
        CHECK(disp.Lookup(dims.key(), "/dir1/x").state == atlas::ColumnCellState::Pending,
              "reserved path reports Pending");

        uint64_t gen1_again = 0;
        const auto dup = disp.PrepareBatch(dims.key(), {"/dir1/x"}, &gen1_again);
        CHECK(dup.empty() && gen1_again == gen1, "in-flight path is deduplicated");

        // Navigate away before gen1 completes.
        disp.SetDirectory("/dir2");
        CHECK(disp.Generation() > gen1, "SetDirectory bumps generation");
        const bool wrote = disp.CompleteBatch(dims.key(), gen1, batch1, {{"/dir1/x", "stale"}});
        CHECK(!wrote, "stale completion returns false");
        CHECK(disp.Lookup(dims.key(), "/dir1/x").state == atlas::ColumnCellState::Missing,
              "stale completion did not pollute new directory cache");
    }

    printf("test_atlas_column_dispatch: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
