package launcher

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"

	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/contracts/invoke"
)

type recordedCall struct {
	Verb string
	Body []byte
}

type opsFake struct {
	*fakeBackend
	calls    []recordedCall
	reply    map[string]any
	callErr  error
	logItems []proto.Envelope
}

func newOpsFake() *opsFake {
	return &opsFake{
		fakeBackend: newFake(),
		reply:       map[string]any{},
	}
}

func (f *opsFake) Call(_ context.Context, verb string, req, resp any) error {
	b, err := json.Marshal(req)
	if err != nil {
		return err
	}
	f.calls = append(f.calls, recordedCall{Verb: verb, Body: b})
	if f.callErr != nil {
		return f.callErr
	}
	if f.err != nil {
		return f.err
	}
	r, ok := f.reply[verb]
	if !ok {
		return errors.New("unexpected verb " + verb)
	}
	raw, err := json.Marshal(r)
	if err != nil {
		return err
	}
	return json.Unmarshal(raw, resp)
}

func (f *opsFake) ReadLog(context.Context) ([]proto.Envelope, error) {
	if f.err != nil {
		return nil, f.err
	}
	return f.logItems, nil
}

func runOps(t *testing.T, f *opsFake, args ...string) (int, string, string) {
	t.Helper()
	env, out, errb := harness(f.fakeBackend, "")
	env.Backend = func(string, time.Duration) invoke.Backend { return f }
	code := Run(env, args)
	return code, out.String(), errb.String()
}

func decodeMap(t *testing.T, raw []byte) map[string]any {
	t.Helper()
	var m map[string]any
	if err := json.Unmarshal(raw, &m); err != nil {
		t.Fatalf("unmarshal %q: %v", string(raw), err)
	}
	return m
}

func TestCancelCleanAndPartialAndJSON(t *testing.T) {
	f := newOpsFake()
	f.reply["registry.cancel@v1"] = CancelResult{
		OK:              true,
		RequestID:       "req-clean-1",
		App:             "org.aurora.lumen",
		Verb:            "resize@v1",
		Domain:          "lumen-1",
		Effect:          "write",
		State:           "cancelled",
		ElapsedMS:       42,
		Clean:           true,
		CancelSemantics: "clean_discard",
		Note:            "cancelled cleanly; output file discarded",
	}

	code, out, errb := runOps(t, f, "cancel", "req-clean-1")
	if code != 0 {
		t.Fatalf("clean cancel exit=%d err=%s", code, errb)
	}
	if len(f.calls) != 1 || f.calls[0].Verb != "registry.cancel@v1" {
		t.Fatalf("calls = %+v", f.calls)
	}
	reqMap := decodeMap(t, f.calls[0].Body)
	if reqMap["request_id"] != "req-clean-1" {
		t.Errorf("request_id = %v, want req-clean-1", reqMap["request_id"])
	}
	mustContain(t, out, "Cancelled req-clean-1", "[CLEAN]", "org.aurora.lumen", "resize@v1", "clean_discard", "42ms", "output file discarded")

	// Partial / not-undone cancel.
	f.reply["registry.cancel@v1"] = CancelResult{
		OK:              true,
		RequestID:       "req-partial-2",
		App:             "org.aurora.batch",
		Verb:            "pack@v1",
		Effect:          "write",
		State:           "cancelled",
		ElapsedMS:       180,
		Clean:           false,
		CancelSemantics: "partial_dir",
		Committed:       "local",
		Note:            "cancelling is not undoing: files already written into the output directory remain",
	}
	code, out, errb = runOps(t, f, "cancel", "req-partial-2")
	if code != 0 {
		t.Fatalf("partial cancel exit=%d err=%s", code, errb)
	}
	mustContain(t, out, "req-partial-2", "[PARTIAL / NOT UNDONE]", "committed: local", "cancelling is not undoing")

	// JSON output mode.
	code, out, errb = runOps(t, f, "cancel", "req-partial-2", "--json")
	if code != 0 {
		t.Fatalf("cancel --json exit=%d err=%s", code, errb)
	}
	var got CancelResult
	if err := json.Unmarshal([]byte(out), &got); err != nil {
		t.Fatalf("json decode failed: %v\n%s", err, out)
	}
	if got.RequestID != "req-partial-2" || got.Clean || got.Committed != "local" || got.CancelSemantics != "partial_dir" {
		t.Errorf("unexpected JSON result: %+v", got)
	}

	// Usage errors.
	for _, args := range [][]string{{"cancel"}, {"cancel", "a", "b"}} {
		if code, _, _ := runOps(t, f, args...); code != 2 {
			t.Errorf("%v: exit=%d, want 2", args, code)
		}
	}
}

