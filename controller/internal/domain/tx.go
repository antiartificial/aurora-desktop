package domain

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"syscall"

	"github.com/antiartificial/aurora/controller/internal/prov"
)

// BtrfsSuperMagic is Linux's BTRFS_SUPER_MAGIC constant (0x9123683e).
const BtrfsSuperMagic uint64 = 0x9123683e

// ErrSnapshotUnsupported is returned loudly whenever a real snapshot
// transaction is attempted on a non-btrfs filesystem (ADR 0031). There is no
// silent overlayfs or recursive-copy fallback.
var ErrSnapshotUnsupported = errors.New("snapshot_unsupported")

// Snapshot identifies an active copy-on-write snapshot transaction directory.
type Snapshot struct {
	BaseDir string `json:"base_dir"`
	SnapDir string `json:"snap_dir"`
}

// FileChangeKind classifies a file change between BaseDir and SnapDir.
type FileChangeKind string

const (
	FileAdded    FileChangeKind = "added"
	FileModified FileChangeKind = "modified"
	FileDeleted  FileChangeKind = "deleted"
)

// FileChange is one entry in a snapshot transaction diff, carrying digests,
// sizes, provenance, and taint metadata for an Atlas diff view (ADR 0031).
type FileChange struct {
	Path       string         `json:"path"`
	Kind       FileChangeKind `json:"kind"`
	SHA256     string         `json:"sha256,omitempty"`
	OldSHA256  string         `json:"old_sha256,omitempty"`
	Size       int64          `json:"size"`
	OldSize    int64          `json:"old_size,omitempty"`
	Provenance *prov.Record   `json:"provenance,omitempty"`
	Taint      []string       `json:"taint,omitempty"`
}

// Snapshotter is the storage seam for copy-on-write snapshot transactions.
// Production uses BtrfsSnapshotter (which refuses non-btrfs loudly); tests
// inject FakeSnapshotter to verify commit/discard/diff semantics anywhere.
type Snapshotter interface {
	Begin(baseDir string) (Snapshot, error)
	Diff(baseDir, snapDir string) ([]FileChange, error)
	Commit(baseDir, snapDir string) error
	Discard(snapDir string) error
}

// OnBtrfs reports whether path resides on a btrfs filesystem via syscall.Statfs.
func OnBtrfs(path string) bool {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return false
	}
	return uint64(st.Type) == BtrfsSuperMagic
}

// BtrfsSnapshotter implements Snapshotter against real btrfs subvolumes.
// It fails closed with ErrSnapshotUnsupported on any non-btrfs path.
type BtrfsSnapshotter struct {
	// SnapshotRoot optionally overrides the parent directory for snapshots
	// (must reside on the same btrfs filesystem). Empty creates a sibling
	// directory next to baseDir so atomic renameat2 exchange works on the
	// same directory/mount.
	SnapshotRoot string
}

func (b BtrfsSnapshotter) Begin(baseDir string) (Snapshot, error) {
	base, err := validateBaseDir(baseDir)
	if err != nil {
		return Snapshot{}, err
	}
	if !OnBtrfs(base) {
		return Snapshot{}, fmt.Errorf("%w: %s is not on a btrfs filesystem (btrfs required; no silent overlay fallback)", ErrSnapshotUnsupported, base)
	}
	parent := filepath.Dir(base)
	if b.SnapshotRoot != "" {
		parent, err = filepath.Abs(b.SnapshotRoot)
		if err != nil {
			return Snapshot{}, err
		}
		if err := os.MkdirAll(parent, 0o700); err != nil {
			return Snapshot{}, err
		}
		if !OnBtrfs(parent) {
			return Snapshot{}, fmt.Errorf("%w: snapshot root %s is not on a btrfs filesystem", ErrSnapshotUnsupported, parent)
		}
	}
	snapDir := filepath.Join(parent, ".aurora-tx-"+randomHex(8))
	if err := runBtrfs("subvolume", "snapshot", base, snapDir); err != nil {
		return Snapshot{}, err
	}
	return Snapshot{BaseDir: base, SnapDir: snapDir}, nil
}

