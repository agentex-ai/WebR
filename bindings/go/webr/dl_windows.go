//go:build windows

package webr

import "syscall"

func openLibrary(path string) (uintptr, error) {
	h, err := syscall.LoadLibrary(path)
	if err != nil {
		return 0, err
	}
	return uintptr(h), nil
}

func defaultLibCandidates() []string {
	return []string{
		"webr.dll",
		".\\webr.dll",
		"libwebr.dll",
	}
}
