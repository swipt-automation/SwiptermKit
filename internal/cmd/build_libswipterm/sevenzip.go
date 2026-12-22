package main

import (
	"crypto/sha256"
	"encoding/hex"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const (
	sevenZipRepository = "https://github.com/ip7z/7zip.git"
	sevenZipTag        = "26.06"
	sevenZipRevision   = "d3296e39e1f1f92c7b41c0c3848e65640428d42d"
	sevenZipSource     = "Darwin/7zip"
)

// buildSevenZip builds 7zz, which reads disk images for containers, and its license into directory.
func buildSevenZip(platform platform, directory string) ([]string, error) {
	entitlements := filepath.Join(sevenZipSource, "7zz.entitlements")
	patches, err := glob(filepath.Join(sevenZipSource, "*.patch"))
	if err != nil {
		return nil, err
	}
	digest := sha256.New()
	digest.Write([]byte(sevenZipRevision + "\n" + platform.target + "\n"))
	for _, path := range append(slices.Clone(patches), entitlements) {
		content, err := os.ReadFile(path)
		if err != nil {
			return nil, err
		}
		digest.Write(content)
	}
	signature := hex.EncodeToString(digest.Sum(nil))
	stamp := filepath.Join(directory, "7zz.sha256")
	outputs := []string{filepath.Join(directory, "7zz"), filepath.Join(directory, "7zip-license.txt")}
	if readString(stamp) == signature && common.All(outputs, func(path string) bool {
		_, err := os.Stat(path)
		return err == nil
	}) {
		return outputs, nil
	}

	work, err := os.MkdirTemp("", "7zip-*")
	if err != nil {
		return nil, err
	}
	defer os.RemoveAll(work)
	err = tool.Run(exec.Command("git", "clone", "-q", "--depth", "1", "--branch", sevenZipTag, sevenZipRepository, work))
	if err != nil {
		return nil, err
	}
	revision, err := tool.Output(exec.Command("git", "-C", work, "rev-parse", "HEAD"))
	if err != nil {
		return nil, err
	}
	if revision != sevenZipRevision {
		return nil, E.New("7-Zip ", sevenZipTag, " is ", revision, " instead of ", sevenZipRevision)
	}
	for _, patch := range patches {
		patch, err = filepath.Abs(patch)
		if err != nil {
			return nil, err
		}
		err = tool.Run(exec.Command("git", "-C", work, "apply", patch))
		if err != nil {
			return nil, err
		}
	}
	sdkPath, err := tool.Output(exec.Command("xcrun", "--sdk", platform.sdk, "--show-sdk-path"))
	if err != nil {
		return nil, err
	}
	bundle := filepath.Join(work, "CPP/7zip/Bundles/Alone2")
	err = tool.Run(exec.Command("make", "-C", bundle, "-f", "../../cmpl_mac_arm64.mak", "-j"+strconv.Itoa(runtime.NumCPU()),
		"O=output", "DISABLE_RAR=1", "USE_ASM=", "MY_ARCH=-target "+platform.target+" -isysroot "+sdkPath, "CFLAGS_WARN_WALL=-Wall"))
	if err != nil {
		return nil, err
	}
	binary := filepath.Join(bundle, "output/7zz")
	err = tool.Run(exec.Command("codesign", "--force", "--sign", "-", "--timestamp=none", "--entitlements", entitlements, binary))
	if err != nil {
		return nil, err
	}
	var license []byte
	for _, name := range []string{"License.txt", "copying.txt"} {
		content, err := os.ReadFile(filepath.Join(work, "DOC", name))
		if err != nil {
			return nil, err
		}
		license = append(license, content...)
	}
	err = E.Errors(tool.CopyFile(binary, outputs[0], 0o755), os.WriteFile(outputs[1], license, 0o644))
	if err != nil {
		return nil, err
	}
	return outputs, os.WriteFile(stamp, []byte(signature), 0o644)
}
