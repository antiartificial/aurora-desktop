// Unit tests for atlas::TxDiffViewModel (registry.tx.{diff,commit,discard}@v1),
// atlas::TxDiffOverlayNode, and atlas::SchemaFormOverlayNode.
#include "demo/atlas_chrome.h"
#include "demo/atlas_tx_view.h"

#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

using namespace aurora::ui;

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        ++checks;                                                              \
        if (!(cond)) {                                                         \
            ++fails;                                                           \
            std::printf("  FAIL %s:%d: ", __FILE__, __LINE__);                 \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
        }                                                                      \
    } while (0)

static Json parse_json(const std::string& text) {
    Json j;
    std::string err;
    if (!Json::Parse(text, &j, &err)) {
        std::printf("  FAIL invalid JSON fixture: %s\n", err.c_str());
        ++fails;
    }
    return j;
}

static Node* find_named(Node* root, const std::string& target) {
    if (!root) return nullptr;
    if (root->name == target) return root;
    std::vector<Node*> kids;
    root->Children(&kids);
    for (Node* k : kids) {
        if (Node* hit = find_named(k, target)) return hit;
    }
    return nullptr;
}

class StubTxTransport final : public atlas::TxTransport {
public:
    struct CallRecord {
        std::string verb;
        Json payload;
        int timeout_ms = 0;
    };
    using Handler = std::function<atlas::TxCallResult(const std::string&, const Json&, int)>;

    explicit StubTxTransport(Handler h) : handler_(std::move(h)) {}

    atlas::TxCallResult Call(const std::string& verb, const Json& payload,
                             int timeout_ms = 10000) override {
        calls.push_back(CallRecord{verb, payload, timeout_ms});
        return handler_(verb, payload, timeout_ms);
    }

    std::vector<CallRecord> calls;

private:
    Handler handler_;
};

static atlas::TxDiffSheetData to_sheet_data(const atlas::TxDiffViewModel& vm) {
    atlas::TxDiffSheetData data;
    data.tx_id = vm.TxId();
    data.base_dir = vm.BaseDir();
    data.snapshot_dir = vm.SnapshotDir();
    data.summary = vm.Summary();
    data.status_label = vm.StatusLabel();
    data.error = vm.LastError();
    data.is_error = vm.Status() == atlas::TxStatus::Error;
    data.can_commit = vm.CanCommit();
    data.can_discard = vm.CanDiscard();
    data.active_filter = static_cast<int>(vm.Filter());
    for (const atlas::TxFileChange& ch : vm.VisibleChanges()) {
        data.rows.push_back(atlas::TxDiffRowView{
            ch.StatusBadge(),
            ch.path,
            ch.SizeLabel(),
            ch.ShortDigest(),
            ch.ProvenanceBadge(),
            ch.TaintBadge(),
        });
    }
    return data;
}

