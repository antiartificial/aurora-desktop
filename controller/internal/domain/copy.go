package domain

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"syscall"
	"unsafe"
)

const (
	sysOpenat2        = 437
	resolveNoSymlinks = 0x04
	linuxOPath        = 0x200000
)

type openHow struct{ flags, mode, resolve uint64 }

// openWithoutSymlinks asks the kernel to resolve every component atomically
// with RESOLVE_NO_SYMLINKS. O_NOFOLLOW alone protects only the final component.
func openWithoutSymlinks(path string, flags int, mode uint32) (*os.File, error) {
	absolute, err := filepath.Abs(path)
	if err != nil {
		return nil, err
	}
	name, err := syscall.BytePtrFromString(absolute)
	if err != nil {
		return nil, err
	}
	how := openHow{flags: uint64(flags), mode: uint64(mode), resolve: resolveNoSymlinks}
	fd, _, errno := syscall.Syscall6(
		sysOpenat2,
		0, // absolute paths ignore dirfd
		uintptr(unsafe.Pointer(name)),
		uintptr(unsafe.Pointer(&how)),
		unsafe.Sizeof(how),
		0,
		0,
	)
	if errno != 0 {
		if errno == syscall.ENOSYS {
			return openWithoutSymlinksWalk(absolute, flags, mode)
		}
		return nil, errno
	}
	return os.NewFile(fd, absolute), nil
}