func (b BtrfsSnapshotter) Diff(baseDir, snapDir string) ([]FileChange, error) {
	return DiffDir(baseDir, snapDir)
}

func (b BtrfsSnapshotter) Commit(baseDir, snapDir string) error {
	base, err := validateBaseDir(baseDir)
	if err != nil {
		return err
	}
	snap, err := validateBaseDir(snapDir)
	if err != nil {
		return err
	}
	if !OnBtrfs(base) {
		return fmt.Errorf("%w: %s is not on a btrfs filesystem", ErrSnapshotUnsupported, base)
	}
	if !OnBtrfs(snap) {
		return fmt.Errorf("%w: %s is not on a btrfs filesystem", ErrSnapshotUnsupported, snap)
	}
	if err := atomicReplaceDir(base, snap); err != nil {
		return err
	}
	// After exchange, the old base subvolume sits at snap (or was moved aside);
	// remove it cleanly as a btrfs subvolume.
	return deleteBtrfsSubvol(snap)
}

func (b BtrfsSnapshotter) Discard(snapDir string) error {
	if snapDir == "" {
		return nil
	}
	if _, err := os.Lstat(snapDir); os.IsNotExist(err) {
		return nil
	}
	if !OnBtrfs(snapDir) {
		return fmt.Errorf("%w: %s is not on a btrfs filesystem", ErrSnapshotUnsupported, snapDir)
	}
	return deleteBtrfsSubvol(snapDir)
}

// FakeSnapshotter is an in-process Snapshotter test double that works on any
// filesystem by copying baseDir on Begin, diffing via DiffDir, swapping
// atomically on Commit, and removing snapDir on Discard.
type FakeSnapshotter struct {
	// SnapshotRoot optionally places fake snapshots under this directory.
	SnapshotRoot string
	// RefuseNonBtrfs, when true, causes Begin/Commit/Discard to enforce OnBtrfs
	// just like BtrfsSnapshotter.
	RefuseNonBtrfs bool
}

func (f *FakeSnapshotter) Begin(baseDir string) (Snapshot, error) {
	base, err := validateBaseDir(baseDir)
	if err != nil {
		return Snapshot{}, err
	}
	if f.RefuseNonBtrfs && !OnBtrfs(base) {
		return Snapshot{}, fmt.Errorf("%w: %s is not on a btrfs filesystem", ErrSnapshotUnsupported, base)
	}
	parent := filepath.Dir(base)
	if f.SnapshotRoot != "" {
		parent = f.SnapshotRoot
		if err := os.MkdirAll(parent, 0o700); err != nil {
			return Snapshot{}, err
		}
	}
	snapDir := filepath.Join(parent, ".aurora-faketx-"+randomHex(8))
	if err := copyDirWithXattrs(base, snapDir); err != nil {
		_ = os.RemoveAll(snapDir)
		return Snapshot{}, err
	}
	return Snapshot{BaseDir: base, SnapDir: snapDir}, nil
}

func (f *FakeSnapshotter) Diff(baseDir, snapDir string) ([]FileChange, error) {
	return DiffDir(baseDir, snapDir)
}

func (f *FakeSnapshotter) Commit(baseDir, snapDir string) error {
	base, err := validateBaseDir(baseDir)
	if err != nil {
		return err
	}
	snap, err := validateBaseDir(snapDir)
	if err != nil {
		return err
	}
	if f.RefuseNonBtrfs && (!OnBtrfs(base) || !OnBtrfs(snap)) {
		return fmt.Errorf("%w: commit requires btrfs", ErrSnapshotUnsupported)
	}
	if err := atomicReplaceDir(base, snap); err != nil {
		return err
	}
	return os.RemoveAll(snap)
}

func (f *FakeSnapshotter) Discard(snapDir string) error {
	if snapDir == "" {
		return nil
	}
	if _, err := os.Lstat(snapDir); os.IsNotExist(err) {
		return nil
	}
	if f.RefuseNonBtrfs && !OnBtrfs(snapDir) {
		return fmt.Errorf("%w: discard requires btrfs", ErrSnapshotUnsupported)
	}
	return os.RemoveAll(snapDir)
}

