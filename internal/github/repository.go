package github

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"time"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"

	"github.com/google/go-github/v91/github"
	"golang.org/x/sync/errgroup"
)

const (
	retryInterval = 10 * time.Second
	retryAttempts = 30
)

var repositoryPattern = regexp.MustCompile(`(?:^|github\.com[:/])([^/:]+)/([^/]+?)(?:\.git)?$`)

type (
	Release        = github.RepositoryRelease
	Asset          = github.ReleaseAsset
	ReleaseRequest = github.CreateReleaseRequest
)

type Repository struct {
	client *github.Client
	owner  string
	name   string
}

func Open(repository string) (*Repository, error) {
	match := repositoryPattern.FindStringSubmatch(repository)
	if match == nil {
		return nil, E.New("not a GitHub repository: ", repository)
	}
	token, err := accessToken()
	if err != nil {
		return nil, err
	}
	transport := &http.Transport{Proxy: http.ProxyFromEnvironment, Protocols: new(http.Protocols)}
	transport.Protocols.SetHTTP1(true)
	client, err := github.NewClient(github.WithTransport(transport), github.WithAuthToken(token))
	if err != nil {
		return nil, err
	}
	return &Repository{client, match[1], match[2]}, nil
}

func OpenOrigin() (*Repository, error) {
	remote, err := tool.Output(exec.Command("git", "remote", "get-url", "origin"))
	if err != nil {
		return nil, err
	}
	return Open(remote)
}

func (r *Repository) String() string {
	return r.owner + "/" + r.name
}

func (r *Repository) HasTag(ctx context.Context, tag string) (bool, error) {
	return retry(ctx, func() (bool, error) {
		_, response, err := r.client.Git.GetRef(ctx, r.owner, r.name, "tags/"+tag)
		if notFound(response) {
			return false, nil
		}
		return err == nil, err
	})
}

func (r *Repository) Release(ctx context.Context, tag string) (*Release, error) {
	return retry(ctx, func() (*Release, error) { return r.findRelease(ctx, tag) })
}

func (r *Repository) findRelease(ctx context.Context, tag string) (*Release, error) {
	release, response, err := r.client.Repositories.GetReleaseByTag(ctx, r.owner, r.name, tag)
	if !notFound(response) {
		return release, err
	}
	for draft, err := range r.client.Repositories.ListReleasesIter(ctx, r.owner, r.name, &github.ListOptions{PerPage: 100}) {
		if err != nil {
			return nil, err
		}
		if draft.Draft && draft.TagName == tag {
			return draft, nil
		}
	}
	return nil, nil
}

func (r *Repository) CreateRelease(ctx context.Context, request ReleaseRequest) (*Release, error) {
	retrying := false
	return retry(ctx, func() (*Release, error) {
		if retrying {
			created, err := r.findRelease(ctx, request.TagName)
			if created != nil || err != nil {
				return created, err
			}
		}
		retrying = true
		release, _, err := r.client.Repositories.CreateRelease(ctx, r.owner, r.name, request)
		return release, err
	})
}

func (r *Repository) PublishRelease(ctx context.Context, release *Release) (*Release, error) {
	return retry(ctx, func() (*Release, error) {
		published, _, err := r.client.Repositories.UpdateRelease(ctx, r.owner, r.name, release.ID, github.UpdateReleaseRequest{Draft: new(false)})
		return published, err
	})
}

func (r *Repository) Upload(ctx context.Context, release *Release, paths ...string) error {
	group, ctx := errgroup.WithContext(ctx)
	for _, path := range paths {
		group.Go(func() error {
			digest, err := fileDigest(path)
			if err != nil {
				return err
			}
			_, err = retry(ctx, func() (*Asset, error) { return r.uploadAsset(ctx, release.ID, path, digest) })
			if err != nil {
				return E.Cause(err, "upload ", path)
			}
			log.Print("Uploaded ", release.TagName, " ", filepath.Base(path))
			return nil
		})
	}
	return group.Wait()
}

