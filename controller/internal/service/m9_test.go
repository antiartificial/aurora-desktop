package service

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

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/capbus"
	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/invoke"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

func TestTxSessionOnlyRefusesDomainCallers(t *testing.T) {
	reg, _ := apps.Load("../../testdata/apps")
	svc := &Service{
		Reg: reg,
		Inv: &invoke.Invoker{Reg: reg, Runner: &domain.Fake{}, Snapshotter: &domain.FakeSnapshotter{}},
	}
	for _, verb := range []string{
		"registry.tx.begin@v1",
		"registry.tx.diff@v1",
		"registry.tx.commit@v1",
		"registry.tx.discard@v1",
	} {
		_, e := svc.dispatch(proto.Envelope{
			From:    "domain:agent-photo-11223344:aabbccdd",
			Verb:    verb,
			Payload: json.RawMessage(`{"tx_id":"tx-1","base_dir":"/tmp"}`),
		})
		if e == nil || e.Code != "not_permitted" {
			t.Errorf("%s: expected not_permitted for domain caller, got %+v", verb, e)
		}
	}
}

func TestTxBeginNonBtrfsLoudRefusalOverBus(t *testing.T) {
	dir := t.TempDir()
	if domain.OnBtrfs(dir) {
		t.Skipf("temp dir %s is on btrfs; skipping non-btrfs refusal test", dir)
	}
	e := start(t, &domain.Fake{}, "../../testdata/apps")
	_, err := e.call(t, "registry.tx.begin@v1", map[string]any{"base_dir": dir})
	var re *client.RemoteError
	if !errors.As(err, &re) || re.Code != "snapshot_unsupported" {
		t.Fatalf("want snapshot_unsupported RemoteError, got %v", err)
	}
}