// DiffDir walks baseDir and snapDir and returns sorted added, modified, and
// deleted regular files with SHA-256 digests, sizes, provenance, and taint.
func DiffDir(baseDir, snapDir string) ([]FileChange, error) {
	baseFiles, err := snapshotInventory(baseDir)
	if err != nil {
		return nil, fmt.Errorf("diff base %s: %w", baseDir, err)
	}
	snapFiles, err := snapshotInventory(snapDir)
	if err != nil {
		return nil, fmt.Errorf("diff snap %s: %w", snapDir, err)
	}

	keys := make(map[string]struct{}, len(baseFiles)+len(snapFiles))
	for k := range baseFiles {
		keys[k] = struct{}{}
	}
	for k := range snapFiles {
		keys[k] = struct{}{}
	}
	sorted := make([]string, 0, len(keys))
	for k := range keys {
		sorted = append(sorted, k)
	}
	sort.Strings(sorted)

	changes := make([]FileChange, 0)
	for _, rel := range sorted {
		bf, inBase := baseFiles[rel]
		sf, inSnap := snapFiles[rel]
		switch {
		case !inBase && inSnap:
			rec, taint := readFileMeta(sf.fullPath)
			changes = append(changes, FileChange{
				Path:       rel,
				Kind:       FileAdded,
				SHA256:     sf.sha256,
				Size:       sf.size,
				Provenance: rec,
				Taint:      taint,
			})
		case inBase && !inSnap:
			rec, taint := readFileMeta(bf.fullPath)
			changes = append(changes, FileChange{
				Path:       rel,
				Kind:       FileDeleted,
				OldSHA256:  bf.sha256,
				OldSize:    bf.size,
				Provenance: rec,
				Taint:      taint,
			})
		case bf.sha256 != sf.sha256 || bf.size != sf.size:
			rec, taint := readFileMeta(sf.fullPath)
			changes = append(changes, FileChange{
				Path:       rel,
				Kind:       FileModified,
				SHA256:     sf.sha256,
				OldSHA256:  bf.sha256,
				Size:       sf.size,
				OldSize:    bf.size,
				Provenance: rec,
				Taint:      taint,
			})
		}
	}
	return changes, nil
}

type invEntry struct {
	fullPath string
	size     int64
	sha256   string
}

func snapshotInventory(root string) (map[string]invEntry, error) {
	info, err := os.Stat(root)
	if err != nil {
		return nil, err
	}
	if !info.IsDir() {
		return nil, fmt.Errorf("%s is not a directory", root)
	}
	out := make(map[string]invEntry)
	err = filepath.WalkDir(root, func(p string, d fs.DirEntry, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		if d.IsDir() {
			return nil
		}
		// Skip symlinks and non-regular files to avoid traversal outside the tree.
		if d.Type()&os.ModeSymlink != 0 || !d.Type().IsRegular() {
			return nil
		}
		rel, err := filepath.Rel(root, p)
		if err != nil {
			return err
		}
		st, err := d.Info()
		if err != nil {
			return err
		}
		sum, err := hashFileSHA256(p)
		if err != nil {
			return err
		}
		out[filepath.ToSlash(rel)] = invEntry{
			fullPath: p,
			size:     st.Size(),
			sha256:   sum,
		}
		return nil
	})
	return out, err
}