func TestTxBeginDiffCommitDiscard(t *testing.T) {
	dir := t.TempDir()
	f := newOpsFake()
	f.reply["registry.tx.begin@v1"] = TxBeginResult{
		OK:          true,
		TxID:        "tx-abc123",
		BaseDir:     dir,
		SnapshotDir: dir + ".snap",
		Domain:      "agent-bot",
		Label:       "refactor",
		State:       "open",
		CreatedAt:   "2026-12-26T20:00:00Z",
	}

	// begin (human)
	code, out, errb := runOps(t, f, "tx", "begin", dir, "--domain", "agent-bot", "--label", "refactor")
	if code != 0 {
		t.Fatalf("tx begin exit=%d err=%s", code, errb)
	}
	reqMap := decodeMap(t, f.calls[0].Body)
	if f.calls[0].Verb != "registry.tx.begin@v1" || reqMap["base_dir"] != dir || reqMap["domain"] != "agent-bot" || reqMap["label"] != "refactor" {
		t.Errorf("unexpected begin call: verb=%s body=%s", f.calls[0].Verb, f.calls[0].Body)
	}
	mustContain(t, out, "Transaction tx-abc123 (open)", dir, dir+".snap", "domain:", "agent-bot", "label:", "refactor")

	// diff with added, modified, deleted + provenance + taint
	diffReply := TxDiffResult{
		OK:          true,
		TxID:        "tx-abc123",
		BaseDir:     dir,
		SnapshotDir: dir + ".snap",
		State:       "open",
		Summary:     TxDiffSummary{Added: 1, Modified: 1, Deleted: 1, Total: 3},
		Changes: []TxFileChange{
			{
				Path:   "new.png",
				Kind:   "added",
				SHA256: "abcdef0123456789",
				Size:   256,
				Provenance: &TxProvenance{
					App:       "org.aurora.lumen",
					Verb:      "resize@v1",
					Domain:    "domain:lumen:1",
					Committed: "local",
					Inputs:    []string{"/work/src.png"},
					TS:        "2026-12-26T20:01:00Z",
				},
				Taint: []string{"secret", "pii"},
			},
			{
				Path:      "notes.txt",
				Kind:      "modified",
				SHA256:    "1122334455667788",
				OldSHA256: "0011223344556677",
				Size:      140,
				OldSize:   100,
			},
			{
				Path:      "old.tmp",
				Kind:      "deleted",
				OldSHA256: "deadbeefcafebabe",
				OldSize:   64,
			},
		},
	}
	f.reply["registry.tx.diff@v1"] = diffReply

	code, out, errb = runOps(t, f, "tx", "diff", "tx-abc123")
	if code != 0 {
		t.Fatalf("tx diff exit=%d err=%s", code, errb)
	}
	mustContain(t, out,
		"Transaction tx-abc123 (open)", "+1 ~1 -1 (3 total)",
		"+ new.png", "added", "256 B", "sha256=abcdef012345",
		"provenance:", "org.aurora.lumen resize@v1", "domain=domain:lumen:1", "inputs=/work/src.png",
		"taint: secret, pii",
		"~ notes.txt", "modified", "100 -> 140 B",
		"- old.tmp", "deleted", "64 B", "old_sha256=deadbeefcafe",
	)

	// diff --json
	code, out, errb = runOps(t, f, "tx", "diff", "tx-abc123", "--json")
	if code != 0 {
		t.Fatalf("tx diff --json exit=%d err=%s", code, errb)
	}
	var gotDiff TxDiffResult
	if err := json.Unmarshal([]byte(out), &gotDiff); err != nil {
		t.Fatalf("diff json: %v\n%s", err, out)
	}
	if len(gotDiff.Changes) != 3 || gotDiff.Summary.Total != 3 || !reflect.DeepEqual(gotDiff.Changes[0].Taint, []string{"secret", "pii"}) {
		t.Errorf("unexpected diff json: %+v", gotDiff)
	}

	// commit
	f.reply["registry.tx.commit@v1"] = TxCommitResult{
		OK:          true,
		TxID:        "tx-abc123",
		BaseDir:     dir,
		State:       "committed",
		Summary:     TxDiffSummary{Added: 1, Modified: 1, Deleted: 1, Total: 3},
		Changes:     diffReply.Changes,
		CommittedAt: "2026-12-26T20:02:00Z",
	}
	code, out, errb = runOps(t, f, "tx", "commit", "tx-abc123")
	if code != 0 {
		t.Fatalf("tx commit exit=%d err=%s", code, errb)
	}
	mustContain(t, out, "Committed transaction tx-abc123 (committed)", "+1 ~1 -1 (3 total)", "committed_at:", "new.png", "taint: secret, pii")

	code, out, errb = runOps(t, f, "tx", "commit", "tx-abc123", "--json")
	if code != 0 {
		t.Fatalf("tx commit --json exit=%d err=%s", code, errb)
	}
	var gotCommit TxCommitResult
	if err := json.Unmarshal([]byte(out), &gotCommit); err != nil || gotCommit.State != "committed" {
		t.Fatalf("commit json err=%v res=%+v", err, gotCommit)
	}

	// discard
	f.reply["registry.tx.discard@v1"] = TxDiscardResult{
		OK:          true,
		TxID:        "tx-abc123",
		BaseDir:     dir,
		State:       "discarded",
		DiscardedAt: "2026-12-26T20:03:00Z",
	}
	code, out, errb = runOps(t, f, "tx", "discard", "tx-abc123")
	if code != 0 {
		t.Fatalf("tx discard exit=%d err=%s", code, errb)
	}
	mustContain(t, out, "Discarded transaction tx-abc123 (discarded)", "discarded_at:")

	code, out, errb = runOps(t, f, "tx", "discard", "tx-abc123", "--json")
	if code != 0 {
		t.Fatalf("tx discard --json exit=%d err=%s", code, errb)
	}
	var gotDiscard TxDiscardResult
	if err := json.Unmarshal([]byte(out), &gotDiscard); err != nil || gotDiscard.State != "discarded" {
		t.Fatalf("discard json err=%v res=%+v", err, gotDiscard)
	}

	// Usage errors.
	for _, args := range [][]string{
		{"tx"}, {"tx", "bogus"}, {"tx", "begin"}, {"tx", "diff"}, {"tx", "commit"}, {"tx", "discard"},
		{"tx", "diff", "a", "b"},
	} {
		if code, _, _ := runOps(t, f, args...); code != 2 {
			t.Errorf("%v: exit=%d, want 2", args, code)
		}
	}
}

