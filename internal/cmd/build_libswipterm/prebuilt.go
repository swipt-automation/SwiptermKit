package main

import (
	"os"
	"os/exec"
	"path/filepath"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

type prebuilt struct {
	repository string
	version    string
	files      []string
}

var (
	darwinSystem = prebuilt{"swipt-automation/swipterm-darwin-system", "0.1.2026122201", []string{"darwin-system.tar.zst", "darwin-system.digest"}}
	nativeKernel = prebuilt{"swipt-automation/swipterm-kernel", "6.12.120-1", []string{"kernel.tar.gz"}}
)

// fetch downloads the pinned release, unless the build directory has it or files that were put there by hand.
func (p prebuilt) fetch() error {
	versionPath := filepath.Join(buildPath, p.files[0]+".version")
	version := readString(versionPath)
	if (version == "" || version == p.version) && common.All(p.files, func(name string) bool {
		_, err := os.Stat(filepath.Join(buildPath, name))
		return err == nil
	}) {
		return nil
	}
	arguments := []string{"release", "download", p.version, "--repo", p.repository, "--dir", buildPath, "--clobber"}
	for _, name := range p.files {
		arguments = append(arguments, "--pattern", name)
	}
	err := tool.Run(exec.Command("gh", arguments...))
	if err != nil {
		return E.Cause(err, "download ", p.repository, " ", p.version)
	}
	return os.WriteFile(versionPath, []byte(p.version), 0o644)
}