func hashFileSHA256(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

func readFileMeta(path string) (*prov.Record, []string) {
	var recPtr *prov.Record
	if rec, err := prov.Read(path); err == nil {
		r := rec
		recPtr = &r
	}
	taint := prov.EffectiveTaint(path)
	return recPtr, taint
}

func validateBaseDir(dir string) (string, error) {
	if dir == "" || !filepath.IsAbs(dir) {
		return "", fmt.Errorf("snapshot base_dir must be an absolute path (got %q)", dir)
	}
	clean := filepath.Clean(dir)
	resolved, err := filepath.EvalSymlinks(clean)
	if err != nil {
		return "", fmt.Errorf("snapshot dir %s unusable: %w", dir, err)
	}
	st, err := os.Stat(resolved)
	if err != nil {
		return "", err
	}
	if !st.IsDir() {
		return "", fmt.Errorf("snapshot dir %s is not a directory", resolved)
	}
	return resolved, nil
}

// atomicReplaceDir swaps snapDir into baseDir. When both share a parent
// directory, it uses Linux renameat2(RENAME_EXCHANGE) so baseDir is never
// missing even for an instant; after exchange, the old base tree lives at
// snapDir for the caller to clean up. Otherwise it falls back to a safe
// backup-rename swap.
func atomicReplaceDir(baseDir, snapDir string) error {
	baseParent := filepath.Dir(baseDir)
	snapParent := filepath.Dir(snapDir)
	if baseParent == snapParent {
		parent, err := OpenDirNoFollow(baseParent)
		if err == nil {
			defer parent.Close()
			if exErr := renameExchangeAt(int(parent.Fd()), filepath.Base(snapDir), filepath.Base(baseDir)); exErr == nil {
				return nil
			}
		}
	}
	backup := baseDir + ".tx-backup-" + randomHex(6)
	if err := os.Rename(baseDir, backup); err != nil {
		return fmt.Errorf("commit: move base aside: %w", err)
	}
	if err := os.Rename(snapDir, baseDir); err != nil {
		_ = os.Rename(backup, baseDir)
		return fmt.Errorf("commit: promote snapshot: %w", err)
	}
	// Move old base back to snapDir path (or delete directly) so caller cleanup is uniform.
	if err := os.Rename(backup, snapDir); err != nil {
		_ = os.RemoveAll(backup)
	}
	return nil
}

func btrfsTool() (string, error) {
	if p, err := exec.LookPath("btrfs"); err == nil {
		return p, nil
	}
	for _, p := range []string{"/usr/sbin/btrfs", "/sbin/btrfs", "/usr/bin/btrfs"} {
		if _, err := os.Stat(p); err == nil {
			return p, nil
		}
	}
	return "", errors.New("btrfs tool not found (install btrfs-progs)")
}

func runBtrfs(args ...string) error {
	bin, err := btrfsTool()
	if err != nil {
		return err
	}
	out, err := exec.Command(bin, args...).CombinedOutput()
	if err != nil {
		return fmt.Errorf("btrfs %s: %v: %s", strings.Join(args, " "), err, strings.TrimSpace(string(out)))
	}
	return nil
}

func deleteBtrfsSubvol(path string) error {
	if _, err := os.Lstat(path); os.IsNotExist(err) {
		return nil
	}
	_ = runBtrfs("subvolume", "delete", path)
	if _, err := os.Lstat(path); os.IsNotExist(err) {
		return nil
	}
	_ = filepath.WalkDir(path, func(p string, d fs.DirEntry, _ error) error {
		if d != nil && d.IsDir() {
			_ = os.Chmod(p, 0o700)
		}
		return nil
	})
	return os.RemoveAll(path)
}

func copyDirWithXattrs(src, dst string) error {
	if err := os.MkdirAll(dst, 0o700); err != nil {
		return err
	}
	return filepath.WalkDir(src, func(p string, d fs.DirEntry, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		rel, err := filepath.Rel(src, p)
		if err != nil {
			return err
		}
		if rel == "." {
			return nil
		}
		target := filepath.Join(dst, rel)
		if d.IsDir() {
			return os.MkdirAll(target, 0o700)
		}
		if d.Type()&os.ModeSymlink != 0 || !d.Type().IsRegular() {
			return nil
		}
		info, err := d.Info()
		if err != nil {
			return err
		}
		if err := copyFile(p, target, info.Mode().Perm()); err != nil {
			return err
		}
		// Preserve Aurora provenance and taint xattrs when the filesystem supports them.
		if rec, err := prov.Read(p); err == nil {
			_ = prov.Write(target, rec)
		}
		if taint, err := prov.ReadTaint(p); err == nil && len(taint) > 0 {
			_ = prov.WriteTaint(target, taint)
		}
		return nil
	})
}

func randomHex(nBytes int) string {
	b := make([]byte, nBytes)
	_, _ = rand.Read(b)
	return hex.EncodeToString(b)
}