func TestAgentSpawnListStop(t *testing.T) {
	dir := t.TempDir()
	roDir := filepath.Join(dir, "docs")
	rwDir := filepath.Join(dir, "out")
	f := newOpsFake()

	spawnReply := AgentDomainInfo{
		OK:         true,
		Domain:     "agent-coder-11223344-aabbccdd",
		Identity:   "domain:agent-coder-11223344-aabbccdd:9988",
		Attested:   true,
		Slug:       "coder",
		Roots:      []AgentRootGrant{{Path: roDir, Mode: "ro"}, {Path: rwDir, Mode: "rw"}},
		Verbs:      []string{"org.aurora.lumen/resize@v1"},
		UIServices: []string{"ui.atlas"},
		Handles: []AgentCap{
			{ID: "cap-1", Resource: "file:" + roDir, Rights: "read", Holder: "domain:agent-coder-11223344-aabbccdd:9988", Access: "mounted"},
			{ID: "cap-2", Resource: "service:org.aurora.lumen/resize@v1", Rights: "use", Holder: "domain:agent-coder-11223344-aabbccdd:9988"},
		},
		CreatedAt: "2026-12-26T20:10:00Z",
	}
	f.reply["registry.agent.spawn@v1"] = spawnReply

	code, out, errb := runOps(t, f, "agent", "spawn", "coder",
		"--root", "ro:"+roDir,
		"--root", "rw:"+rwDir,
		"--verb", "org.aurora.lumen/resize@v1",
		"--ui", "ui.atlas",
		"--ttl", "300",
	)
	if code != 0 {
		t.Fatalf("agent spawn exit=%d err=%s", code, errb)
	}
	if len(f.calls) != 1 || f.calls[0].Verb != "registry.agent.spawn@v1" {
		t.Fatalf("calls = %+v", f.calls)
	}
	var sentSpawn AgentSpawnRequest
	if err := json.Unmarshal(f.calls[0].Body, &sentSpawn); err != nil {
		t.Fatal(err)
	}
	if sentSpawn.Slug != "coder" || sentSpawn.TTLSeconds != 300 ||
		len(sentSpawn.Roots) != 2 || sentSpawn.Roots[0] != (AgentRootGrant{Path: roDir, Mode: "ro"}) || sentSpawn.Roots[1] != (AgentRootGrant{Path: rwDir, Mode: "rw"}) ||
		!reflect.DeepEqual(sentSpawn.Verbs, []string{"org.aurora.lumen/resize@v1"}) ||
		!reflect.DeepEqual(sentSpawn.UIServices, []string{"ui.atlas"}) {
		t.Errorf("unexpected spawn payload: %+v", sentSpawn)
	}
	mustContain(t, out,
		"Agent domain agent-coder-11223344-aabbccdd", "slug=coder", "[attested]", "(2 handle(s))",
		"ro:"+roDir, "rw:"+rwDir, "org.aurora.lumen/resize@v1", "ui.atlas",
		"cap-1", "cap-2", "rights=read", "access=mounted",
	)

	// spawn --json
	code, out, errb = runOps(t, f, "agent", "spawn", "coder", "--json")
	if code != 0 {
		t.Fatalf("agent spawn --json exit=%d err=%s", code, errb)
	}
	var gotSpawn AgentDomainInfo
	if err := json.Unmarshal([]byte(out), &gotSpawn); err != nil || gotSpawn.Domain != spawnReply.Domain {
		t.Fatalf("spawn json err=%v res=%+v", err, gotSpawn)
	}

	// list empty
	f.reply["registry.agent.list@v1"] = AgentListResult{OK: true, Domains: nil}
	code, out, errb = runOps(t, f, "agent", "list")
	if code != 0 {
		t.Fatalf("agent list empty exit=%d err=%s", code, errb)
	}
	mustContain(t, out, "no active agent domains")

	code, out, errb = runOps(t, f, "agent", "list", "--json")
	if code != 0 || !strings.Contains(out, `"domains": []`) {
		t.Fatalf("agent list empty json code=%d out=%s err=%s", code, out, errb)
	}

	// list populated
	f.reply["registry.agent.list@v1"] = AgentListResult{OK: true, Domains: []AgentDomainInfo{spawnReply}}
	code, out, errb = runOps(t, f, "agent", "list")
	if code != 0 {
		t.Fatalf("agent list exit=%d err=%s", code, errb)
	}
	mustContain(t, out, spawnReply.Domain, "slug=coder", spawnReply.Identity)

	// stop by domain
	f.reply["registry.agent.stop@v1"] = AgentStopResult{
		OK:          true,
		Domain:      spawnReply.Domain,
		Identity:    spawnReply.Identity,
		RevokedCaps: []string{"cap-1", "cap-2"},
		StoppedAt:   "2026-12-26T20:15:00Z",
	}
	code, out, errb = runOps(t, f, "agent", "stop", spawnReply.Domain)
	if code != 0 {
		t.Fatalf("agent stop exit=%d err=%s", code, errb)
	}
	var sentStop AgentStopRequest
	_ = json.Unmarshal(f.calls[len(f.calls)-1].Body, &sentStop)
	if sentStop.Domain != spawnReply.Domain || sentStop.Identity != "" {
		t.Errorf("unexpected stop req: %+v", sentStop)
	}
	mustContain(t, out, "Stopped agent domain "+spawnReply.Domain, "revoked_caps: 2 (cap-1, cap-2)")

	// stop by --identity + --json
	code, out, errb = runOps(t, f, "agent", "stop", "--identity", spawnReply.Identity, "--json")
	if code != 0 {
		t.Fatalf("agent stop --identity exit=%d err=%s", code, errb)
	}
	sentStop = AgentStopRequest{}
	_ = json.Unmarshal(f.calls[len(f.calls)-1].Body, &sentStop)
	if sentStop.Identity != spawnReply.Identity || sentStop.Domain != "" {
		t.Errorf("unexpected stop --identity req: %+v", sentStop)
	}
	var gotStop AgentStopResult
	if err := json.Unmarshal([]byte(out), &gotStop); err != nil || len(gotStop.RevokedCaps) != 2 {
		t.Fatalf("stop json err=%v res=%+v", err, gotStop)
	}

	// Usage validation errors.
	for _, args := range [][]string{
		{"agent"},
		{"agent", "bogus"},
		{"agent", "spawn"},
		{"agent", "spawn", "bot", "--root", "/missing/mode"},
		{"agent", "spawn", "bot", "--root", "exec:/tmp"},
		{"agent", "spawn", "bot", "--root", "ro:"},
		{"agent", "spawn", "bot", "--ui", "atlas"},
		{"agent", "spawn", "bot", "--ttl", "-5"},
		{"agent", "list", "extra"},
		{"agent", "stop"},
		{"agent", "stop", "dom", "--identity", "domain:dom:1"},
	} {
		if code, _, _ := runOps(t, f, args...); code != 2 {
			t.Errorf("%v: exit=%d, want 2", args, code)
		}
	}
}

