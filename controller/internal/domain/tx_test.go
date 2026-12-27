package domain

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/antiartificial/aurora/controller/internal/prov"
)

func shaHex(b []byte) string {
	s := sha256.Sum256(b)
	return hex.EncodeToString(s[:])
}

func TestBtrfsSnapshotterRefusesNonBtrfsLoudly(t *testing.T) {
	dir := t.TempDir()
	if OnBtrfs(dir) {
		t.Skipf("temp dir %s is on btrfs; skipping non-btrfs refusal check", dir)
	}
	var b BtrfsSnapshotter
	if _, err := b.Begin(dir); !errors.Is(err, ErrSnapshotUnsupported) {
		t.Fatalf("BtrfsSnapshotter.Begin(%s) = %v, want ErrSnapshotUnsupported", dir, err)
	}
	if err := b.Commit(dir, dir); !errors.Is(err, ErrSnapshotUnsupported) {
		t.Fatalf("BtrfsSnapshotter.Commit(%s) = %v, want ErrSnapshotUnsupported", dir, err)
	}
	if err := b.Discard(dir); !errors.Is(err, ErrSnapshotUnsupported) {
		t.Fatalf("BtrfsSnapshotter.Discard(%s) = %v, want ErrSnapshotUnsupported", dir, err)
	}
}

func TestFakeSnapshotterDiffCommitAndProvenance(t *testing.T) {
	root := t.TempDir()
	base := filepath.Join(root, "workspace")
	if err := os.MkdirAll(filepath.Join(base, "sub"), 0o700); err != nil {
		t.Fatal(err)
	}
	keepBytes := []byte("unchanged")
	modOld := []byte("version-1")
	delBytes := []byte("to-delete")
	if err := os.WriteFile(filepath.Join(base, "keep.txt"), keepBytes, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(base, "mod.txt"), modOld, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(base, "sub", "del.txt"), delBytes, 0o600); err != nil {
		t.Fatal(err)
	}

	fk := &FakeSnapshotter{}
	snap, err := fk.Begin(base)
	if err != nil {
		t.Fatalf("Begin: %v", err)
	}

	// Mutate inside snapshot: add, modify, delete.
	addBytes := []byte("brand-new-file")
	modNew := []byte("version-2-updated")
	addPath := filepath.Join(snap.SnapDir, "added.txt")
	modPath := filepath.Join(snap.SnapDir, "mod.txt")
	if err := os.WriteFile(addPath, addBytes, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(modPath, modNew, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(filepath.Join(snap.SnapDir, "sub", "del.txt")); err != nil {
		t.Fatal(err)
	}
	// Best-effort provenance xattr on added.txt (verified when filesystem supports xattrs).
	xattrOK := prov.Write(addPath, prov.Record{
		File:   addPath,
		App:    "org.aurora.demo",
		Verb:   "copy@v1",
		Inputs: []string{"/in.txt"},
		Args:   []byte(`{}`),
		Taint:  []string{"untrusted:web"},
		TS:     "t1",
	}) == nil

	changes, err := fk.Diff(snap.BaseDir, snap.SnapDir)
	if err != nil {
		t.Fatalf("Diff: %v", err)
	}
	if len(changes) != 3 {
		t.Fatalf("got %d changes (%+v), want 3", len(changes), changes)
	}
	// Sorted by relative path: added.txt, mod.txt, sub/del.txt
	if changes[0].Path != "added.txt" || changes[0].Kind != FileAdded || changes[0].SHA256 != shaHex(addBytes) || changes[0].Size != int64(len(addBytes)) {
		t.Fatalf("unexpected added entry: %+v", changes[0])
	}
	if xattrOK {
		if changes[0].Provenance == nil || changes[0].Provenance.App != "org.aurora.demo" || !reflect.DeepEqual(changes[0].Taint, []string{"untrusted:web"}) {
			t.Fatalf("expected provenance & taint on added entry, got %+v", changes[0])
		}
	}
	if changes[1].Path != "mod.txt" || changes[1].Kind != FileModified || changes[1].OldSHA256 != shaHex(modOld) || changes[1].SHA256 != shaHex(modNew) || changes[1].OldSize != int64(len(modOld)) || changes[1].Size != int64(len(modNew)) {
		t.Fatalf("unexpected modified entry: %+v", changes[1])
	}
	if changes[2].Path != "sub/del.txt" || changes[2].Kind != FileDeleted || changes[2].OldSHA256 != shaHex(delBytes) || changes[2].OldSize != int64(len(delBytes)) {
		t.Fatalf("unexpected deleted entry: %+v", changes[2])
	}

	// Base must still be untouched before Commit.
	if b, _ := os.ReadFile(filepath.Join(base, "mod.txt")); string(b) != string(modOld) {
		t.Fatalf("base modified before commit: %q", b)
	}

	if err := fk.Commit(snap.BaseDir, snap.SnapDir); err != nil {
		t.Fatalf("Commit: %v", err)
	}
	// Snapshot directory must be gone after commit; base reflects every change.
	if _, err := os.Stat(snap.SnapDir); !os.IsNotExist(err) {
		t.Fatalf("snapDir still exists after commit: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(base, "added.txt")); err != nil || string(b) != string(addBytes) {
		t.Fatalf("added.txt missing after commit: %q %v", b, err)
	}
	if b, err := os.ReadFile(filepath.Join(base, "mod.txt")); err != nil || string(b) != string(modNew) {
		t.Fatalf("mod.txt not updated after commit: %q %v", b, err)
	}
	if _, err := os.Stat(filepath.Join(base, "sub", "del.txt")); !os.IsNotExist(err) {
		t.Fatalf("sub/del.txt still exists after commit: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(base, "keep.txt")); err != nil || string(b) != string(keepBytes) {
		t.Fatalf("keep.txt corrupted after commit: %q %v", b, err)
	}
}

func TestFakeSnapshotterDiscardLeavesBaseUntouched(t *testing.T) {
	root := t.TempDir()
	base := filepath.Join(root, "workspace")
	if err := os.MkdirAll(base, 0o700); err != nil {
		t.Fatal(err)
	}
	orig := []byte("original-content")
	if err := os.WriteFile(filepath.Join(base, "a.txt"), orig, 0o600); err != nil {
		t.Fatal(err)
	}

	fk := &FakeSnapshotter{}
	snap, err := fk.Begin(base)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(snap.SnapDir, "a.txt"), []byte("mutated"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(snap.SnapDir, "extra.txt"), []byte("extra"), 0o600); err != nil {
		t.Fatal(err)
	}

	if err := fk.Discard(snap.SnapDir); err != nil {
		t.Fatalf("Discard: %v", err)
	}
	// Idempotent second discard.
	if err := fk.Discard(snap.SnapDir); err != nil {
		t.Fatalf("second Discard: %v", err)
	}
	if _, err := os.Stat(snap.SnapDir); !os.IsNotExist(err) {
		t.Fatalf("snapDir still exists after discard: %v", err)
	}
	if b, err := os.ReadFile(filepath.Join(base, "a.txt")); err != nil || string(b) != string(orig) {
		t.Fatalf("base a.txt changed after discard: %q %v", b, err)
	}
	if _, err := os.Stat(filepath.Join(base, "extra.txt")); !os.IsNotExist(err) {
		t.Fatalf("extra.txt leaked into base after discard")
	}
}
