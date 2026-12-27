package main

import (
	"os"
	"os/exec"
	"syscall"
	"unsafe"
)

const suffix = ".exe"

func lockFile(f *os.File) error {
	var pos syscall.Overlapped
	// Match file_lock_open in file.c: exclusive, fail immediately, byte 0.
	ok, _, err := syscall.NewLazyDLL("kernel32.dll").NewProc("LockFileEx").Call(f.Fd(), 3, 0, 1, 0, uintptr(unsafe.Pointer(&pos)))
	if ok == 0 {
		return err
	}
	return nil
}
func relaunch(exe string, args []string) error {
	c := exec.Command(exe, args...)
	c.Stdin = os.Stdin
	c.Stdout = os.Stdout
	c.Stderr = os.Stderr
	return c.Start()
}
