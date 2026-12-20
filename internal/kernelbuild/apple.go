package kernelbuild

import (
	"os"
	"os/exec"
	"path/filepath"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const (
	IOSVersion      = "15.0"
	MacOSVersion    = "14.0"
	MacOSTarget     = "arm64-apple-macos" + MacOSVersion
	IOSTarget       = "arm64-apple-ios" + IOSVersion
	SimulatorTarget = IOSTarget + "-simulator"
)

var appleTargets = []string{MacOSTarget, IOSTarget, SimulatorTarget}

func AppleDirectory(target string) string {
	return filepath.Join("build", "apple", commit, target)
}

func PrepareApple() error {
	missing := common.Filter(appleTargets, func(target string) bool {
		return common.Any([]string{"vmlinux.a", "asm/host.h", "modules.cpio"}, func(name string) bool {
			_, err := os.Stat(filepath.Join(AppleDirectory(target), name))
			return err != nil
		})
	})
	if len(missing) == 0 {
		return nil
	}
	return buildApple("", missing)
}

func BuildApple(overlay string) error {
	return buildApple(overlay, appleTargets)
}

func buildApple(overlay string, targets []string) (err error) {
	// Netfilter builds both xt_HL.o and xt_hl.o. Source and output must preserve case.
	work, err := filepath.Abs("build/kernel")
	if err != nil {
		return err
	}
	err = os.MkdirAll(work, 0o755)
	if err != nil {
		return err
	}
	image := work + ".sparseimage"
	if _, err = os.Stat(image); os.IsNotExist(err) {
		err = tool.Run(exec.Command("hdiutil", "create", "-quiet", "-size", "12g", "-type", "SPARSE", "-fs", "Case-sensitive APFS", "-volname", "SwiptermKernel", image))
	}
	if err != nil {
		return err
	}
	err = tool.Run(exec.Command("hdiutil", "attach", "-quiet", "-nobrowse", "-mountpoint", work, image))
	if err != nil {
		return err
	}
	defer func() {
		err = E.Errors(err, tool.Run(exec.Command("hdiutil", "detach", "-quiet", work)))
	}()
	tree, err := prepare(work, overlay, "build")
	if err != nil {
		return err
	}
	for _, target := range targets {
		err = tree.buildAppleTarget(target)
		if err != nil {
			return E.Cause(err, "build kernel for ", target)
		}
	}
	return nil
}

func (t Tree) buildAppleTarget(target string) error {
	t.Output = filepath.Join(t.Output, target)
	err := t.BuildKernel(target)
	if err != nil {
		return err
	}
	directory := AppleDirectory(target)
	err = tool.CopyFile(filepath.Join(t.Output, "vmlinux"), filepath.Join(directory, "vmlinux.a"), 0o644)
	if err != nil {
		return err
	}
	err = tool.CopyFile(filepath.Join(t.Source, "arch/swipterm/include/asm/host.h"), filepath.Join(directory, "asm/host.h"), 0o644)
	if err != nil {
		return err
	}
	return t.PackageMachOModules(filepath.Join(directory, "modules.cpio"))
}
