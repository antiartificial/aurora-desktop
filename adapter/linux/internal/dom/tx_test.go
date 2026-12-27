package dom

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestRequireBtrfsRefusesNonBtrfsLoudly(t *testing.T) {
	// t.TempDir() lives on /tmp (tmpfs in standard Linux environments).
	// If /tmp happens to be btrfs on a host, skip only the negative check.
	dir := t.TempDir()
	if OnBtrfs(dir) {
		t.Skipf("temp dir %s is on btrfs; cannot exercise non-btrfs refusal", dir)
	}
	if err := RequireBtrfs(dir); !errors.Is(err, ErrSnapshotUnsupported) {
		t.Fatalf("RequireBtrfs(%s) = %v, want ErrSnapshotUnsupported", dir, err)
	}
	snap := filepath.Join(dir, "snap")
	if err := SubvolSnapshot(dir, snap); !errors.Is(err, ErrSnapshotUnsupported) {
		t.Fatalf("SubvolSnapshot on non-btrfs = %v, want ErrSnapshotUnsupported", err)
	}
	if err := SubvolCommit(dir, snap); !errors.Is(err, ErrSnapshotUnsupported) {
		t.Fatalf("SubvolCommit on non-btrfs = %v, want ErrSnapshotUnsupported", err)
	}
	// SubvolDelete on non-existent path is idempotent (nil); on existing non-btrfs refuses loudly.
	if err := SubvolDelete(snap); err != nil {
		t.Fatalf("SubvolDelete missing path = %v, want nil", err)
	}
	if err := os.Mkdir(snap, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := SubvolDelete(snap); !errors.Is(err, ErrSnapshotUnsupported) {
		t.Fatalf("SubvolDelete existing non-btrfs = %v, want ErrSnapshotUnsupported", err)
	}
}