func TestDeclassifyCommand(t *testing.T) {
	f := newOpsFake()
	target := filepath.Join(t.TempDir(), "report.pdf")
	f.reply["registry.declassify@v1"] = DeclassifyResult{
		OK:        true,
		Caller:    "uid1000:aurora",
		Path:      target,
		Labels:    []string{"pii", "secret"},
		Remaining: []string{"internal"},
		Reason:    "reviewed for customer share",
		TS:        "2026-12-26T20:20:00Z",
	}

	code, out, errb := runOps(t, f, "declassify", target, "--label", "secret", "--label", "pii", "--reason", "reviewed for customer share")
	if code != 0 {
		t.Fatalf("declassify exit=%d err=%s", code, errb)
	}
	if len(f.calls) != 1 || f.calls[0].Verb != "registry.declassify@v1" {
		t.Fatalf("calls = %+v", f.calls)
	}
	var sent DeclassifyRequest
	_ = json.Unmarshal(f.calls[0].Body, &sent)
	if sent.Path != target || !reflect.DeepEqual(sent.Labels, []string{"secret", "pii"}) || sent.Reason != "reviewed for customer share" {
		t.Errorf("unexpected declassify req: %+v", sent)
	}
	mustContain(t, out, "Declassified "+target, "labels:    pii, secret", "remaining: internal", "reason:    reviewed for customer share", "caller:    uid1000:aurora")

	// Empty remaining + --json.
	f.reply["registry.declassify@v1"] = DeclassifyResult{
		OK:     true,
		Caller: "uid1000:aurora",
		Path:   target,
		Labels: []string{"internal"},
		Reason: "all clear",
		TS:     "2026-12-26T20:21:00Z",
	}
	code, out, _ = runOps(t, f, "declassify", target, "--label", "internal", "--reason", "all clear")
	if code != 0 {
		t.Fatalf("declassify clear exit=%d", code)
	}
	mustContain(t, out, "remaining: none")

	code, out, _ = runOps(t, f, "declassify", target, "--label", "internal", "--reason", "all clear", "--json")
	if code != 0 {
		t.Fatalf("declassify --json exit=%d", code)
	}
	var got DeclassifyResult
	if err := json.Unmarshal([]byte(out), &got); err != nil || got.Path != target || got.Reason != "all clear" {
		t.Fatalf("declassify json err=%v res=%+v", err, got)
	}

	// Usage validation errors.
	for _, args := range [][]string{
		{"declassify"},
		{"declassify", target, "--reason", "r"},
		{"declassify", target, "--label", "secret"},
		{"declassify", target, "--label", "secret", "--reason", "   "},
		{"declassify", target, "--label", "   ", "--reason", "r"},
		{"declassify", target, "extra", "--label", "secret", "--reason", "r"},
	} {
		if code, _, _ := runOps(t, f, args...); code != 2 {
			t.Errorf("%v: exit=%d, want 2", args, code)
		}
	}
}

