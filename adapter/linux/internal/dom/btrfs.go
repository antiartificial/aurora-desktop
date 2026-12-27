package dom

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
)

// BtrfsSuperMagic is Linux's BTRFS_SUPER_MAGIC filesystem type identifier.
const BtrfsSuperMagic = 0x9123683E

const btrfsMagic = BtrfsSuperMagic

// ErrSnapshotUnsupported is returned loudly when a btrfs snapshot operation is
// requested on a non-btrfs filesystem (ADR 0031). There is no silent overlay
// or copy fallback.
var ErrSnapshotUnsupported = errors.New("snapshot_unsupported: path is not on a btrfs filesystem")

// OnBtrfs reports whether path lives on a btrfs filesystem.
func OnBtrfs(path string) bool {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return false
	}
	return uint64(st.Type) == BtrfsSuperMagic
}

// RequireBtrfs verifies path resides on a btrfs filesystem, returning
// ErrSnapshotUnsupported loudly otherwise.
func RequireBtrfs(path string) error {
	if !OnBtrfs(path) {
		return fmt.Errorf("%w: %s", ErrSnapshotUnsupported, path)
	}
	return nil
}

// SubvolSnapshot creates a writable btrfs CoW snapshot of src at dst,
// refusing loudly with ErrSnapshotUnsupported if src or dst's parent is not on btrfs.
func SubvolSnapshot(src, dst string) error {
	if err := RequireBtrfs(src); err != nil {
		return err
	}
	if err := RequireBtrfs(filepath.Dir(dst)); err != nil {
		return err
	}
	return subvolSnapshot(src, dst)
}

// SubvolDelete removes a btrfs snapshot subvolume, refusing non-btrfs paths.
// Missing paths return nil so discard is idempotent.
func SubvolDelete(path string) error {
	if _, err := os.Lstat(path); os.IsNotExist(err) {
		return nil
	}
	if err := RequireBtrfs(path); err != nil {
		return err
	}
	return removeTree(path, true)
}

// SubvolCommit replaces baseDir with snapDir on btrfs and removes the old
// subvolume. Both paths must reside on btrfs.
func SubvolCommit(baseDir, snapDir string) error {
	if err := RequireBtrfs(baseDir); err != nil {
		return err
	}
	if err := RequireBtrfs(snapDir); err != nil {
		return err
	}
	backup := baseDir + ".tx-old-" + fmt.Sprintf("%d", os.Getpid())
	_ = os.RemoveAll(backup)
	if err := os.Rename(baseDir, backup); err != nil {
		return fmt.Errorf("tx commit: move base aside: %w", err)
	}
	if err := os.Rename(snapDir, baseDir); err != nil {
		_ = os.Rename(backup, baseDir)
		return fmt.Errorf("tx commit: move snapshot into place: %w", err)
	}
	_ = removeTree(backup, true)
	return nil
}

// btrfsBin finds the btrfs tool; /usr/sbin is often missing from an unprivileged PATH.
func btrfsBin() (string, error) {
	if p, err := exec.LookPath("btrfs"); err == nil {
		return p, nil
	}
	for _, p := range []string{"/usr/sbin/btrfs", "/sbin/btrfs", "/usr/bin/btrfs"} {
		if _, err := os.Stat(p); err == nil {
			return p, nil
		}
	}
	return "", fmt.Errorf("btrfs tool not found (install btrfs-progs)")
}

func btrfs(args ...string) error {
	bin, err := btrfsBin()
	if err != nil {
		return err
	}
	out, err := exec.Command(bin, args...).CombinedOutput()
	if err != nil {
		return fmt.Errorf("btrfs %s: %v: %s", strings.Join(args, " "), err, strings.TrimSpace(string(out)))
	}
	return nil
}

func subvolCreate(path string) error { return btrfs("subvolume", "create", path) }

// subvolSnapshot makes a writable snapshot of src at dst.
func subvolSnapshot(src, dst string) error { return btrfs("subvolume", "snapshot", src, dst) }

// removeTree deletes a directory or subvolume. Unprivileged users cannot
// `btrfs subvolume delete` a non-empty subvolume (EPERM without the
// user_subvol_rm_allowed mount option), but they can empty it and rmdir it,
// so we try the proper delete first and fall back to emptying.
func removeTree(path string, subvol bool) error {
	if _, err := os.Lstat(path); os.IsNotExist(err) {
		return nil
	}
	if subvol {
		_ = btrfs("subvolume", "delete", path) // best effort; may be EPERM
	}
	// make directories traversable/removable (a domain may have chmod'd them)
	_ = filepath.WalkDir(path, func(p string, d fs.DirEntry, err error) error {
		if d != nil && d.IsDir() {
			_ = os.Chmod(p, 0o700)
		}
		return nil
	})
	err := os.RemoveAll(path)
	if err != nil && rmInUserns(path) == nil {
		return os.RemoveAll(path) // the domain's own files are gone; this removes what the host user owns
	}
	return err
}
