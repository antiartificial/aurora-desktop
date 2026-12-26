package domain

import (
	"errors"
	"os"
	"path/filepath"
	"syscall"
	"testing"
)

func TestCopyTreeCopiesModesAndSkipsLinksAndSpecialFiles(t *testing.T) {
	root := t.TempDir()
	src := filepath.Join(root, "src")
	dst := filepath.Join(root, "dst")
	if err := os.MkdirAll(filepath.Join(src, "nested"), 0o700); err != nil {
		t.Fatal(err)
	}
	file := filepath.Join(src, "nested", "tool")
	if err := os.WriteFile(file, []byte("app payload"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(file, 0o751); err != nil {
		t.Fatal(err)
	}
	outside := filepath.Join(root, "outside")
	if err := os.WriteFile(outside, []byte("outside"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(src, "linked")); err != nil {
		t.Fatal(err)
	}
	if err := syscall.Mkfifo(filepath.Join(src, "pipe"), 0o600); err != nil {
		t.Fatal(err)
	}

	err := func() error {
		oldMask := syscall.Umask(0o077)
		defer syscall.Umask(oldMask)
		return CopyTree(src, dst)
	}()
	if err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(filepath.Join(dst, "nested", "tool"))
	if err != nil || string(got) != "app payload" {
		t.Fatalf("copied file = %q, %v", got, err)
	}
	info, err := os.Stat(filepath.Join(dst, "nested", "tool"))
	if err != nil {
		t.Fatal(err)
	}
	if got := info.Mode().Perm(); got != 0o751 {
		t.Fatalf("copied mode = %04o, want 0751", got)
	}
	for _, name := range []string{"linked", "pipe"} {
		if _, err := os.Lstat(filepath.Join(dst, name)); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("unexpected copied special entry %q: %v", name, err)
		}
	}
}

func TestCopyTreeReplacesDestinationHardlinkWithoutTruncatingTarget(t *testing.T) {
	root := t.TempDir()
	src := filepath.Join(root, "src")
	dst := filepath.Join(root, "dst")
	if err := os.MkdirAll(src, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(dst, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(src, "payload"), []byte("new app"), 0o600); err != nil {
		t.Fatal(err)
	}
	outside := filepath.Join(root, "outside")
	if err := os.WriteFile(outside, []byte("keep this"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Link(outside, filepath.Join(dst, "payload")); err != nil {
		t.Fatal(err)
	}

	if err := CopyTree(src, dst); err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(outside)
	if err != nil || string(got) != "keep this" {
		t.Fatalf("external hard-link target = %q, %v", got, err)
	}
	got, err = os.ReadFile(filepath.Join(dst, "payload"))
	if err != nil || string(got) != "new app" {
		t.Fatalf("installed payload = %q, %v", got, err)
	}
	outsideInfo, _ := os.Stat(outside)
	installedInfo, _ := os.Stat(filepath.Join(dst, "payload"))
	if os.SameFile(outsideInfo, installedInfo) {
		t.Fatal("installed payload still aliases the external hard link")
	}
}

func TestCopyTreeDoesNotFollowDestinationDirectorySymlink(t *testing.T) {
	root := t.TempDir()
	src := filepath.Join(root, "src")
	dst := filepath.Join(root, "dst")
	outside := filepath.Join(root, "outside")
	if err := os.MkdirAll(filepath.Join(src, "nested"), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(src, "nested", "payload"), []byte("app"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(outside, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(outside, "sentinel"), []byte("untouched"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(dst, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(dst, "nested")); err != nil {
		t.Fatal(err)
	}

	if err := CopyTree(src, dst); err == nil {
		t.Fatal("CopyTree accepted a symlink in the destination tree")
	}
	got, err := os.ReadFile(filepath.Join(outside, "sentinel"))
	if err != nil || string(got) != "untouched" {
		t.Fatalf("outside sentinel = %q, %v", got, err)
	}
}

func TestOpenWithoutSymlinksWalkRejectsSymlinkParent(t *testing.T) {
	root := t.TempDir()
	outside := filepath.Join(root, "outside")
	if err := os.Mkdir(outside, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(outside, "file"), []byte("secret"), 0o600); err != nil {
		t.Fatal(err)
	}
	link := filepath.Join(root, "link")
	if err := os.Symlink(outside, link); err != nil {
		t.Fatal(err)
	}
	f, err := openWithoutSymlinksWalk(filepath.Join(link, "file"), syscall.O_RDONLY, 0)
	if err == nil {
		f.Close()
		t.Fatal("fallback open followed a symlink parent")
	}
}

func TestCopyEntryDoesNotFollowSourceReplacedAfterDirectoryRead(t *testing.T) {
	root := t.TempDir()
	srcPath := filepath.Join(root, "src")
	dstPath := filepath.Join(root, "dst")
	if err := os.Mkdir(srcPath, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.Mkdir(dstPath, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(srcPath, "payload"), []byte("inside"), 0o600); err != nil {
		t.Fatal(err)
	}
	outside := filepath.Join(root, "outside")
	if err := os.WriteFile(outside, []byte("outside"), 0o600); err != nil {
		t.Fatal(err)
	}
	source, err := openDirectory(srcPath)
	if err != nil {
		t.Fatal(err)
	}
	defer source.Close()
	target, err := openDirectory(dstPath)
	if err != nil {
		t.Fatal(err)
	}
	defer target.Close()
	entries, err := source.ReadDir(1)
	if err != nil || len(entries) != 1 {
		t.Fatalf("read source entry: %v, %d entries", err, len(entries))
	}
	if err := os.Rename(filepath.Join(srcPath, "payload"), filepath.Join(srcPath, "moved")); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(srcPath, "payload")); err != nil {
		t.Fatal(err)
	}
	if err := copyEntry(source, target, entries[0]); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(filepath.Join(dstPath, "payload")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("replaced source symlink was copied: %v", err)
	}
	got, err := os.ReadFile(outside)
	if err != nil || string(got) != "outside" {
		t.Fatalf("outside file changed: %q, %v", got, err)
	}
}

func TestInstallImageStagesAndReplacesCompleteImage(t *testing.T) {
	root := t.TempDir()
	t.Setenv("AURORA_DOMAINS_DIR", root)
	appDir := filepath.Join(root, "bundle")
	if err := os.MkdirAll(filepath.Join(appDir, "resources"), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(appDir, "resources", "data"), []byte("version one"), 0o600); err != nil {
		t.Fatal(err)
	}
	exe := filepath.Join(root, "atlas")
	if err := os.WriteFile(exe, []byte("executable"), 0o600); err != nil {
		t.Fatal(err)
	}

	cli := CLI{}
	path, err := cli.InstallImage("window-one", appDir, exe)
	if err != nil {
		t.Fatal(err)
	}
	if path != "/domain/data/app/atlas" {
		t.Fatalf("installed executable path = %q", path)
	}
	dst := filepath.Join(root, "window-one", "data", "app")
	if got, err := os.ReadFile(filepath.Join(dst, "resources", "data")); err != nil || string(got) != "version one" {
		t.Fatalf("installed resource = %q, %v", got, err)
	}
	info, err := os.Stat(filepath.Join(dst, "atlas"))
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm()&0o111 == 0 {
		t.Fatalf("installed executable mode = %04o, want executable", info.Mode().Perm())
	}

	if err := os.WriteFile(filepath.Join(appDir, "resources", "data"), []byte("version two"), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := cli.InstallImage("window-one", appDir, exe); err != nil {
		t.Fatal(err)
	}
	if got, err := os.ReadFile(filepath.Join(dst, "resources", "data")); err != nil || string(got) != "version two" {
		t.Fatalf("replaced resource = %q, %v", got, err)
	}
	if _, err := os.Stat(filepath.Join(dst, ".app-stage-leftover")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("unexpected staging marker: %v", err)
	}
}

func TestInstallImagePreservesExecutableInsideBundle(t *testing.T) {
	root := t.TempDir()
	t.Setenv("AURORA_DOMAINS_DIR", root)
	appDir := filepath.Join(root, "bundle")
	exe := filepath.Join(appDir, "bin", "atlas")
	if err := os.MkdirAll(filepath.Dir(exe), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(exe, []byte("nested executable"), 0o751); err != nil {
		t.Fatal(err)
	}

	path, err := (CLI{}).InstallImage("window-nested", appDir, exe)
	if err != nil {
		t.Fatal(err)
	}
	if path != "/domain/data/app/bin/atlas" {
		t.Fatalf("installed executable path = %q, want nested manifest path", path)
	}
	dst := filepath.Join(root, "window-nested", "data", "app")
	got, err := os.ReadFile(filepath.Join(dst, "bin", "atlas"))
	if err != nil || string(got) != "nested executable" {
		t.Fatalf("installed nested executable = %q, %v", got, err)
	}
	info, err := os.Stat(filepath.Join(dst, "bin", "atlas"))
	if err != nil || info.Mode().Perm() != 0o751 {
		t.Fatalf("installed nested mode = %v, %v; want 0751", info, err)
	}
	if _, err := os.Stat(filepath.Join(dst, "atlas")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("installer created a duplicate root executable: %v", err)
	}
}

func TestInstallImageCopyFailurePreservesPreviousImage(t *testing.T) {
	root := t.TempDir()
	t.Setenv("AURORA_DOMAINS_DIR", root)
	dst := filepath.Join(root, "window-one", "data", "app")
	if err := os.MkdirAll(dst, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dst, "old"), []byte("working image"), 0o600); err != nil {
		t.Fatal(err)
	}
	src := filepath.Join(root, "bundle")
	if err := os.Mkdir(src, 0o700); err != nil {
		t.Fatal(err)
	}
	if _, err := (CLI{}).InstallImage("window-one", src, filepath.Join(root, "missing-executable")); err == nil {
		t.Fatal("InstallImage unexpectedly succeeded with a missing executable")
	}
	got, err := os.ReadFile(filepath.Join(dst, "old"))
	if err != nil || string(got) != "working image" {
		t.Fatalf("previous image after failed copy = %q, %v", got, err)
	}
}

func TestInstallImagePublishStaysOnPinnedParentAfterPathReplacement(t *testing.T) {
	root := t.TempDir()
	parentPath := filepath.Join(root, "data")
	movedParent := filepath.Join(root, "data-moved")
	replacement := filepath.Join(root, "replacement")
	stageName := ".app-stage-fixed"
	for _, path := range []string{parentPath, replacement} {
		if err := os.Mkdir(path, 0o700); err != nil {
			t.Fatal(err)
		}
	}
	for path, contents := range map[string]string{
		filepath.Join(parentPath, stageName, "version"): "new image",
		filepath.Join(parentPath, "app", "version"):     "old image",
		filepath.Join(replacement, stageName, "marker"): "replacement stage",
		filepath.Join(replacement, "app", "marker"):     "outside sentinel",
	} {
		if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(contents), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	pinned, err := openDirectory(parentPath)
	if err != nil {
		t.Fatal(err)
	}
	defer pinned.Close()
	if err := os.Rename(parentPath, movedParent); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(replacement, parentPath); err != nil {
		t.Fatal(err)
	}

	if err := replaceInstalledImageAt(pinned, stageName, "app"); err != nil {
		t.Fatal(err)
	}
	if got, err := os.ReadFile(filepath.Join(movedParent, "app", "version")); err != nil || string(got) != "new image" {
		t.Fatalf("pinned destination contains %q, %v; want new image", got, err)
	}
	for path, want := range map[string]string{
		filepath.Join(replacement, "app", "marker"):     "outside sentinel",
		filepath.Join(replacement, stageName, "marker"): "replacement stage",
	} {
		got, err := os.ReadFile(path)
		if err != nil || string(got) != want {
			t.Fatalf("replacement path %s contains %q, %v; want %q", path, got, err, want)
		}
	}
}

func TestReplaceInstalledImageRestoresOldTreeWhenPublishFails(t *testing.T) {
	parent := t.TempDir()
	dst := filepath.Join(parent, "app")
	if err := os.Mkdir(dst, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dst, "old"), []byte("previous"), 0o600); err != nil {
		t.Fatal(err)
	}
	pinned, err := openDirectory(parent)
	if err != nil {
		t.Fatal(err)
	}
	defer pinned.Close()
	if err := replaceInstalledImageAtWith(pinned, "missing-stage", "app", func(int, string, string) error { return syscall.ENOSYS }); err == nil {
		t.Fatal("replacement unexpectedly succeeded without a staging tree")
	}
	got, err := os.ReadFile(filepath.Join(dst, "old"))
	if err != nil || string(got) != "previous" {
		t.Fatalf("previous image after failed publish = %q, %v", got, err)
	}
	entries, err := os.ReadDir(parent)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 1 || entries[0].Name() != "app" {
		t.Fatalf("replacement left unexpected entries: %v", entries)
	}
}

func TestReplaceInstalledImageFallbackPublishesAndCleansBackup(t *testing.T) {
	parent := t.TempDir()
	for dir, contents := range map[string]string{"stage": "new image", "app": "old image"} {
		path := filepath.Join(parent, dir)
		if err := os.Mkdir(path, 0o700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(path, "version"), []byte(contents), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	pinned, err := openDirectory(parent)
	if err != nil {
		t.Fatal(err)
	}
	defer pinned.Close()
	if err := replaceInstalledImageAtWith(pinned, "stage", "app", func(int, string, string) error { return syscall.ENOSYS }); err != nil {
		t.Fatal(err)
	}
	if got, err := os.ReadFile(filepath.Join(parent, "app", "version")); err != nil || string(got) != "new image" {
		t.Fatalf("fallback image = %q, %v; want new image", got, err)
	}
	entries, err := os.ReadDir(parent)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 1 || entries[0].Name() != "app" {
		t.Fatalf("fallback left staging or backup entries: %v", entries)
	}
}

func TestRenameExchangeAtAtomicallySwapsTrees(t *testing.T) {
	parent := t.TempDir()
	for path, contents := range map[string]string{filepath.Join(parent, "stage"): "new", filepath.Join(parent, "app"): "old"} {
		if err := os.Mkdir(path, 0o700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(path, "version"), []byte(contents), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	pinned, err := openDirectory(parent)
	if err != nil {
		t.Fatal(err)
	}
	defer pinned.Close()
	if err := renameExchangeAt(int(pinned.Fd()), "stage", "app"); err != nil {
		if errors.Is(err, syscall.ENOSYS) || errors.Is(err, syscall.EINVAL) || errors.Is(err, syscall.EOPNOTSUPP) {
			t.Skipf("renameat2 exchange is unavailable: %v", err)
		}
		t.Fatal(err)
	}
	for path, want := range map[string]string{filepath.Join(parent, "app"): "new", filepath.Join(parent, "stage"): "old"} {
		got, err := os.ReadFile(filepath.Join(path, "version"))
		if err != nil || string(got) != want {
			t.Fatalf("%s contains %q, %v; want %q", path, got, err, want)
		}
	}
}