func TestExportCommand(t *testing.T) {
	f := newOpsFake()
	f.reply["registry.export@v1"] = ExportResult{
		OK:            true,
		App:           "org.aurora.lumen",
		Domain:        "lumen-win-1",
		Verb:          "registry.export@v1",
		Effect:        "external",
		ExportID:      "exp-001122",
		StagedPath:    "/run/user/1000/aurora/exports/exp-001122/photo.png",
		SourceObject:  "file:/domain/data/photo.png",
		DerivedRights: "read",
		Access:        "staged",
		TTLSeconds:    300,
		Cap:           "cap-exp-1",
	}

	code, out, errb := runOps(t, f, "export", "lumen-win-1", "/domain/data/photo.png", "--app", "org.aurora.lumen")
	if code != 0 {
		t.Fatalf("export exit=%d err=%s", code, errb)
	}
	if len(f.calls) != 1 || f.calls[0].Verb != "registry.export@v1" {
		t.Fatalf("calls = %+v", f.calls)
	}
	var sent ExportRequest
	_ = json.Unmarshal(f.calls[0].Body, &sent)
	if sent.Domain != "lumen-win-1" || sent.Path != "/domain/data/photo.png" || sent.App != "org.aurora.lumen" || sent.Mode != "ro" {
		t.Errorf("unexpected export req: %+v", sent)
	}
	mustContain(t, out,
		"Exported file:/domain/data/photo.png from lumen-win-1 (org.aurora.lumen)",
		"export_id:   exp-001122",
		"staged_path: /run/user/1000/aurora/exports/exp-001122/photo.png",
		"rights:      read (access=staged, ttl=300s)",
		"cap:         cap-exp-1",
	)

	// --json
	code, out, errb = runOps(t, f, "export", "lumen-win-1", "/domain/data/photo.png", "--json")
	if code != 0 {
		t.Fatalf("export --json exit=%d err=%s", code, errb)
	}
	var got ExportResult
	if err := json.Unmarshal([]byte(out), &got); err != nil || got.ExportID != "exp-001122" || got.TTLSeconds != 300 {
		t.Fatalf("export json err=%v res=%+v", err, got)
	}

	// Usage validation errors (including non-absolute guest path).
	for _, args := range [][]string{
		{"export"},
		{"export", "lumen-win-1"},
		{"export", "lumen-win-1", "relative/photo.png"},
		{"export", "lumen-win-1", "/domain/data/a.png", "extra"},
	} {
		if code, _, _ := runOps(t, f, args...); code != 2 {
			t.Errorf("%v: exit=%d, want 2", args, code)
		}
	}
}

