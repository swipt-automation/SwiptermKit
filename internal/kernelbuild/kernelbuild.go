package kernelbuild

import (
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const (
	repository = "https://github.com/swipt-automation/swipterm-kernel.git"
	commit     = "1e9ef5d702c115e49c68ccab70e4df35f12f4f17"

	dockerfileDirectory = "internal/kernelbuild"
	containerName       = "swipterm-kernel"
	containerDirectory  = "/src"
	containerSource     = "/kernel"
)

var configLine = regexp.MustCompile(`^(?:(CONFIG_[A-Za-z0-9_]+)=.*|# (CONFIG_[A-Za-z0-9_]+) is not set)$`)

type Tree struct {
	Source string
	Output string
	Time   time.Time
}

func Main(packagePath string, output string, overlay string, build func(tree Tree) error) {
	if runtime.GOOS != "linux" {
		err := buildInContainer(packagePath, overlay)
		if err != nil {
			log.Fatal(err)
		}
		return
	}
	cache, err := os.UserCacheDir()
	if err != nil {
		log.Fatal(err)
	}
	tree, err := prepare(filepath.Join(cache, "swipterm-kernel"), overlay, output)
	if err != nil {
		log.Fatal(err)
	}
	err = build(tree)
	if err != nil {
		log.Fatal(err)
	}
}

func buildInContainer(packagePath string, overlay string) error {
	directory, err := os.Getwd()
	if err != nil {
		return err
	}
	builderPath := "build/" + filepath.Base(packagePath)
	run := []string{
		"run", "--rm",
		"-v", directory + ":" + containerDirectory,
		"-v", containerName + ":/root/.cache",
		"-w", containerDirectory,
	}
	if overlay != "" {
		overlay, err = filepath.Abs(overlay)
		if err != nil {
			return err
		}
		run = append(run, "-v", overlay+":"+containerSource+":ro", containerName, containerDirectory+"/"+builderPath, containerSource)
	} else {
		run = append(run, containerName, containerDirectory+"/"+builderPath)
	}
	compile := exec.Command("go", "build", "-o", builderPath, "./"+packagePath)
	compile.Env = append(os.Environ(), "GOOS=linux", "GOARCH="+runtime.GOARCH, "CGO_ENABLED=0")
	for _, command := range []*exec.Cmd{
		compile,
		exec.Command("docker", "build", "-t", containerName, dockerfileDirectory),
		exec.Command("docker", run...),
	} {
		err = tool.Run(command)
		if err != nil {
			return err
		}
	}
	return nil
}

func prepare(work string, overlay string, output string) (Tree, error) {
	source := filepath.Join(work, "linux-"+commit)
	makefile := filepath.Join(source, "Makefile")
	info, err := os.Stat(makefile)
	if err != nil {
		err = fetchSource(work, source)
		if err == nil {
			info, err = os.Stat(makefile)
		}
		if err != nil {
			return Tree{}, err
		}
	}
	tree := Tree{Source: source, Output: filepath.Join(work, output), Time: info.ModTime()}
	if overlay != "" {
		tree.Source, err = overlaySource(work, source, overlay)
		if err != nil {
			return Tree{}, err
		}
		tree.Output += "-local"
	}
	return tree, nil
}

func (t Tree) Make(arguments ...string) error {
	makeTool := "make"
	flags := []string{"LLVM=1"}
	if runtime.GOOS == "darwin" {
		makeTool = "gmake"
		flags = []string{"CC=clang -Wno-incompatible-sysroot", "HOSTCC=clang", "SOURCE_DATE_EPOCH=" + strconv.FormatInt(t.Time.Unix(), 10)}
	}
	args := []string{
		"-C", t.Source, "O=" + t.Output,
		"KBUILD_BUILD_USER=swipterm", "KBUILD_BUILD_HOST=swipterm", "KBUILD_BUILD_VERSION=1",
		"KBUILD_BUILD_TIMESTAMP=" + t.Time.UTC().Format(time.UnixDate),
		"-s", "-j" + strconv.Itoa(runtime.NumCPU()),
	}
	args = append(args, flags...)
	return tool.Run(exec.Command(makeTool, append(args, arguments...)...))
}

func (t Tree) BuildKernel(target string) error {
	arguments := []string{"ARCH=swipterm", "CLANG_TARGET_FLAGS_swipterm=" + target}
	err := t.Make(append(arguments, "container_defconfig")...)
	if err != nil {
		return err
	}
	err = VerifyConfig(filepath.Join(t.Source, "arch/swipterm/configs/container_defconfig"), filepath.Join(t.Output, ".config"))
	if err != nil {
		return err
	}
	return t.Make(append(arguments, "vmlinux")...)
}

func overlaySource(work string, base string, overlay string) (string, error) {
	source := filepath.Join(work, "linux-local")
	staging := source + ".next"
	err := os.RemoveAll(staging)
	if err != nil {
		return "", err
	}
	err = tool.Run(exec.Command("cp", "-al", base, staging))
	if err != nil {
		return "", err
	}
	archive := exec.Command("tar", "-C", overlay, "--exclude=./.git", "-cf", "-", ".")
	archive.Stderr = os.Stderr
	extract := exec.Command("tar", "-C", staging, "-xf", "-")
	extract.Stderr = os.Stderr
	extract.Stdin, err = archive.StdoutPipe()
	if err != nil {
		return "", err
	}
	err = archive.Start()
	if err != nil {
		return "", err
	}
	err = E.Errors(extract.Run(), archive.Wait())
	if err != nil {
		return "", E.Cause(err, "overlay ", overlay)
	}
	err = tool.Run(exec.Command("rsync", "-rlp", "--checksum", "--delete", staging+"/", source+"/"))
	if err != nil {
		return "", err
	}
	return source, os.RemoveAll(staging)
}

func ConfigSymbol(line string) string {
	match := configLine.FindStringSubmatch(line)
	if match == nil {
		return ""
	}
	if match[1] != "" {
		return match[1]
	}
	return match[2]
}

func VerifyConfig(requestedPath string, resolvedPath string) error {
	requestedBytes, err := os.ReadFile(requestedPath)
	if err != nil {
		return err
	}
	resolvedBytes, err := os.ReadFile(resolvedPath)
	if err != nil {
		return err
	}
	resolved := make(map[string]string)
	for line := range strings.SplitSeq(string(resolvedBytes), "\n") {
		symbol := ConfigSymbol(line)
		if symbol != "" {
			resolved[symbol] = line
		}
	}
	var mismatches []string
	for line := range strings.SplitSeq(string(requestedBytes), "\n") {
		symbol := ConfigSymbol(line)
		if symbol == "" {
			continue
		}
		have, exists := resolved[symbol]
		if have == line || (!exists && strings.HasPrefix(line, "#")) {
			continue
		}
		if !exists {
			have = "absent"
		}
		mismatches = append(mismatches, "requested "+line+", resolved "+have)
	}
	if len(mismatches) > 0 {
		return E.New("kernel configuration mismatch:\n", strings.Join(mismatches, "\n"))
	}
	return nil
}

func fetchSource(work string, source string) error {
	repositoryPath := filepath.Join(work, "linux.git")
	_, err := os.Stat(repositoryPath)
	if err != nil {
		err = tool.Run(exec.Command("git", "init", "--quiet", "--bare", repositoryPath))
		if err != nil {
			return err
		}
	}
	remote := repository
	local, err := filepath.Abs("../swipterm-kernel")
	if err != nil {
		return err
	}
	if exec.Command("git", "-C", local, "cat-file", "-e", commit+"^{commit}").Run() == nil {
		remote = local
	}
	err = tool.Run(exec.Command("git", "-C", repositoryPath, "fetch", "--quiet", "--depth", "1", remote, commit))
	if err != nil {
		return err
	}
	temporary := source + ".partial"
	err = os.RemoveAll(temporary)
	if err == nil {
		err = os.MkdirAll(temporary, 0o755)
	}
	if err != nil {
		return err
	}
	archive := exec.Command("git", "-C", repositoryPath, "archive", "--format=tar", commit)
	archive.Stderr = os.Stderr
	extract := exec.Command("tar", "-x", "-C", temporary)
	extract.Stderr = os.Stderr
	extract.Stdin, err = archive.StdoutPipe()
	if err != nil {
		return err
	}
	err = archive.Start()
	if err != nil {
		return err
	}
	err = E.Errors(extract.Run(), archive.Wait())
	if err != nil {
		return E.Cause(err, "extract ", commit)
	}
	err = os.RemoveAll(source)
	if err != nil {
		return err
	}
	return os.Rename(temporary, source)
}
