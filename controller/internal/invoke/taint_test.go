package invoke

import (
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"sync"
	"testing"

	contract "github.com/antiartificial/aurora/contracts/invoke"
	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

func setupTaintApp(t *testing.T) (*Invoker, *domain.Fake, string, *[]prov.DeclassifyRecord) {
	t.Helper()
	appDir := t.TempDir()
	pkg := filepath.Join(appDir, "taintdemo")
	if err := os.MkdirAll(pkg, 0o755); err != nil {
		t.Fatal(err)
	}
	manifestTOML := `
[app]
id = "org.aurora.taintdemo"
name = "Taint Demo"
version = "0.1.0"
image_hash = "sha256:0000000000000000000000000000000000000000000000000000000000000000"

[capabilities]
network = ["share.example.com"]

[[verb]]
name = "transform@v1"
effect = "write"
accepts = ["text/plain"]
summary = "transform one file"
output = { file = "text/plain" }

[[verb]]
name = "merge@v1"
effect = "write"
cardinality = "many"
accepts = ["text/plain"]
summary = "merge many files"
output = { file = "text/plain" }

[[verb]]
name = "share@v1"
effect = "external"
accepts = ["text/plain"]
capabilities = ["net:share.example.com"]
summary = "send file externally"
output = { file = "text/plain" }
`
	if err := os.WriteFile(filepath.Join(pkg, "manifest.toml"), []byte(manifestTOML), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(pkg, "run"), []byte("#!/bin/sh\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	reg, skipped := apps.Load(appDir)
	if len(skipped) != 0 {
		t.Fatalf("skipped: %v", skipped)
	}
	fk := &domain.Fake{OnRun: writeOut}
	var mu sync.Mutex
	var declassEvents []prov.DeclassifyRecord
	iv := &Invoker{
		Reg:       reg,
		Runner:    fk,
		Approvals: &Approver{AutoApprove: true},
		Logf:      t.Logf,
		Publish: func(topic string, p []byte) error {
			if topic == prov.TopicDeclassified {
				var r prov.DeclassifyRecord
				_ = json.Unmarshal(p, &r)
				mu.Lock()
				declassEvents = append(declassEvents, r)
				mu.Unlock()
			}
			return nil
		},
	}
	return iv, fk, t.TempDir(), &declassEvents
}

func TestTaintPropagatesUnionAcrossSingleAndBatchInputs(t *testing.T) {
	iv, _, dir, _ := setupTaintApp(t)
	in1 := filepath.Join(dir, "a.txt")
	in2 := filepath.Join(dir, "b.txt")
	merged := filepath.Join(dir, "merged.txt")
	chained := filepath.Join(dir, "chained.txt")
	_ = os.WriteFile(in1, []byte("from web"), 0o600)
	_ = os.WriteFile(in2, []byte("from email"), 0o600)

	if err := iv.MarkTaint(in1, []string{"untrusted:web"}); err != nil {
		t.Fatal(err)
	}
	if err := iv.MarkTaint(in2, []string{"pii:email", "untrusted:web"}); err != nil {
		t.Fatal(err)
	}

	// Batch merge verb propagates sound sorted union onto output provenance.
	res, e := iv.Invoke(t.Context(), contract.Request{
		App:    "org.aurora.taintdemo",
		Verb:   "merge@v1",
		Inputs: []string{in1, in2},
		Output: merged,
	})
	if e != nil {
		t.Fatalf("merge@v1 failed: %v (%s)", e, e.Detail)
	}
	wantUnion := []string{"pii:email", "untrusted:web"}
	if res.Provenance == nil || !reflect.DeepEqual(res.Provenance.Taint, wantUnion) {
		t.Fatalf("merged provenance taint = %v, want %v", res.Provenance, wantUnion)
	}
	if got := iv.ActiveTaint(merged); !reflect.DeepEqual(got, wantUnion) {
		t.Fatalf("ActiveTaint(merged) = %v, want %v", got, wantUnion)
	}

	// Chained single-input write verb propagates taint transitively.
	res2, e := iv.Invoke(t.Context(), contract.Request{
		App:    "org.aurora.taintdemo",
		Verb:   "transform@v1",
		Input:  merged,
		Output: chained,
	})
	if e != nil {
		t.Fatalf("transform@v1 failed: %v", e)
	}
	if res2.Provenance == nil || !reflect.DeepEqual(res2.Provenance.Taint, wantUnion) {
		t.Fatalf("chained provenance taint = %v, want %v", res2.Provenance, wantUnion)
	}
}

func TestTaintBlocksExternalVerbUntilExplicitDeclassification(t *testing.T) {
	iv, fk, dir, declassEvents := setupTaintApp(t)
	in := filepath.Join(dir, "secret.txt")
	out := filepath.Join(dir, "shared.txt")
	_ = os.WriteFile(in, []byte("sensitive"), 0o600)
	if err := iv.MarkTaint(in, []string{"untrusted:web", "pii:email"}); err != nil {
		t.Fatal(err)
	}

	// 1. External verb must fail closed naming offending path and both taint labels,
	//    without touching the domain runner at all.
	_, e := iv.Invoke(t.Context(), contract.Request{
		App:    "org.aurora.taintdemo",
		Verb:   "share@v1",
		Input:  in,
		Output: out,
	})
	if e == nil || e.Code != "taint_requires_declassification" {
		t.Fatalf("expected taint_requires_declassification, got %+v", e)
	}
	if !strings.Contains(e.Msg, "pii:email") || !strings.Contains(e.Msg, "untrusted:web") || !strings.Contains(e.Detail, in) {
		t.Fatalf("error must name taint labels and offending path, got msg=%q detail=%q", e.Msg, e.Detail)
	}
	if len(fk.Log()) != 0 {
		t.Fatalf("runner must not be called when taint barrier refuses: %v", fk.Log())
	}

	// 2. Partial declassification clears only the named label; remaining label still blocks.
	d1, e := iv.Declassify("uid1000:session", DeclassifyRequest{
		Path:   in,
		Labels: []string{"untrusted:web"},
		Reason: "checked web origin",
	})
	if e != nil {
		t.Fatalf("partial Declassify failed: %v", e)
	}
	if !d1.OK || !reflect.DeepEqual(d1.Remaining, []string{"pii:email"}) {
		t.Fatalf("unexpected partial declassify result: %+v", d1)
	}
	_, e = iv.Invoke(t.Context(), contract.Request{
		App:    "org.aurora.taintdemo",
		Verb:   "share@v1",
		Input:  in,
		Output: out,
	})
	if e == nil || e.Code != "taint_requires_declassification" || !strings.Contains(e.Msg, "pii:email") || strings.Contains(e.Msg, "untrusted:web") {
		t.Fatalf("expected refusal naming only remaining label pii:email, got %+v", e)
	}

	// 3. Declassifying the remaining label emits chronicle event and unblocks external verb.
	d2, e := iv.Declassify("uid1000:session", DeclassifyRequest{
		Path:   in,
		Labels: []string{"pii:email"},
		Reason: "approved for external share",
	})
	if e != nil {
		t.Fatalf("final Declassify failed: %v", e)
	}
	if !d2.OK || len(d2.Remaining) != 0 || d2.Caller != "uid1000:session" || d2.Reason != "approved for external share" {
		t.Fatalf("unexpected final declassify result: %+v", d2)
	}
	if len(*declassEvents) != 2 || (*declassEvents)[1].Caller != "uid1000:session" || (*declassEvents)[1].Reason != "approved for external share" {
		t.Fatalf("unexpected declassify chronicle events: %+v", *declassEvents)
	}

	res, e := iv.Invoke(t.Context(), contract.Request{
		App:    "org.aurora.taintdemo",
		Verb:   "share@v1",
		Input:  in,
		Output: out,
	})
	if e != nil {
		t.Fatalf("share@v1 should succeed after full declassification, got %v (%s)", e, e.Detail)
	}
	if !res.OK || res.Committed != "external" || len(res.Provenance.Taint) != 0 {
		t.Fatalf("unexpected external verb result: %+v", res)
	}
}

func TestTaintBlocksExportUntilExplicitDeclassification(t *testing.T) {
	iv, _, win, dataDir, _, end := exportEnv(t, true)
	defer end()

	note := filepath.Join(dataDir, "tainted.txt")
	if err := os.WriteFile(note, []byte("secret bytes"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := iv.MarkTaint(note, []string{"untrusted:prompt"}); err != nil {
		t.Fatal(err)
	}

	// Export (effect=external) must refuse tainted file without staging anything.
	_, e := iv.Export(t.Context(), ExportRequest{Domain: win, Path: "/domain/data/tainted.txt"})
	if e == nil || e.Code != "taint_requires_declassification" {
		t.Fatalf("expected taint_requires_declassification on Export, got %+v", e)
	}
	if !strings.Contains(e.Msg, "untrusted:prompt") || !strings.Contains(e.Detail, "/domain/data/tainted.txt") {
		t.Fatalf("export taint error missing label or path: msg=%q detail=%q", e.Msg, e.Detail)
	}

	// Explicitly declassify the host path, then export succeeds.
	if _, e := iv.Declassify("uid1000:session", DeclassifyRequest{
		Path:   note,
		Labels: []string{"untrusted:prompt"},
		Reason: "user reviewed file before drag-out",
	}); e != nil {
		t.Fatalf("Declassify failed: %v", e)
	}
	res, e := iv.Export(t.Context(), ExportRequest{Domain: win, Path: "/domain/data/tainted.txt"})
	if e != nil {
		t.Fatalf("Export after declassification failed: %v (%s)", e, e.Detail)
	}
	if !res.OK || res.Access != prov.AccessStaged {
		t.Fatalf("unexpected export result: %+v", res)
	}
}

func TestDeclassifyValidation(t *testing.T) {
	iv := &Invoker{Runner: &domain.Fake{}}
	for _, tc := range []struct {
		name   string
		caller string
		req    DeclassifyRequest
	}{
		{"empty caller", "", DeclassifyRequest{Path: "/tmp/a", Labels: []string{"a"}, Reason: "ok"}},
		{"relative path", "uid1000:s", DeclassifyRequest{Path: "rel/a", Labels: []string{"a"}, Reason: "ok"}},
		{"traversal path", "uid1000:s", DeclassifyRequest{Path: "/tmp/../etc/passwd", Labels: []string{"a"}, Reason: "ok"}},
		{"empty labels", "uid1000:s", DeclassifyRequest{Path: "/tmp/a", Labels: nil, Reason: "ok"}},
		{"bad label", "uid1000:s", DeclassifyRequest{Path: "/tmp/a", Labels: []string{"bad label"}, Reason: "ok"}},
		{"empty reason", "uid1000:s", DeclassifyRequest{Path: "/tmp/a", Labels: []string{"a"}, Reason: "   "}},
	} {
		if _, e := iv.Declassify(tc.caller, tc.req); e == nil || e.Code != "bad_request" {
			t.Errorf("%s: got %+v, want bad_request", tc.name, e)
		}
	}
}