func TestChronicleAliasMatchesActivity(t *testing.T) {
	logDir := writeChronicleChainLog(t)
	f := newOpsFake()

	codeAct, outAct, errAct := runOps(t, f, "activity", "--log", logDir)
	codeChr, outChr, errChr := runOps(t, f, "chronicle", "--log", logDir)
	if codeAct != 0 || codeChr != 0 {
		t.Fatalf("activity=%d (%s) chronicle=%d (%s)", codeAct, errAct, codeChr, errChr)
	}
	if outAct != outChr {
		t.Fatalf("chronicle output diverged from activity:\n--- activity ---\n%s\n--- chronicle ---\n%s", outAct, outChr)
	}

	// Also verify chronicle works via live LogReader backend (empty and populated).
	codeLive, outLive, errLive := runOps(t, f, "chronicle")
	if codeLive != 0 {
		t.Fatalf("chronicle live exit=%d err=%s", codeLive, errLive)
	}
	mustContain(t, outLive, "no activity in the log")

	var lb logBuilder
	p1, _ := json.Marshal(map[string]any{"app": "org.aurora.lumen", "verb": "resize@v1", "input": "/a.png", "output": "/b.png"})
	id1 := lb.add(proto.Envelope{From: "uid1000:aurora", To: "registry", Kind: proto.KindRequest, Verb: verbInvoke}, string(p1))
	lb.reply(id1, `{"ok":true,"output":"/b.png","committed":"local"}`)
	f.logItems = lb.out
	codeLive, outLive, errLive = runOps(t, f, "chronicle")
	if codeLive != 0 {
		t.Fatalf("chronicle live populated exit=%d err=%s", codeLive, errLive)
	}
	mustContain(t, outLive, "org.aurora.lumen", "resize@v1", "/b.png")

	// Help mentions chronicle and exits 0.
	codeH, _, errH := runOps(t, f, "chronicle", "-h")
	if codeH != 0 || !strings.Contains(errH, "aurora chronicle") {
		t.Fatalf("chronicle -h: code=%d err=%q", codeH, errH)
	}
}

