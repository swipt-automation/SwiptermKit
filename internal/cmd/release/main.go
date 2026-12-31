package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"flag"
	"fmt"
	"io"
	"log"
	"os"
	"os/exec"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	F "github.com/sagernet/sing/common/format"
	"github.com/swipt-automation/SwiptermKit/internal/github"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const (
	manifestPath = "Package.swift"
)

var frameworkNames = []string{"CLibSwipterm", "LibSwiptermKernel", "LibSwiptermDarwin", "LibSwiptermDarwinWorker"}

var (
	versionPattern = regexp.MustCompile(`^(\d+)\.(\d+)\.(\d+)$`)
	errUsage       = E.New("usage: release resolve [VERSION] | release upload GUEST_TAG [BINARY_TAG] | release publish VERSION BINARY_TAG | release manifest [-repository OWNER/NAME -binary-tag BINARY_TAG] [-output FILE]")
)

type version [3]int64

func parseVersion(value string) (version, bool) {
	match := versionPattern.FindStringSubmatch(value)
	if match == nil {
		return version{}, false
	}
	var parsed version
	for index := range parsed {
		number, err := strconv.ParseInt(match[index+1], 10, 64)
		if err != nil {
			return version{}, false
		}
		parsed[index] = number
	}
	return parsed, true
}

func (v version) String() string {
	return F.ToString(v[0], ".", v[1], ".", v[2])
}

func main() {
	if len(os.Args) < 2 {
		log.Fatal(errUsage)
	}
	ctx := context.Background()
	var err error
	switch os.Args[1] {
	case "resolve":
		err = resolve(ctx, os.Args[2:])
	case "upload":
		err = upload(ctx, os.Args[2:])
	case "publish":
		err = publish(ctx, os.Args[2:])
	case "manifest":
		err = manifest(os.Args[2:])
	default:
		err = errUsage
	}
	if err != nil {
		log.Fatal(err)
	}
}

func resolve(ctx context.Context, arguments []string) error {
	if len(arguments) > 1 {
		return errUsage
	}
	requested := ""
	if len(arguments) == 1 {
		requested = arguments[0]
	}
	remote, err := tool.Output(exec.Command("git", "ls-remote", "--tags", "--refs", "origin"))
	if err != nil {
		return err
	}
	tags := common.Map(strings.Fields(remote), func(field string) string {
		return strings.TrimPrefix(field, "refs/tags/")
	})
	repository, err := github.OpenOrigin()
	if err != nil {
		return err
	}
	nextVersion, err := resolveVersion(ctx, repository, requested, tags, time.Now().UTC())
	if err != nil {
		return err
	}
	var result strings.Builder
	result.WriteString(F.ToString("VERSION=", nextVersion, "\n"))
	for _, item := range []artifactRelease{guestRelease, binaryRelease} {
		tag, err := item.Tag()
		if err != nil {
			return err
		}
		current, err := repository.Release(ctx, tag)
		if err != nil {
			return err
		}
		result.WriteString(F.ToString(
			strings.ToUpper(item.Name), "_TAG=", tag, "\n",
			strings.ToUpper(item.Name), "_EXISTS=", item.complete(current), "\n",
		))
	}
	_, err = os.Stdout.WriteString(result.String())
	return err
}

func resolveVersion(ctx context.Context, repository *github.Repository, requested string, tags []string, now time.Time) (version, error) {
	versions := common.FilterNotDefault(common.Map(tags, func(tag string) version {
		parsed, _ := parseVersion(tag)
		return parsed
	}))
	var latest version
	if len(versions) > 0 {
		latest = slices.MaxFunc(versions, func(left version, right version) int {
			return slices.Compare(left[:], right[:])
		})
		resume := requested == latest.String()
		if requested == "" {
			current, err := repository.Release(ctx, latest.String())
			if err != nil {
				return version{}, err
			}
			resume = current == nil || current.Draft
		}
		if resume {
			err := tool.Run(exec.Command("git", "fetch", "--no-tags", "origin", "refs/tags/"+latest.String()))
			if err != nil {
				return version{}, err
			}
			parent, err := tool.Output(exec.Command("git", "show", "-s", "--format=%P", "FETCH_HEAD"))
			if err != nil {
				return version{}, err
			}
			commit, err := tool.Output(exec.Command("git", "rev-parse", "HEAD"))
			if err != nil {
				return version{}, err
			}
			if parent == commit {
				return latest, nil
			}
		}
	}
	var next version
	if requested != "" {
		parsed, ok := parseVersion(requested)
		if !ok {
			return version{}, E.New("version must be MAJOR.MINOR.PATCH: ", requested)
		}
		next = parsed
	} else {
		if len(versions) == 0 {
			return version{}, E.New("no version tag to derive MAJOR.MINOR from; pass a version")
		}
		today := now.Format("20060102")
		revision := int64(1)
		if patch := strconv.FormatInt(latest[2], 10); strings.HasPrefix(patch, today) && len(patch) > len(today) {
			previous, err := strconv.ParseInt(patch[len(today):], 10, 64)
			if err != nil {
				return version{}, err
			}
			revision = previous + 1
		}
		patch, err := strconv.ParseInt(fmt.Sprintf("%s%02d", today, revision), 10, 64)
		if err != nil {
			return version{}, err
		}
		next = version{latest[0], latest[1], patch}
	}
	if len(versions) > 0 && slices.Compare(next[:], latest[:]) <= 0 {
		return version{}, E.New("version must be newer than ", latest, ": ", next)
	}
	return next, nil
}

func manifest(arguments []string) error {
	flags := flag.NewFlagSet("manifest", flag.ContinueOnError)
	repository := flags.String("repository", "", "GitHub repository that publishes the binaries")
	binaryTag := flags.String("binary-tag", "", "release tag of the binary frameworks")
	output := flags.String("output", manifestPath, "destination for the generated manifest")
	err := flags.Parse(arguments)
	if err != nil {
		return err
	}
	if flags.NArg() != 0 || (*repository == "") != (*binaryTag == "") {
		return errUsage
	}
	return writeManifest(*repository, *binaryTag, *output, nil)
}

func checksum(path string) (string, error) {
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
	return hex.EncodeToString(hash.Sum(nil)), nil
}

func writeManifest(repository string, binaryTag string, output string, checksums map[string]string) error {
	content, err := os.ReadFile(manifestPath)
	if err != nil {
		return err
	}
	for _, frameworkName := range frameworkNames {
		frameworkPath := "Frameworks/" + frameworkName + ".xcframework"
		location := regexp.MustCompile(`(?m)^([ \t]*)(?:path: "` + regexp.QuoteMeta(frameworkPath) + `"|url: "[^"\n]*/` +
			regexp.QuoteMeta(frameworkName) + `\.xcframework\.zip",\n[ \t]*checksum: "[^"\n]*")$`)
		if len(location.FindAllIndex(content, -1)) != 1 {
			return E.New(manifestPath, " must declare the ", frameworkName, " binary target by exactly one path or url and checksum")
		}
		replacement := `${1}path: "` + frameworkPath + `"`
		if repository != "" {
			name := frameworkName + ".xcframework.zip"
			digest := checksums[name]
			if checksums == nil {
				digest, err = checksum("build/" + name)
				if err != nil {
					return err
				}
			}
			replacement = F.ToString(
				`${1}url: "https://github.com/`, repository, "/releases/download/", binaryTag, "/", frameworkName, `.xcframework.zip",`, "\n",
				`${1}checksum: "`, digest, `"`,
			)
		}
		content = location.ReplaceAll(content, []byte(replacement))
	}
	return os.WriteFile(output, content, 0o644)
}