func (r *Repository) uploadAsset(ctx context.Context, releaseID int64, path string, digest string) (*Asset, error) {
	name := filepath.Base(path)
	assets, _, err := r.client.Repositories.ListReleaseAssets(ctx, r.owner, r.name, releaseID, &github.ListOptions{PerPage: 100})
	if err != nil {
		return nil, err
	}
	existing := common.Find(assets, func(asset *Asset) bool { return asset.GetName() == name })
	if existing != nil {
		if existing.GetState() == "uploaded" && existing.GetDigest() == digest {
			return existing, nil
		}
		response, err := r.client.Repositories.DeleteReleaseAsset(ctx, r.owner, r.name, existing.GetID())
		if err != nil && !notFound(response) {
			return nil, err
		}
	}
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	asset, _, err := r.client.Repositories.UploadReleaseAsset(ctx, r.owner, r.name, releaseID, &github.UploadOptions{Name: name}, file)
	if err != nil {
		return nil, err
	}
	if asset.GetState() != "uploaded" || asset.GetDigest() != digest {
		return nil, E.New("GitHub stored ", asset.GetState(), " ", asset.GetDigest(), " instead of ", digest)
	}
	return asset, nil
}

func (r *Repository) Download(ctx context.Context, release *Release, directory string, names ...string) error {
	err := os.MkdirAll(directory, 0o755)
	if err != nil {
		return err
	}
	group, ctx := errgroup.WithContext(ctx)
	for _, name := range names {
		group.Go(func() error {
			asset := common.Find(release.Assets, func(asset *Asset) bool { return asset.GetName() == name })
			if asset == nil {
				return E.New("release ", release.TagName, " of ", r, " has no ", name)
			}
			path := filepath.Join(directory, name)
			digest, err := fileDigest(path)
			if err == nil && digest == asset.GetDigest() {
				return nil
			}
			_, err = retry(ctx, func() (*Asset, error) { return asset, r.downloadAsset(ctx, asset, path) })
			if err != nil {
				return E.Cause(err, "download ", name, " of ", r, " ", release.TagName)
			}
			return nil
		})
	}
	return group.Wait()
}

func (r *Repository) downloadAsset(ctx context.Context, asset *Asset, path string) error {
	content, _, err := r.client.Repositories.DownloadReleaseAsset(ctx, r.owner, r.name, asset.GetID(), http.DefaultClient)
	if err != nil {
		return err
	}
	defer content.Close()
	partial := path + ".partial"
	file, err := os.Create(partial)
	if err != nil {
		return err
	}
	defer os.Remove(partial)
	hash := sha256.New()
	_, err = io.Copy(io.MultiWriter(file, hash), content)
	err = E.Errors(err, file.Close())
	if err != nil {
		return err
	}
	if digest := "sha256:" + hex.EncodeToString(hash.Sum(nil)); digest != asset.GetDigest() {
		return E.New("checksum mismatch: ", digest, " instead of ", asset.GetDigest())
	}
	return os.Rename(partial, path)
}

func fileDigest(path string) (string, error) {
	file, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer file.Close()
	hash := sha256.New()
	_, err = io.Copy(hash, file)
	if err != nil {
		return "", err
	}
	return "sha256:" + hex.EncodeToString(hash.Sum(nil)), nil
}

func retry[T any](ctx context.Context, operation func() (T, error)) (T, error) {
	for attempt := 1; ; attempt++ {
		result, err := operation()
		if err == nil || attempt == retryAttempts || !temporary(err) {
			return result, err
		}
		log.Print(err, ", retrying")
		select {
		case <-ctx.Done():
			return result, ctx.Err()
		case <-time.After(retryInterval):
		}
	}
}

func temporary(err error) bool {
	if failure, ok := errors.AsType[*github.ErrorResponse](err); ok {
		// The upload host answers 404 for a release it does not know yet.
		return failure.Response.StatusCode >= http.StatusInternalServerError ||
			failure.Response.StatusCode == http.StatusNotFound && failure.Response.Request.URL.Host == "uploads.github.com"
	}
	_, failed := errors.AsType[net.Error](err)
	return failed || errors.Is(err, io.ErrUnexpectedEOF)
}

func notFound(response *github.Response) bool {
	return response != nil && response.StatusCode == http.StatusNotFound
}