func TestOpenMultiInputBatchAndBackwardsCompat(t *testing.T) {
	p1, jpgP, _ := writeImages(t)
	p2 := filepath.Join(filepath.Dir(p1), "second.png")
	b, err := os.ReadFile(p1)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p2, b, 0o644); err != nil {
		t.Fatal(err)
	}

	be := newFake()
	be.verbs = append(be.verbs, invoke.Verb{
		Name:        "resize_batch@v1",
		App:         "org.aurora.lumen",
		Effect:      "write",
		Cardinality: "many",
		Accepts:     []string{"image/*"},
		Summary:     "Batch resize",
	})
	be.desc["resize_batch@v1"] = invoke.Description{
		Cardinality: "many",
		Input:       map[string]json.RawMessage{"width": raw(`"int?"`)},
	}

	// 1. Multi-input batch open populates Inputs and keeps Input == Inputs[0].
	env, out, errb := harness(be, "")
	code := Run(env, []string{"open", p1, p2, "--verb", "resize_batch@v1", "--app", "org.aurora.lumen", "--arg", "width=512", "--output", "/tmp/out"})
	if code != 0 {
		t.Fatalf("batch open exit=%d\nout:%s\nerr:%s", code, out, errb)
	}
	if len(be.invokes) != 1 {
		t.Fatalf("invokes = %+v", be.invokes)
	}
	req := be.invokes[0]
	if req.App != "org.aurora.lumen" || req.Verb != "resize_batch@v1" || req.Output != "/tmp/out" {
		t.Errorf("bad batch request metadata: %+v", req)
	}
	if req.Input != p1 || !reflect.DeepEqual(req.Inputs, []string{p1, p2}) || !reflect.DeepEqual(req.AllInputs(), []string{p1, p2}) {
		t.Errorf("bad batch inputs: Input=%q Inputs=%v AllInputs=%v", req.Input, req.Inputs, req.AllInputs())
	}
	mustContain(t, out.String(), p1, p2, "2 inputs", "output: /tmp/out")

	// 2. Mixed MIMEs (png + jpg) filter to verbs accepting both; export@v1 (png-only) is excluded.
	be.invokes = nil
	env, out, errb = harness(be, "")
	code = Run(env, []string{"open", p1, jpgP, "--verb", "export@v1", "--app", "org.aurora.lumen"})
	if code != 1 || len(be.invokes) != 0 {
		t.Fatalf("png-only verb should be rejected for png+jpg: code=%d invokes=%d err=%s", code, len(be.invokes), errb)
	}
	env, out, errb = harness(be, "")
	code = Run(env, []string{"open", p1, jpgP, "--verb", "resize_batch@v1", "--app", "org.aurora.lumen", "--arg", "width=256", "--output", "/tmp/out"})
	if code != 0 || len(be.invokes) != 1 || !reflect.DeepEqual(be.invokes[0].Inputs, []string{p1, jpgP}) {
		t.Fatalf("mixed image/* batch failed: code=%d invokes=%+v err=%s", code, be.invokes, errb)
	}

	// 3. Interactive multi-file picker narrows to cardinality=many verbs when available.
	be.invokes = nil
	env, out, errb = harness(be, "1\n\n") // pick 1 (resize_batch@v1), skip optional width
	code = Run(env, []string{"open", p1, p2})
	if code != 0 || len(be.invokes) != 1 || be.invokes[0].Verb != "resize_batch@v1" {
		t.Fatalf("interactive batch pick failed: code=%d invokes=%+v out=%s err=%s", code, be.invokes, out, errb)
	}

	// 4. Single-file open stays 100% backwards-compatible (Inputs is nil).
	be.invokes = nil
	env, out, errb = harness(be, "")
	code = Run(env, []string{"open", p1, "--verb", "resize", "--arg", "width=320", "--output", "/tmp/single.png"})
	if code != 0 || len(be.invokes) != 1 {
		t.Fatalf("single open failed: code=%d err=%s", code, errb)
	}
	if be.invokes[0].Input != p1 || len(be.invokes[0].Inputs) != 0 {
		t.Errorf("single open must keep Inputs empty: %+v", be.invokes[0])
	}

	// 5. Zero files is a usage error (exit 2).
	env, _, _ = harness(be, "")
	if code := Run(env, []string{"open"}); code != 2 {
		t.Errorf("open with 0 files: exit=%d, want 2", code)
	}
}

