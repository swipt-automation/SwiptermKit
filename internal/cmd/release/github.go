package main

import (
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"strings"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/artifact"
	"github.com/swipt-automation/SwiptermKit/internal/github"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const releasePath = "build/release"

type artifactRelease struct {
	artifact.Artifact
	title string
	files []string
}

var (
	guestRelease  = artifactRelease{artifact.Guest, "initramfs", []string{"initramfs.cpio.gz"}}
	binaryRelease = artifactRelease{artifact.Binary, "LibSwipterm", append([]string{"Bindings.swift"}, common.Map(frameworkNames, func(name string) string {
		return name + ".xcframework.zip"
	})...)}
)

func uploadedAsset(release *github.Release, name string) *github.Asset {
	return common.Find(release.GetAssets(), func(asset *github.Asset) bool {
		return asset.GetName() == name && asset.GetState() == "uploaded"
	})
}

func (item artifactRelease) complete(release *github.Release) bool {
	return common.All(item.files, func(name string) bool { return uploadedAsset(release, name) != nil })
}

func (item artifactRelease) upload(ctx context.Context, repository *github.Repository, tag string, commit string) (*github.Release, error) {
	current, err := repository.Release(ctx, tag)
	if err != nil {
		return nil, err
	}
	var missing []string
	for _, name := range item.files {
		if uploadedAsset(current, name) != nil {
			continue
		}
		path := filepath.Join(releasePath, tag, name)
		info, err := os.Stat(path)
		if err != nil {
			return nil, err
		}
		if info.Size() == 0 {
			return nil, E.New("empty release asset: ", path)
		}
		missing = append(missing, path)
	}
	if current == nil {
		current, err = repository.CreateRelease(ctx, github.ReleaseRequest{
			TagName:         tag,
			TargetCommitish: new(commit),
			Name:            new(tag),
			Body:            new(item.title + " " + commit[:7]),
			Draft:           new(true),
			Prerelease:      new(true),
		})
		if err != nil {
			return nil, err
		}
	}
	if len(missing) > 0 {
		err = repository.Upload(ctx, current, missing...)
		if err != nil {
			return nil, err
		}
	}
	if current.Draft || len(missing) > 0 {
		current, err = repository.PublishRelease(ctx, current)
		if err != nil {
			return nil, err
		}
	}
	if !item.complete(current) {
		return nil, E.New("incomplete release: ", tag)
	}
	return current, nil
}

func upload(ctx context.Context, arguments []string) error {
	if len(arguments) < 1 || len(arguments) > 2 {
		return errUsage
	}
	commit, err := tool.Output(exec.Command("git", "rev-parse", "HEAD"))
	if err != nil {
		return err
	}
	repository, err := github.OpenOrigin()
	if err != nil {
		return err
	}
	_, err = guestRelease.upload(ctx, repository, arguments[0], commit)
	if err != nil || len(arguments) == 1 {
		return err
	}

	tag := arguments[1]
	binary, err := binaryRelease.upload(ctx, repository, tag, commit)
	if err != nil {
		return err
	}
	err = repository.Download(ctx, binary, filepath.Join(releasePath, "Frameworks/Sources/LibSwipterm"), "Bindings.swift")
	if err != nil {
		return err
	}
	checksums := make(map[string]string)
	for _, asset := range binary.Assets {
		checksums[asset.GetName()] = strings.TrimPrefix(asset.GetDigest(), "sha256:")
	}
	return writeManifest(repository.String(), tag, filepath.Join(releasePath, manifestPath), checksums)
}

func publish(ctx context.Context, arguments []string) error {
	if len(arguments) != 2 {
		return errUsage
	}
	version, tag := arguments[0], arguments[1]
	repository, err := github.OpenOrigin()
	if err != nil {
		return err
	}
	tagged, err := repository.HasTag(ctx, version)
	if err != nil {
		return err
	}
	if !tagged {
		return E.New("missing tag: ", version)
	}
	current, err := repository.Release(ctx, version)
	if err != nil {
		return err
	}
	if current == nil {
		_, err = repository.CreateRelease(ctx, github.ReleaseRequest{
			TagName: version,
			Name:    new(version),
			Body:    new("SwiptermKit " + version + " (" + tag + ")"),
		})
		return err
	}
	if current.Draft {
		_, err = repository.PublishRelease(ctx, current)
	}
	return err
}
