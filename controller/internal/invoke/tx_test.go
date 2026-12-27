package invoke

import (
	"encoding/json"
	"os"
	"path/filepath"
	"sync"
	"testing"

	"github.com/antiartificial/aurora/controller/internal/domain"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

func TestTxDefaultBtrfsRefusesNonBtrfsLoudly(t *testing.T) {
	dir := t.TempDir()
	if domain.OnBtrfs(dir) {
		t.Skipf("temp dir %s is on btrfs; skipping non-btrfs refusal test", dir)
	}
	iv := &Invoker{Runner: &domain.Fake{}}
	_, e := iv.BeginTx(TxBeginRequest{BaseDir: dir})
	if e == nil || e.Code != "snapshot_unsupported" {
		t.Fatalf("expected snapshot_unsupported on non-btrfs path, got %+v", e)
	}
}

func TestTxLifecycleDiffCommitAndChronicleEvent(t *testing.T) {
	root := t.TempDir()
	base := filepath.Join(root, "photos")
	if err := os.MkdirAll(base, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(base, "one.txt"), []byte("v1"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(base, "drop.txt"), []byte("bye"), 0o600); err != nil {
		t.Fatal(err)
	}

	var mu sync.Mutex
	var events []struct {
		topic string
		ev    prov.TxEvent
	}
	iv := &Invoker{
		Runner:      &domain.Fake{},
		Snapshotter: &domain.FakeSnapshotter{},
		Publish: func(topic string, payload []byte) error {
			var ev prov.TxEvent
			_ = json.Unmarshal(payload, &ev)
			mu.Lock()
			events = append(events, struct {
				topic string
				ev    prov.TxEvent
			}{topic, ev})
			mu.Unlock()
			return nil
		},
	}

	beg, e := iv.BeginTx(TxBeginRequest{BaseDir: base, Domain: "agent-photo-1122", Label: "resize batch"})
	if e != nil {
		t.Fatalf("BeginTx: %v (%s)", e, e.Detail)
	}
	if !beg.OK || beg.TxID == "" || beg.State != "open" || beg.SnapshotDir == "" {
		t.Fatalf("unexpected BeginTx result: %+v", beg)
	}

	// Perform edits inside snapshot dir.
	if err := os.WriteFile(filepath.Join(beg.SnapshotDir, "one.txt"), []byte("v2-resized"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(beg.SnapshotDir, "album.txt"), []byte("new-album"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(filepath.Join(beg.SnapshotDir, "drop.txt")); err != nil {
		t.Fatal(err)
	}

	diff, e := iv.DiffTx(beg.TxID)
	if e != nil {
		t.Fatalf("DiffTx: %v", e)
	}
	if diff.Summary.Added != 1 || diff.Summary.Modified != 1 || diff.Summary.Deleted != 1 || diff.Summary.Total != 3 {
		t.Fatalf("unexpected diff summary: %+v", diff.Summary)
	}

	com, e := iv.CommitTx(beg.TxID)
	if e != nil {
		t.Fatalf("CommitTx: %v", e)
	}
	if !com.OK || com.State != "committed" || com.Summary.Total != 3 || com.CommittedAt == "" {
		t.Fatalf("unexpected CommitTx result: %+v", com)
	}

	// Verify base directory has committed contents.
	if b, _ := os.ReadFile(filepath.Join(base, "one.txt")); string(b) != "v2-resized" {
		t.Fatalf("base one.txt = %q, want v2-resized", b)
	}
	if b, _ := os.ReadFile(filepath.Join(base, "album.txt")); string(b) != "new-album" {
		t.Fatalf("base album.txt = %q, want new-album", b)
	}
	if _, err := os.Stat(filepath.Join(base, "drop.txt")); !os.IsNotExist(err) {
		t.Fatalf("drop.txt should be deleted after commit")
	}

	// Double commit and diff after commit must fail with tx_closed.
	if _, e := iv.CommitTx(beg.TxID); e == nil || e.Code != "tx_closed" {
		t.Fatalf("second CommitTx = %+v, want tx_closed", e)
	}
	if _, e := iv.DiffTx(beg.TxID); e == nil || e.Code != "tx_closed" {
		t.Fatalf("DiffTx after commit = %+v, want tx_closed", e)
	}

	mu.Lock()
	defer mu.Unlock()
	if len(events) != 1 || events[0].topic != prov.TopicTxCommitted || events[0].ev.TxID != beg.TxID || events[0].ev.Added != 1 || events[0].ev.Mod != 1 || events[0].ev.Deleted != 1 {
		t.Fatalf("unexpected chronicle events: %+v", events)
	}
}

func TestTxLifecycleDiscardAndChronicleEvent(t *testing.T) {
	root := t.TempDir()
	base := filepath.Join(root, "docs")
	if err := os.MkdirAll(base, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(base, "note.txt"), []byte("keep-me"), 0o600); err != nil {
		t.Fatal(err)
	}

	var gotTopic string
	var gotEv prov.TxEvent
	iv := &Invoker{
		Runner:      &domain.Fake{},
		Snapshotter: &domain.FakeSnapshotter{},
		Publish: func(topic string, payload []byte) error {
			gotTopic = topic
			_ = json.Unmarshal(payload, &gotEv)
			return nil
		},
	}

	beg, e := iv.BeginTx(TxBeginRequest{BaseDir: base})
	if e != nil {
		t.Fatal(e)
	}
	if err := os.WriteFile(filepath.Join(beg.SnapshotDir, "note.txt"), []byte("trashed"), 0o600); err != nil {
		t.Fatal(err)
	}

	dis, e := iv.DiscardTx(beg.TxID)
	if e != nil {
		t.Fatalf("DiscardTx: %v", e)
	}
	if !dis.OK || dis.State != "discarded" || dis.DiscardedAt == "" {
		t.Fatalf("unexpected DiscardTx result: %+v", dis)
	}
	if b, _ := os.ReadFile(filepath.Join(base, "note.txt")); string(b) != "keep-me" {
		t.Fatalf("base note.txt modified despite discard: %q", b)
	}
	if gotTopic != prov.TopicTxDiscarded || gotEv.TxID != beg.TxID || gotEv.State != "discarded" {
		t.Fatalf("unexpected discard event: topic=%q ev=%+v", gotTopic, gotEv)
	}
	if _, e := iv.DiscardTx(beg.TxID); e == nil || e.Code != "tx_closed" {
		t.Fatalf("second DiscardTx = %+v, want tx_closed", e)
	}
}

func TestTxInvalidAndUnknownRequests(t *testing.T) {
	iv := &Invoker{Runner: &domain.Fake{}, Snapshotter: &domain.FakeSnapshotter{}}
	if _, e := iv.BeginTx(TxBeginRequest{BaseDir: "relative/dir"}); e == nil || e.Code != "bad_request" {
		t.Fatalf("relative base_dir = %+v, want bad_request", e)
	}
	if _, e := iv.DiffTx(""); e == nil || e.Code != "bad_request" {
		t.Fatalf("empty tx_id = %+v, want bad_request", e)
	}
	if _, e := iv.DiffTx("tx-missing"); e == nil || e.Code != "no_such_tx" {
		t.Fatalf("unknown tx_id diff = %+v, want no_such_tx", e)
	}
	if _, e := iv.CommitTx("tx-missing"); e == nil || e.Code != "no_such_tx" {
		t.Fatalf("unknown tx_id commit = %+v, want no_such_tx", e)
	}
	if _, e := iv.DiscardTx("tx-missing"); e == nil || e.Code != "no_such_tx" {
		t.Fatalf("unknown tx_id discard = %+v, want no_such_tx", e)
	}
}