int main() {
    const std::string sample_diff_json = R"({
      "ok": true,
      "tx_id": "tx-0123456789abcdef01234567",
      "base_dir": "/home/arti/work/project",
      "snapshot_dir": "/home/arti/work/.aurora-tx-aabbccdd",
      "domain": "dev-sandbox",
      "label": "batch-resize",
      "state": "open",
      "changes": [
        {
          "path": "exports/hero.webp",
          "kind": "added",
          "size": 2048,
          "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
          "provenance": {
            "app": "org.aurora.lumen",
            "verb": "resize@v1",
            "domain": "media",
            "domain_attested": true,
            "isolated": true
          },
          "taint": ["network", "untrusted", "network"]
        },
        {
          "path": "exports/thumb.webp",
          "kind": "added",
          "size": 512,
          "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
          "provenance": {
            "app": "org.aurora.lumen",
            "verb": "resize@v1"
          }
        },
        {
          "path": "docs/index.html",
          "kind": "modified",
          "size": 4096,
          "old_size": 3072,
          "sha256": "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc",
          "old_sha256": "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd",
          "provenance": {
            "app": "org.aurora.scribe",
            "verb": "build@v1"
          },
          "taint": ["external\u202Espoof"]
        },
        {
          "path": "archive/stale.tmp",
          "kind": "deleted",
          "size": 0,
          "old_size": 1024,
          "old_sha256": "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"
        }
      ],
      "summary": {
        "added": 2,
        "modified": 1,
        "deleted": 1,
        "total": 4
      }
    })";

    // 1. LoadDiff via injectable transport: metadata, counts, summary, badges, provenance, taint.
    {
        atlas::TxDiffViewModel vm;
        StubTxTransport tx([&](const std::string& verb, const Json& payload, int) {
            CHECK(verb == "registry.tx.diff@v1", "expected registry.tx.diff@v1, got %s",
                  verb.c_str());
            CHECK(payload.getString("tx_id") == "tx-0123456789abcdef01234567",
                  "tx_id sent in request payload");
            return atlas::TxCallResult{true, parse_json(sample_diff_json), ""};
        });

        CHECK(vm.LoadDiff(tx, "tx-0123456789abcdef01234567"), "LoadDiff succeeds");
        CHECK(tx.calls.size() == 1, "one diff call made");
        CHECK(vm.TxId() == "tx-0123456789abcdef01234567", "tx_id parsed");
        CHECK(vm.BaseDir() == "/home/arti/work/project", "base_dir parsed");
        CHECK(vm.SnapshotDir() == "/home/arti/work/.aurora-tx-aabbccdd", "snapshot_dir parsed");
        CHECK(vm.Domain() == "dev-sandbox" && vm.Label() == "batch-resize",
              "domain and label parsed");
        CHECK(vm.Status() == atlas::TxStatus::Open && vm.CanCommit() && vm.CanDiscard(),
              "loaded open transaction allows commit and discard");
        CHECK(vm.Counts().added == 2 && vm.Counts().modified == 1 && vm.Counts().deleted == 1 &&
                  vm.Counts().total() == 4,
              "change counts parsed accurately");
        CHECK(vm.Summary() == "2 added, 1 modified, 1 deleted",
              "summary formatted cleanly (got '%s')", vm.Summary().c_str());

        const std::vector<atlas::TxFileChange>& all = vm.Changes();
        CHECK(all.size() == 4, "all 4 changes parsed");
        if (all.size() == 4) {
            CHECK(std::string(all[0].StatusBadge()) == "A", "added badge is 'A'");
            CHECK(std::string(all[2].StatusBadge()) == "M", "modified badge is 'M'");
            CHECK(std::string(all[3].StatusBadge()) == "D", "deleted badge is 'D'");
            CHECK(all[0].ProvenanceBadge() == "org.aurora.lumen / resize@v1",
                  "provenance formatted (got '%s')", all[0].ProvenanceBadge().c_str());
            CHECK(all[0].provenance.domain_attested && all[0].provenance.isolated,
                  "provenance attestation/isolation flags parsed");
            CHECK(all[0].taint.size() == 2 && all[0].TaintBadge() == "taint: network, untrusted",
                  "taint deduplicated and formatted (got '%s')", all[0].TaintBadge().c_str());
            CHECK(all[1].TaintBadge().empty(), "untainted change has empty taint badge");
            CHECK(all[2].TaintBadge().find("<U+202E>") != std::string::npos,
                  "bidi control character escaped in taint badge");
            CHECK(all[3].ProvenanceBadge().empty(), "missing provenance yields empty badge");
            CHECK(all[3].ShortDigest() == "eeeeeeeeeeee",
                  "deleted entry falls back to old_sha256 short digest (got '%s')",
                  all[3].ShortDigest().c_str());
            CHECK(all[3].EffectiveSize() == 1024, "deleted entry reports old_size as effective size");
        }

        // 2. Filtering by change kind.
        vm.SetFilter(atlas::TxFilter::Added);
        CHECK(vm.VisibleChanges().size() == 2, "Added filter returns 2 changes");
        vm.SetFilter(atlas::TxFilter::Modified);
        const auto mod_only = vm.VisibleChanges();
        CHECK(mod_only.size() == 1 && mod_only[0].path == "docs/index.html",
              "Modified filter returns docs/index.html");
        vm.SetFilter(atlas::TxFilter::Deleted);
        const auto del_only = vm.VisibleChanges();
        CHECK(del_only.size() == 1 && del_only[0].path == "archive/stale.tmp",
              "Deleted filter returns archive/stale.tmp");
        vm.SetFilter(atlas::TxFilter::All);

        // 3. Sorting by Path, Kind, and Size.
        vm.Sort(atlas::TxSortColumn::Path, true);
        const auto by_path = vm.VisibleChanges();
        CHECK(by_path.size() == 4 && by_path[0].path == "archive/stale.tmp" &&
                  by_path[3].path == "exports/thumb.webp",
              "Path ascending sorts lexicographically");

        vm.Sort(atlas::TxSortColumn::Kind, true);
        const auto by_kind = vm.VisibleChanges();
        CHECK(by_kind[0].kind == atlas::TxChangeKind::Added &&
                  by_kind[1].kind == atlas::TxChangeKind::Added &&
                  by_kind[2].kind == atlas::TxChangeKind::Modified &&
                  by_kind[3].kind == atlas::TxChangeKind::Deleted,
              "Kind ascending orders Added -> Modified -> Deleted");

        vm.Sort(atlas::TxSortColumn::Size, false);
        const auto by_size_desc = vm.VisibleChanges();
        CHECK(by_size_desc[0].path == "docs/index.html" &&
                  by_size_desc[1].path == "exports/hero.webp" &&
                  by_size_desc[2].path == "archive/stale.tmp" &&
                  by_size_desc[3].path == "exports/thumb.webp",
              "Size descending orders 4096 -> 2048 -> 1024 -> 512");
    }

    // 4. Summary formatting edge cases.
    CHECK(atlas::FormatTxDiffSummary({0, 0, 0}) == "No changes", "empty counts summary");
    CHECK(atlas::FormatTxDiffSummary({3, 0, 0}) == "3 added", "added-only summary");
    CHECK(atlas::FormatTxDiffSummary({0, 2, 1}) == "2 modified, 1 deleted",
          "modified+deleted summary");

    // 5. Malformed diff JSON / boundary refusals.
    {
        const char* bad_payloads[] = {
            "",
            "{invalid",
            "[]",
            R"({"base_dir":"/tmp/a"})",
            R"({"tx_id":"tx-1","changes":"not-an-array"})",
            R"({"tx_id":"tx-1","changes":[{"kind":"renamed","path":"a"}]})",
            R"({"tx_id":"tx-1","changes":[{"kind":"added","path":""}]})",
        };
        for (const char* bad : bad_payloads) {
            const atlas::TxDiffReply parsed = atlas::ParseTxDiffJson(bad);
            CHECK(!parsed.ok && !parsed.error.empty(), "refuses malformed diff payload: %s", bad);
        }
        // Null/empty changes array is valid (Go nil slice marshals as null).
        const atlas::TxDiffReply empty_ok =
            atlas::ParseTxDiffJson(R"({"tx_id":"tx-empty","base_dir":"/tmp/x","changes":null})");
        CHECK(empty_ok.ok && empty_ok.changes.empty() &&
                  atlas::FormatTxDiffSummary(empty_ok.counts) == "No changes",
              "null changes array accepted as empty diff");
    }

    // 6. Commit transition and refusal of double Commit / Discard-after-Commit.
    {
        atlas::TxDiffViewModel vm;
        CHECK(vm.ApplyDiffJson(sample_diff_json), "diff loaded for commit test");

        StubTxTransport tx([](const std::string& verb, const Json& payload, int) {
            CHECK(verb == "registry.tx.commit@v1", "expected registry.tx.commit@v1");
            CHECK(payload.getString("tx_id") == "tx-0123456789abcdef01234567",
                  "commit sends tx_id");
            return atlas::TxCallResult{
                true,
                parse_json(R"({
                  "ok": true,
                  "tx_id": "tx-0123456789abcdef01234567",
                  "state": "committed",
                  "committed_at": "2026-12-27T02:40:00Z"
                })"),
                ""};
        });

        CHECK(vm.Commit(tx), "first Commit succeeds");
        CHECK(tx.calls.size() == 1, "commit transport invoked once");
        CHECK(vm.Status() == atlas::TxStatus::Committed && vm.StatusLabel() == "Committed",
              "status updated to Committed");
        CHECK(vm.CommittedAt() == "2026-12-27T02:40:00Z", "committed_at recorded");
        CHECK(!vm.CanCommit() && !vm.CanDiscard(), "committed tx disables further mutations");

        CHECK(!vm.Commit(tx), "double Commit refused");
        CHECK(tx.calls.size() == 1, "double Commit does not hit transport");
        CHECK(vm.Status() == atlas::TxStatus::Committed &&
                  vm.LastError().find("already committed") != std::string::npos,
              "double Commit preserves status and records clear error");

        CHECK(!vm.Discard(tx), "Discard after Commit refused");
        CHECK(tx.calls.size() == 1, "Discard after Commit does not hit transport");
        CHECK(vm.Status() == atlas::TxStatus::Committed, "status stays Committed");
    }

    // 7. Discard transition and refusal of double Discard / Commit-after-Discard.
    {
        atlas::TxDiffViewModel vm;
        CHECK(vm.ApplyDiffJson(sample_diff_json), "diff loaded for discard test");

        StubTxTransport tx([](const std::string& verb, const Json& payload, int) {
            CHECK(verb == "registry.tx.discard@v1", "expected registry.tx.discard@v1");
            CHECK(payload.getString("tx_id") == "tx-0123456789abcdef01234567",
                  "discard sends tx_id");
            return atlas::TxCallResult{
                true,
                parse_json(R"({
                  "ok": true,
                  "tx_id": "tx-0123456789abcdef01234567",
                  "state": "discarded",
                  "discarded_at": "2026-12-27T02:41:00Z"
                })"),
                ""};
        });

        CHECK(vm.Discard(tx), "first Discard succeeds");
        CHECK(tx.calls.size() == 1, "discard transport invoked once");
        CHECK(vm.Status() == atlas::TxStatus::Discarded && vm.StatusLabel() == "Discarded",
              "status updated to Discarded");
        CHECK(vm.DiscardedAt() == "2026-12-27T02:41:00Z", "discarded_at recorded");
        CHECK(!vm.CanCommit() && !vm.CanDiscard(), "discarded tx disables further mutations");

        CHECK(!vm.Discard(tx), "double Discard refused");
        CHECK(tx.calls.size() == 1, "double Discard does not hit transport");
        CHECK(vm.Status() == atlas::TxStatus::Discarded &&
                  vm.LastError().find("already discarded") != std::string::npos,
              "double Discard preserves status and records clear error");

        CHECK(!vm.Commit(tx), "Commit after Discard refused");
        CHECK(tx.calls.size() == 1, "Commit after Discard does not hit transport");
        CHECK(vm.Status() == atlas::TxStatus::Discarded, "status stays Discarded");
    }

    // 8. Idle mutation refusal & transport error propagation.
    {
        atlas::TxDiffViewModel vm;
        StubTxTransport fail_tx([](const std::string&, const Json&, int) {
            return atlas::TxCallResult{false, Json(), "snapshot_unsupported: btrfs required"};
        });
        CHECK(!vm.Commit(fail_tx) && !vm.Discard(fail_tx) && fail_tx.calls.empty(),
              "idle view model refuses Commit/Discard without calling transport");
        CHECK(!vm.LoadDiff(fail_tx, "tx-bad") && vm.Status() == atlas::TxStatus::Error &&
                  vm.LastError().find("snapshot_unsupported") != std::string::npos,
              "LoadDiff failure sets Error status and preserves message");

        CHECK(vm.ApplyDiffJson(sample_diff_json), "reload open diff for commit error test");
        CHECK(!vm.Commit(fail_tx) && vm.Status() == atlas::TxStatus::Error &&
                  vm.StatusLabel().find("Error:") == 0,
              "Commit transport failure transitions to Error status");
    }

    // 9. TxDiffOverlayNode: transparent pass-through when closed; interactive sheet when open.
    Env env;
    float sys_sz = 0.0f;
    if (!au_font_system("plain", &env.font, &sys_sz)) env.font = au_font{};
    if (!au_font_system("bold", &env.bold, &sys_sz)) env.bold = env.font;
    env.italic = env.font;
    env.bold_italic = env.bold;
    env.size = Env::kBaseSize;

    {
        atlas::TxDiffViewModel vm;
        vm.ApplyDiffJson(sample_diff_json);

        State<bool> open(false);
        State<int> rev(0);
        int commits = 0, discards = 0, closes = 0, last_filter = -1;

        // Standalone closed overlay -> 0 px & non-hittable.
        auto standalone = atlas::TxDiffOverlay(
            Desc{}, &open, &rev, [&] { return to_sheet_data(vm); },
            [&] { ++commits; }, [&] { ++discards; }, [&] { ++closes; });
        const Size closed_standalone = standalone->Measure(env, Constraints{960.0f, 640.0f});
        CHECK(closed_standalone.w == 0.0f && closed_standalone.h == 0.0f,
              "standalone closed TxDiffOverlay measures 0x0");
        standalone->Place(Rect{0.0f, 0.0f, 960.0f, 640.0f});
        CHECK(standalone->HitTest(100.0f, 100.0f) == nullptr,
              "standalone closed TxDiffOverlay is non-hittable");

        // Wrapping overlay -> transparent pass-through when closed.
        Desc base = Button("Base", [] {}).name("base-btn");
        auto overlay = atlas::TxDiffOverlay(
            base, &open, &rev, [&] { return to_sheet_data(vm); },
            [&] { ++commits; }, [&] { ++discards; }, [&] { ++closes; },
            [&](int f) {
                last_filter = f;
                vm.SetFilter(static_cast<atlas::TxFilter>(f));
            });
        overlay->Measure(env, Constraints{960.0f, 640.0f});
        overlay->Place(Rect{0.0f, 0.0f, 960.0f, 640.0f});
        CHECK(overlay->HitTest(20.0f, 12.0f) == base.get(),
              "closed TxDiffOverlay passes HitTest transparently to base");
        CHECK(std::string(overlay->Role()) == base->Role(),
              "closed TxDiffOverlay inherits base Role");

        // Open overlay -> renders at 1.0 & 1.45 scale, handles Commit / Discard / Filter / Close.
        overlay->Open();
        CHECK(open.get() && std::string(overlay->Role()) == "dialog",
              "open TxDiffOverlay reports dialog role");
        for (double scale : {1.0, 1.45}) {
            au_surface* sf = au_surface_new(960, 640, scale);
            CHECK(sf != nullptr, "allocated TxDiffOverlay surface at scale %.2f", scale);
            if (sf) {
                au_clear(sf, env.content);
                overlay->Place(Rect{0.0f, 0.0f, 960.0f, 640.0f});
                overlay->Draw(sf, env);
                au_surface_free(sf);
            }
        }
        CHECK(overlay->HitTest(480.0f, 320.0f) == overlay.get(),
              "open TxDiffOverlay captures HitTest");

        const Rect filter_added = overlay->FilterRect(1);
        overlay->OnPressAt(filter_added.x + 8.0f, filter_added.y + 8.0f, 1);
        CHECK(last_filter == 1 && vm.Filter() == atlas::TxFilter::Added,
              "clicking Added filter pill updates filter");

        const Rect commit_btn = overlay->CommitRect();
        overlay->OnPressAt(commit_btn.x + 10.0f, commit_btn.y + 10.0f, 1);
        CHECK(commits == 1, "clicking Commit button fires on_commit");

        const Rect discard_btn = overlay->DiscardRect();
        overlay->OnPressAt(discard_btn.x + 10.0f, discard_btn.y + 10.0f, 1);
        CHECK(discards == 1, "clicking Discard button fires on_discard");

        au_key esc{};
        esc.pressed = true;
        esc.evdev = 1;
        CHECK(overlay->HandleKey(esc) && !open.get() && closes == 1,
              "Escape closes TxDiffOverlay cleanly");
    }

    // 10. SchemaFormOverlayNode: transparent pass-through when closed; renders BuildSchemaForm when open.
    {
        State<bool> open(false);
        int closes = 0;
        std::string submitted;

        auto standalone = atlas::SchemaFormOverlay(Desc{}, &open, [&] { ++closes; });
        const Size closed_sz = standalone->Measure(env, Constraints{960.0f, 640.0f});
        CHECK(closed_sz.w == 0.0f && closed_sz.h == 0.0f,
              "standalone closed SchemaFormOverlay measures 0x0");
        standalone->Place(Rect{0.0f, 0.0f, 960.0f, 640.0f});
        CHECK(standalone->HitTest(50.0f, 50.0f) == nullptr,
              "standalone closed SchemaFormOverlay is non-hittable");

        Desc base = Button("Base", [] {}).name("form-base-btn");
        auto overlay = atlas::SchemaFormOverlay(base, &open, [&] { ++closes; });
        overlay->Measure(env, Constraints{960.0f, 640.0f});
        overlay->Place(Rect{0.0f, 0.0f, 960.0f, 640.0f});
        CHECK(overlay->HitTest(20.0f, 12.0f) == base.get(),
              "closed SchemaFormOverlay passes HitTest transparently to base");
        std::vector<Node*> closed_kids;
        overlay->Children(&closed_kids);
        CHECK(closed_kids.size() == 1 && closed_kids[0] == base.get(),
              "closed SchemaFormOverlay exposes only base child");

        auto model = SchemaFormModel::FromJson(R"({
          "fields": [
            {"name":"verb","label":"Verb","type":"string","required":true,"default":"resize@v1"},
            {"name":"quality","label":"Quality","type":"int","min":1,"max":100,"default":85}
          ]
        })");
        CHECK(model.has_value(), "batch form schema parses cleanly");
        overlay->Open(std::move(*model), "Run Batch Action", "2 staged items", "Run Batch",
                      [&](const std::string& args) { submitted = args; });
        CHECK(open.get() && std::string(overlay->Role()) == "dialog",
              "open SchemaFormOverlay answers dialog role");

        std::vector<Node*> open_kids;
        overlay->Children(&open_kids);
        CHECK(open_kids.size() == 1 && open_kids[0] == overlay->SheetNode(),
              "open SchemaFormOverlay traps Children to form sheet");

        overlay->Measure(env, Constraints{960.0f, 640.0f});
        overlay->Place(Rect{0.0f, 0.0f, 960.0f, 640.0f});
        for (double scale : {1.0, 1.45}) {
            au_surface* sf = au_surface_new(960, 640, scale);
            CHECK(sf != nullptr, "allocated SchemaFormOverlay surface at scale %.2f", scale);
            if (sf) {
                au_clear(sf, env.content);
                overlay->Draw(sf, env);
                au_surface_free(sf);
            }
        }

        Node* submit_btn = find_named(overlay->SheetNode(), "schema-form-submit");
        CHECK(submit_btn != nullptr, "SchemaFormOverlay contains Run/Submit button");
        CHECK(find_named(overlay->SheetNode(), "schema-form-cancel") != nullptr,
              "SchemaFormOverlay contains Cancel button");
        if (submit_btn) {
            submit_btn->OnPress();
            submit_btn->OnRelease(true);
        }
        CHECK(submitted == R"({"verb":"resize@v1","quality":85})" && !open.get(),
              "submitting valid SchemaFormOverlay emits typed JSON and closes (got '%s')",
              submitted.c_str());
    }

    std::printf("test_atlas_tx_view: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
