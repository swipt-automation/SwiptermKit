package main

import (
	"context"
	"os"
	"path/filepath"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/github"
)

type prebuilt struct {
	repository string
	version    string
	files      []string
}

var nativeKernel = prebuilt{"swipt-automation/swipterm-kernel", "6.12.120-4", []string{"kernel.tar.gz"}}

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
	repository, err := github.Open(p.repository)
	if err != nil {
		return err
	}
	err = download(repository, p.version, p.files...)
	if err != nil {
		return err
	}
	return os.WriteFile(versionPath, []byte(p.version), 0o644)
}

func download(repository *github.Repository, tag string, names ...string) error {
	ctx := context.Background()
	release, err := repository.Release(ctx, tag)
	if err != nil {
		return err
	}
	if release == nil {
		return E.New("missing release ", tag, " of ", repository)
	}
	return repository.Download(ctx, release, buildPath, names...)
}