func TestTxCommitAndDiscardOverBus(t *testing.T) {
	e := start(t, &domain.Fake{}, "../../testdata/apps")
	e.inv.Snapshotter = &domain.FakeSnapshotter{}

	sub := e.dial()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if err := sub.Subscribe(ctx, prov.TopicTxCommitted); err != nil {
		t.Fatal(err)
	}
	if err := sub.Subscribe(ctx, prov.TopicTxDiscarded); err != nil {
		t.Fatal(err)
	}

	base := filepath.Join(e.dir, "work")
	if err := os.MkdirAll(base, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(base, "a.txt"), []byte("v1"), 0o600); err != nil {
		t.Fatal(err)
	}

	// Begin -> edit -> Diff -> Commit.
	raw, err := e.call(t, "registry.tx.begin@v1", map[string]any{"base_dir": base, "label": "commit-test"})
	if err != nil {
		t.Fatalf("tx.begin: %v", err)
	}
	var beg invoke.TxBeginResult
	_ = json.Unmarshal(raw, &beg)
	if !beg.OK || beg.TxID == "" || beg.SnapshotDir == "" {
		t.Fatalf("unexpected begin reply: %+v", beg)
	}
	_ = os.WriteFile(filepath.Join(beg.SnapshotDir, "a.txt"), []byte("v2"), 0o600)
	_ = os.WriteFile(filepath.Join(beg.SnapshotDir, "b.txt"), []byte("added"), 0o600)

	diffRaw, err := e.call(t, "registry.tx.diff@v1", map[string]any{"tx_id": beg.TxID})
	if err != nil {
		t.Fatalf("tx.diff: %v", err)
	}
	var diff invoke.TxDiffResult
	_ = json.Unmarshal(diffRaw, &diff)
	if diff.Summary.Added != 1 || diff.Summary.Modified != 1 || diff.Summary.Total != 2 {
		t.Fatalf("unexpected diff: %+v", diff)
	}

	comRaw, err := e.call(t, "registry.tx.commit@v1", map[string]any{"tx_id": beg.TxID})
	if err != nil {
		t.Fatalf("tx.commit: %v", err)
	}
	var com invoke.TxCommitResult
	_ = json.Unmarshal(comRaw, &com)
	if !com.OK || com.State != "committed" {
		t.Fatalf("unexpected commit reply: %+v", com)
	}
	if b, _ := os.ReadFile(filepath.Join(base, "a.txt")); string(b) != "v2" {
		t.Fatalf("base a.txt = %q, want v2", b)
	}
	select {
	case ev := <-sub.Events():
		if ev.Topic != prov.TopicTxCommitted {
			t.Fatalf("expected %s, got %s", prov.TopicTxCommitted, ev.Topic)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for tx.committed")
	}

	// Second tx: Begin -> mutate -> Discard.
	raw2, err := e.call(t, "registry.tx.begin@v1", map[string]any{"base_dir": base, "label": "discard-test"})
	if err != nil {
		t.Fatalf("tx.begin #2: %v", err)
	}
	var beg2 invoke.TxBeginResult
	_ = json.Unmarshal(raw2, &beg2)
	_ = os.WriteFile(filepath.Join(beg2.SnapshotDir, "a.txt"), []byte("discarded"), 0o600)

	disRaw, err := e.call(t, "registry.tx.discard@v1", map[string]any{"tx_id": beg2.TxID})
	if err != nil {
		t.Fatalf("tx.discard: %v", err)
	}
	var dis invoke.TxDiscardResult
	_ = json.Unmarshal(disRaw, &dis)
	if !dis.OK || dis.State != "discarded" {
		t.Fatalf("unexpected discard reply: %+v", dis)
	}
	if b, _ := os.ReadFile(filepath.Join(base, "a.txt")); string(b) != "v2" {
		t.Fatalf("base a.txt changed after discard: %q", b)
	}
	select {
	case ev := <-sub.Events():
		if ev.Topic != prov.TopicTxDiscarded {
			t.Fatalf("expected %s, got %s", prov.TopicTxDiscarded, ev.Topic)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for tx.discarded")
	}
}

func TestAgentDomainSpawnListStopOverBusAndSessionOnly(t *testing.T) {
	fk := &domain.Fake{CgroupPath: "/user.slice/aurora-agent.scope"}
	e := start(t, fk, "../../testdata/apps")
	e.inv.Caps = &capbus.Client{C: e.dial()}

	// Session-only check on all three verbs.
	svc := &Service{Reg: e.inv.Reg, Inv: e.inv}
	for _, verb := range []string{"registry.agent.spawn@v1", "registry.agent.stop@v1", "registry.agent.list@v1"} {
		_, err := svc.dispatch(proto.Envelope{
			From:    "domain:agent-other-11223344:aabbccdd",
			Verb:    verb,
			Payload: json.RawMessage(`{}`),
		})
		if err == nil || err.Code != "not_permitted" {
			t.Errorf("%s: expected not_permitted for domain caller, got %+v", verb, err)
		}
	}

	sub := e.dial()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if err := sub.Subscribe(ctx, prov.TopicAgentDomainSpawned); err != nil {
		t.Fatal(err)
	}
	if err := sub.Subscribe(ctx, prov.TopicAgentDomainStopped); err != nil {
		t.Fatal(err)
	}

	root := filepath.Join(e.dir, "agent-work")
	if err := os.MkdirAll(root, 0o700); err != nil {
		t.Fatal(err)
	}

	spawnRaw, err := e.call(t, "registry.agent.spawn@v1", map[string]any{
		"slug":        "photos",
		"roots":       []map[string]any{{"path": root, "mode": "rw"}},
		"verbs":       []string{"org.aurora.demo/copy@v1"},
		"ui_services": []string{"ui.atlas"},
	})
	if err != nil {
		t.Fatalf("agent.spawn: %v", err)
	}
	var spawned invoke.AgentDomainInfo
	_ = json.Unmarshal(spawnRaw, &spawned)
	if !spawned.OK || !strings.HasPrefix(spawned.Domain, "agent-photos-") || len(spawned.Handles) != 3 {
		t.Fatalf("unexpected spawn reply: %+v", spawned)
	}
	for _, h := range spawned.Handles {
		if h.ID == "" {
			t.Fatalf("expected real busd handle id for %+v", h)
		}
	}

	select {
	case ev := <-sub.Events():
		if ev.Topic != prov.TopicAgentDomainSpawned {
			t.Fatalf("expected %s, got %s", prov.TopicAgentDomainSpawned, ev.Topic)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for agent.domain.spawned")
	}

	listRaw, err := e.call(t, "registry.agent.list@v1", map[string]any{})
	if err != nil {
		t.Fatalf("agent.list: %v", err)
	}
	var listed struct {
		OK      bool                     `json:"ok"`
		Domains []invoke.AgentDomainInfo `json:"domains"`
	}
	_ = json.Unmarshal(listRaw, &listed)
	if !listed.OK || len(listed.Domains) != 1 || listed.Domains[0].Domain != spawned.Domain {
		t.Fatalf("unexpected agent.list reply: %+v", listed)
	}

	// Verify all 3 handles are live in busd via bus.inspect@v1 before stopping.
	liveIDs := func() map[string]bool {
		insRaw, err := e.cli.Control(ctx, "bus.inspect@v1", map[string]any{})
		if err != nil {
			t.Fatalf("bus.inspect: %v", err)
		}
		var ins struct {
			Handles []struct {
				ID string `json:"id"`
			} `json:"handles"`
		}
		_ = json.Unmarshal(insRaw, &ins)
		m := map[string]bool{}
		for _, h := range ins.Handles {
			m[h.ID] = true
		}
		return m
	}
	before := liveIDs()
	for _, h := range spawned.Handles {
		if !before[h.ID] {
			t.Fatalf("handle %s (%s) not present in bus.inspect before agent.stop", h.ID, h.Resource)
		}
	}

	stopRaw, err := e.call(t, "registry.agent.stop@v1", map[string]any{"domain": spawned.Domain})
	if err != nil {
		t.Fatalf("agent.stop: %v", err)
	}
	var stopped invoke.AgentStopResult
	_ = json.Unmarshal(stopRaw, &stopped)
	if !stopped.OK || len(stopped.RevokedCaps) != 3 {
		t.Fatalf("unexpected agent.stop reply: %+v", stopped)
	}

	select {
	case ev := <-sub.Events():
		if ev.Topic != prov.TopicAgentDomainStopped {
			t.Fatalf("expected %s, got %s", prov.TopicAgentDomainStopped, ev.Topic)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for agent.domain.stopped")
	}

	// Verify none of the 3 handles remain live in busd after agent.stop.
	after := liveIDs()
	for _, h := range spawned.Handles {
		if after[h.ID] {
			t.Fatalf("handle %s (%s) is still live in busd after agent.stop", h.ID, h.Resource)
		}
	}
}

func TestTaintPropagationBarrierAndDeclassifyOverBus(t *testing.T) {
	appDir := t.TempDir()
	pkg := filepath.Join(appDir, "taintapp")
	_ = os.MkdirAll(pkg, 0o755)
	_ = os.WriteFile(filepath.Join(pkg, "manifest.toml"), []byte(`
[app]
id = "org.aurora.taintapp"
name = "Taint App"
version = "0.1.0"
image_hash = "sha256:0000000000000000000000000000000000000000000000000000000000000000"

[capabilities]
network = ["publish.example.com"]

[[verb]]
name = "copy@v1"
effect = "write"
accepts = ["text/plain"]
summary = "copy text"
output = { file = "text/plain" }

[[verb]]
name = "publish@v1"
effect = "external"
accepts = ["text/plain"]
capabilities = ["net:publish.example.com"]
summary = "publish externally"
output = { file = "text/plain" }
`), 0o644)
	_ = os.WriteFile(filepath.Join(pkg, "run"), []byte("#!/bin/sh\n"), 0o755)

	fk := &domain.Fake{
		OnRun: func(_ []string, stdin []byte) domain.Result {
			var rq struct{ Output string }
			_ = json.Unmarshal(stdin, &rq)
			if rq.Output != "" {
				_ = os.WriteFile(rq.Output, []byte("written"), 0o600)
			}
			return domain.Result{}
		},
	}
	e := start(t, fk, appDir)
	e.inv.Approvals.AutoApprove = true

	// Session-only check on registry.declassify@v1.
	svc := &Service{Reg: e.inv.Reg, Inv: e.inv}
	if _, de := svc.dispatch(proto.Envelope{
		From:    "domain:agent-x-11223344:aabbccdd",
		Verb:    "registry.declassify@v1",
		Payload: json.RawMessage(`{"path":"/tmp/x","labels":["untrusted:web"],"reason":"no"}`),
	}); de == nil || de.Code != "not_permitted" {
		t.Fatalf("expected not_permitted for domain caller on registry.declassify@v1, got %+v", de)
	}

	sub := e.dial()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if err := sub.Subscribe(ctx, prov.TopicDeclassified); err != nil {
		t.Fatal(err)
	}

	in := filepath.Join(e.dir, "in.txt")
	mid := filepath.Join(e.dir, "mid.txt")
	out := filepath.Join(e.dir, "out.txt")
	_ = os.WriteFile(in, []byte("untrusted body"), 0o600)
	if err := e.inv.MarkTaint(in, []string{"untrusted:web"}); err != nil {
		t.Fatal(err)
	}

	// Write verb propagates taint to mid.txt.
	copyRaw, err := e.call(t, "registry.invoke@v1", map[string]any{
		"app": "org.aurora.taintapp", "verb": "copy@v1", "input": in, "output": mid,
	})
	if err != nil {
		t.Fatalf("copy@v1 failed: %v", err)
	}
	var copyRes invoke.Result
	_ = json.Unmarshal(copyRaw, &copyRes)
	if copyRes.Provenance == nil || !reflect.DeepEqual(copyRes.Provenance.Taint, []string{"untrusted:web"}) {
		t.Fatalf("expected propagated taint [untrusted:web], got %+v", copyRes.Provenance)
	}

	// External verb on mid.txt fails closed with taint_requires_declassification.
	_, err = e.call(t, "registry.invoke@v1", map[string]any{
		"app": "org.aurora.taintapp", "verb": "publish@v1", "input": mid, "output": out,
	})
	var re *client.RemoteError
	if !errors.As(err, &re) || re.Code != "taint_requires_declassification" {
		t.Fatalf("want taint_requires_declassification RemoteError, got %v", err)
	}

	// Explicit session declassification emits provenance.declassified and unblocks publish@v1.
	decRaw, err := e.call(t, "registry.declassify@v1", map[string]any{
		"path":   mid,
		"labels": []string{"untrusted:web"},
		"reason": "verified clean by user",
	})
	if err != nil {
		t.Fatalf("registry.declassify@v1 failed: %v", err)
	}
	var decRes invoke.DeclassifyResult
	_ = json.Unmarshal(decRaw, &decRes)
	if !decRes.OK || len(decRes.Remaining) != 0 || decRes.Reason != "verified clean by user" {
		t.Fatalf("unexpected declassify reply: %+v", decRes)
	}

	select {
	case ev := <-sub.Events():
		if ev.Topic != prov.TopicDeclassified {
			t.Fatalf("expected %s, got %s", prov.TopicDeclassified, ev.Topic)
		}
		var dr prov.DeclassifyRecord
		_ = json.Unmarshal(ev.Payload, &dr)
		if dr.Reason != "verified clean by user" || !reflect.DeepEqual(dr.Labels, []string{"untrusted:web"}) {
			t.Fatalf("unexpected provenance.declassified payload: %+v", dr)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for provenance.declassified")
	}

	// External verb now succeeds.
	pubRaw, err := e.call(t, "registry.invoke@v1", map[string]any{
		"app": "org.aurora.taintapp", "verb": "publish@v1", "input": mid, "output": out,
	})
	if err != nil {
		t.Fatalf("publish@v1 after declassify failed: %v", err)
	}
	var pubRes invoke.Result
	_ = json.Unmarshal(pubRaw, &pubRes)
	if !pubRes.OK || pubRes.Committed != "external" {
		t.Fatalf("unexpected publish@v1 result: %+v", pubRes)
	}
}