// Older Linux kernels do not implement openat2. Walk from a root directory
// descriptor in that case, opening each parent with O_NOFOLLOW|O_DIRECTORY,
// then open the leaf with O_NOFOLLOW too. Each next lookup is relative to the
// already-open directory, so replacing a pathname component cannot redirect
// the copy outside the traversed tree.
func openWithoutSymlinksWalk(absolute string, flags int, mode uint32) (*os.File, error) {
	parts := strings.Split(strings.TrimPrefix(absolute, string(filepath.Separator)), string(filepath.Separator))
	if len(parts) == 0 || parts[len(parts)-1] == "" {
		return nil, &os.PathError{Op: "open", Path: absolute, Err: syscall.EISDIR}
	}
	f, err := syscall.Open(string(filepath.Separator), syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	for _, component := range parts[:len(parts)-1] {
		next, openErr := syscall.Openat(f, component,
			syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
		_ = syscall.Close(f)
		if openErr != nil {
			return nil, openErr
		}
		f = next
	}
	fd, err := syscall.Openat(f, parts[len(parts)-1], flags|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, mode)
	_ = syscall.Close(f)
	if err != nil {
		return nil, err
	}
	return os.NewFile(uintptr(fd), absolute), nil
}

// CopyTree copies regular files and directories (keeping modes). Symlinks
// and special files are skipped: an app image must not point outside itself.
// Source and destination trees are walked through directory descriptors so a
// concurrent rename or symlink replacement cannot redirect a later child
// lookup outside the opened tree.
func CopyTree(src, dst string) error {
	if err := os.MkdirAll(dst, 0o700); err != nil {
		return err
	}
	source, err := openDirectory(src)
	if err != nil {
		return err
	}
	defer source.Close()
	target, err := openDirectory(dst)
	if err != nil {
		return err
	}
	defer target.Close()
	return copyDirectory(source, target)
}

// copyTreeTo copies a source tree into an already-open destination directory.
// Keeping the destination descriptor lets installation stay anchored to the
// directory it opened even if its pathname is renamed or replaced mid-copy.
func copyTreeTo(src string, target *os.File) error {
	source, err := openDirectory(src)
	if err != nil {
		return err
	}
	defer source.Close()
	return copyDirectory(source, target)
}

func openDirectory(path string) (*os.File, error) {
	f, err := openWithoutSymlinks(path, syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	info, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, err
	}
	if !info.IsDir() {
		f.Close()
		return nil, &os.PathError{Op: "open", Path: path, Err: syscall.ENOTDIR}
	}
	return f, nil
}

// openFileAt walks a path below an already-open directory without following
// symlinks. It is used to verify entries inside a staged tree without
// re-resolving that tree through a pathname that may have been renamed.
func openFileAt(root *os.File, rel string) (*os.File, error) {
	clean := filepath.Clean(rel)
	if root == nil || rel == "" || filepath.IsAbs(rel) || clean == "." || clean == ".." ||
		strings.HasPrefix(clean, ".."+string(filepath.Separator)) {
		return nil, &os.PathError{Op: "openat", Path: rel, Err: syscall.EINVAL}
	}
	parts := strings.Split(clean, string(filepath.Separator))
	parentFD := int(root.Fd())
	ownedFD := -1
	for _, component := range parts[:len(parts)-1] {
		fd, err := syscall.Openat(parentFD, component,
			syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
		if ownedFD >= 0 {
			_ = syscall.Close(ownedFD)
		}
		if err != nil {
			return nil, err
		}
		ownedFD, parentFD = fd, fd
	}
	fd, err := syscall.Openat(parentFD, parts[len(parts)-1],
		syscall.O_RDONLY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
	if ownedFD >= 0 {
		_ = syscall.Close(ownedFD)
	}
	if err != nil {
		return nil, err
	}
	return os.NewFile(uintptr(fd), clean), nil
}

func copyDirectory(source, target *os.File) error {
	for {
		entries, err := source.ReadDir(128)
		if err != nil && err != io.EOF {
			return err
		}
		if len(entries) == 0 {
			return nil
		}
		for _, entry := range entries {
			if err := copyEntry(source, target, entry); err != nil {
				return err
			}
		}
	}
}

func copyEntry(source, target *os.File, entry fs.DirEntry) error {
	name := entry.Name()
	// O_PATH obtains metadata without opening a FIFO, device, or other special
	// file. fstat on this descriptor remains anchored to the pinned parent.
	metaFD, err := syscall.Openat(int(source.Fd()), name, linuxOPath|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
	if err != nil {
		if err == syscall.ENOENT || err == syscall.ELOOP {
			return nil
		}
		return err
	}
	meta := os.NewFile(uintptr(metaFD), name)
	info, err := meta.Stat()
	_ = meta.Close()
	if err != nil {
		return err
	}
	switch {
	case info.IsDir():
		if err := syscall.Mkdirat(int(target.Fd()), name, uint32(info.Mode().Perm()|0o700)); err != nil && err != syscall.EEXIST {
			return err
		}
		srcFD, err := syscall.Openat(int(source.Fd()), name, syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
		if err != nil {
			if err == syscall.ELOOP || err == syscall.ENOTDIR {
				return nil
			}
			return err
		}
		dstFD, err := syscall.Openat(int(target.Fd()), name, syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
		if err != nil {
			syscall.Close(srcFD)
			return err
		}
		src := os.NewFile(uintptr(srcFD), name)
		dst := os.NewFile(uintptr(dstFD), name)
		copyErr := copyDirectory(src, dst)
		_ = src.Close()
		_ = dst.Close()
		if copyErr != nil {
			return copyErr
		}
	case info.Mode().IsRegular():
		if err := copyFileAt(source, target, name); err != nil {
			// A source that changed into a symlink or special file after the
			// directory read is omitted just like one that was present initially.
			if errors.Is(err, syscall.ELOOP) || errors.Is(err, syscall.EINVAL) {
				return nil
			}
			return err
		}
	}
	return nil
}

func copyFileAt(source, target *os.File, name string) error {
	srcFD, err := syscall.Openat(int(source.Fd()), name, syscall.O_RDONLY|syscall.O_NONBLOCK|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
	if err != nil {
		return err
	}
	in := os.NewFile(uintptr(srcFD), name)
	defer in.Close()
	info, err := in.Stat()
	if err != nil {
		return err
	}
	return copyOpenedFileAt(in, target, name, info.Mode().Perm())
}

func copyOpenedFileAt(in *os.File, target *os.File, name string, perm fs.FileMode) error {
	info, err := in.Stat()
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() {
		return &os.PathError{Op: "copy", Path: name, Err: syscall.EINVAL}
	}
	// Never truncate an existing entry: it could be a hard link to a file
	// outside the image. Unlink it relative to the pinned destination directory,
	// then require exclusive creation so a concurrent replacement is not opened.
	if err := syscall.Unlinkat(int(target.Fd()), name); err != nil && err != syscall.ENOENT {
		return err
	}
	dstFD, err := syscall.Openat(int(target.Fd()), name, syscall.O_CREAT|syscall.O_EXCL|syscall.O_WRONLY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, uint32(perm.Perm()))
	if err != nil {
		return err
	}
	out := os.NewFile(uintptr(dstFD), name)
	// Open's mode is filtered through the process umask. App executables must
	// retain their declared execute bits even when controllerd has a restrictive
	// umask, so explicitly apply only the ordinary permission bits to this fresh inode.
	if err := out.Chmod(perm.Perm()); err != nil {
		_ = out.Close()
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		_ = out.Close()
		return err
	}
	return out.Close()
}

func copyFile(src, dst string, perm fs.FileMode) error {
	// App images may come from user-controlled directories. Pin the source file
	// and destination parent before copying; never truncate an existing target
	// inode, which could be a hard link outside the app image.
	in, err := openWithoutSymlinks(src, syscall.O_RDONLY|syscall.O_CLOEXEC, 0)
	if err != nil {
		return err
	}
	defer in.Close()
	parent, err := openDirectory(filepath.Dir(dst))
	if err != nil {
		return err
	}
	defer parent.Close()
	return copyOpenedFileAt(in, parent, filepath.Base(dst), perm)
}

func copyFileTo(src string, target *os.File, name string, perm fs.FileMode) error {
	in, err := openWithoutSymlinks(src, syscall.O_RDONLY|syscall.O_CLOEXEC, 0)
	if err != nil {
		return err
	}
	defer in.Close()
	return copyOpenedFileAt(in, target, name, perm)
}

func createDirectoryAt(parent *os.File, prefix string) (string, *os.File, error) {
	for attempt := 0; attempt < 8; attempt++ {
		var entropy [12]byte
		if _, err := rand.Read(entropy[:]); err != nil {
			return "", nil, err
		}
		name := prefix + hex.EncodeToString(entropy[:])
		if err := syscall.Mkdirat(int(parent.Fd()), name, 0o700); err != nil {
			if err == syscall.EEXIST {
				continue
			}
			return "", nil, err
		}
		fd, err := syscall.Openat(int(parent.Fd()), name,
			syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
		if err != nil {
			_ = removeTreeAt(parent, name)
			return "", nil, err
		}
		return name, os.NewFile(uintptr(fd), name), nil
	}
	return "", nil, syscall.EEXIST
}

// removeTreeAt removes one entry relative to a pinned directory. It never
// traverses symlinks, including entries replaced while a staged tree is being
// cleaned up.
func removeTreeAt(parent *os.File, name string) error {
	parentFD := int(parent.Fd())
	fd, err := syscall.Openat(parentFD, name,
		syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
	if err != nil {
		if err == syscall.ENOENT {
			return nil
		}
		if err == syscall.ENOTDIR || err == syscall.ELOOP {
			err = unlinkat(parentFD, name, 0)
			if err == syscall.ENOENT {
				return nil
			}
			if err == syscall.EISDIR {
				return removeTreeAt(parent, name)
			}
			return err
		}
		return err
	}
	dir := os.NewFile(uintptr(fd), name)
	for {
		entries, readErr := dir.ReadDir(128)
		for _, entry := range entries {
			child := entry.Name()
			var childErr error
			if entry.IsDir() {
				childErr = removeTreeAt(dir, child)
			} else {
				childErr = unlinkat(int(dir.Fd()), child, 0)
				if childErr == syscall.EISDIR {
					childErr = removeTreeAt(dir, child)
				}
			}
			if childErr != nil && childErr != syscall.ENOENT {
				_ = dir.Close()
				return childErr
			}
		}
		if readErr == io.EOF {
			break
		}
		if readErr != nil {
			_ = dir.Close()
			return readErr
		}
	}
	if err := dir.Close(); err != nil {
		return err
	}
	err = unlinkat(parentFD, name, atRemovedir)
	if err == syscall.ENOENT {
		return nil
	}
	return err
}

const atRemovedir = 0x200

func unlinkat(dirfd int, name string, flags uintptr) error {
	path, err := syscall.BytePtrFromString(name)
	if err != nil {
		return err
	}
	_, _, errno := syscall.Syscall(syscall.SYS_UNLINKAT, uintptr(dirfd), uintptr(unsafe.Pointer(path)), flags)
	runtime.KeepAlive(path)
	if errno != 0 {
		return errno
	}
	return nil
}
