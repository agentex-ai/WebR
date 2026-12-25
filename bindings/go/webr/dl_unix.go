//go:build unix

package webr

import (
	"runtime"

	"github.com/ebitengine/purego"
)

func openLibrary(path string) (uintptr, error) {
	return purego.Dlopen(path, purego.RTLD_NOW|purego.RTLD_LOCAL)
}

func defaultLibCandidates() []string {
	if runtime.GOOS == "darwin" {
		return []string{
			"./libwebr.dylib",
			"libwebr.dylib",
			"/usr/local/lib/libwebr.dylib",
			"/opt/homebrew/lib/libwebr.dylib",
		}
	}
	return []string{
		"./libwebr.so",
		"libwebr.so",
		"/usr/local/lib/libwebr.so",
		"/usr/lib/libwebr.so",
	}
}
