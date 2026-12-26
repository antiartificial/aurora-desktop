package domain

import (
	"runtime"
	"syscall"
	"unsafe"
)

const renameExchangeFlag = 2

// renameExchangeAt atomically exchanges two entries relative to one already-
// open parent directory. A replacement of the parent's pathname cannot
// redirect either entry lookup.
func renameExchangeAt(dirfd int, oldName, newName string) error {
	var number uintptr
	switch runtime.GOARCH {
	case "amd64":
		number = 316
	case "arm64":
		number = 276
	default:
		return syscall.ENOSYS
	}
	oldPath, err := syscall.BytePtrFromString(oldName)
	if err != nil {
		return err
	}
	newPath, err := syscall.BytePtrFromString(newName)
	if err != nil {
		return err
	}
	_, _, errno := syscall.Syscall6(number,
		uintptr(dirfd), uintptr(unsafe.Pointer(oldPath)),
		uintptr(dirfd), uintptr(unsafe.Pointer(newPath)),
		renameExchangeFlag, 0)
	runtime.KeepAlive(oldPath)
	runtime.KeepAlive(newPath)
	if errno != 0 {
		return errno
	}
	return nil
}