func TestOpsBackendErrorAndUnsupportedBackendAndHelp(t *testing.T) {
	// Plain fakeBackend does not implement RegistryCaller -> clean exit 1.
	env, _, errb := harness(newFake(), "")
	if code := Run(env, []string{"cancel", "req-1"}); code != 1 || !strings.Contains(errb.String(), "does not support operator registry calls") {
		t.Fatalf("unsupported backend: code=%d err=%s", code, errb)
	}

	// Registry error propagates as exit 1 with hint.
	f := newOpsFake()
	f.callErr = invoke.ErrRegistryAbsent
	if code, _, errb := runOps(t, f, "agent", "list"); code != 1 || !strings.Contains(errb, "controllerd") {
		t.Fatalf("registry absent: code=%d err=%s", code, errb)
	}

	// Every new command/subcommand accepts -h and exits 0.
	helpCases := [][]string{
		{"cancel", "-h"},
		{"tx", "-h"},
		{"tx", "begin", "-h"},
		{"tx", "diff", "-h"},
		{"tx", "commit", "-h"},
		{"tx", "discard", "-h"},
		{"agent", "-h"},
		{"agent", "spawn", "-h"},
		{"agent", "list", "-h"},
		{"agent", "stop", "-h"},
		{"declassify", "-h"},
		{"export", "-h"},
		{"chronicle", "-h"},
	}
	for _, args := range helpCases {
		if code, _, _ := runOps(t, f, args...); code != 0 {
			t.Errorf("%v: exit=%d, want 0", args, code)
		}
	}
}
