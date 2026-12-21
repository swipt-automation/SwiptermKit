package kernelbuild

import (
	"debug/macho"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"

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

var expectedMachOSections = map[string][]string{
	"__TEXT": {
		"__kernel_text",
		"__noinstr_text",
		"__cpuidle_text",
		"__sched_text",
		"__lock_text",
		"__irqentry_text",
		"__softirq_text",
		"__ref_text",
		"__init_text",
		"__exit_text",
	},
	"__KERNEL": {
		"__kernel_rodata",
		"__kernel_cstring",
		"__kernel_lit4",
		"__kernel_lit8",
		"__kernel_lit16",
		"__ref_rodata",
		"__sched_stop",
		"__sched_dl",
		"__sched_rt",
		"__sched_fair",
		"__sched_ext",
		"__sched_idle",
		"__ro_after_init",
		"__builtin_fw",
		"__param",
		"__modver",
		"__ex_table",
		"__notes",
		"__modinfo",
		"__init_data",
		"__init_rodata",
		"__init_setup",
		"__initcallearly",
		"__initcall0",
		"__initcall0s",
		"__initcall1",
		"__initcall1s",
		"__initcall2",
		"__initcall2s",
		"__initcall3",
		"__initcall3s",
		"__initcall4",
		"__initcall4s",
		"__initcall5",
		"__initcall5s",
		"__initcallrootfs",
		"__initcall6",
		"__initcall6s",
		"__initcall7",
		"__initcall7s",
		"__con_initcall",
		"__early_lsm_info",
		"__lsm_info",
		"__earlycon",
		"__reservedmem_of",
		"__reservedmem_oe",
		"__irqchip_of",
		"__irqchip_oe",
		"__clk_of",
		"__clk_oe",
		"__timer_of",
		"__timer_oe",
		"__exit_data",
		"__exitcall",
		"__percpu_first",
		"__percpu_page",
		"__percpu_rdmost",
		"__percpu",
		"__percpu_shared",
		"__kernel_data",
		"__once",
		"__ref_data",
		"__bug_table",
		"__addressable",
		"__kernel_bss",
	},
}

func AppleDirectory(target string) string {
	return filepath.Join("build", "apple", commit, target)
}

func PrepareApple() error {
	missing := common.Filter(appleTargets, func(target string) bool {
		directory := AppleDirectory(target)
		if common.Any([]string{"vmlinux.a", "asm/host.h", "modules.cpio"}, func(name string) bool {
			_, err := os.Stat(filepath.Join(directory, name))
			return err != nil
		}) {
			return true
		}
		return verifyMachOArchive(filepath.Join(directory, "vmlinux.a")) != nil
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
	archive := filepath.Join(directory, "vmlinux.a")
	err = tool.CopyFile(filepath.Join(t.Output, "vmlinux"), archive, 0o644)
	if err != nil {
		return err
	}
	err = verifyMachOArchive(archive)
	if err != nil {
		os.Remove(archive)
		return err
	}
	err = tool.CopyFile(filepath.Join(t.Source, "arch/swipterm/include/asm/host.h"), filepath.Join(directory, "asm/host.h"), 0o644)
	if err != nil {
		return err
	}
	return t.PackageMachOModules(filepath.Join(directory, "modules.cpio"))
}

func verifyMachOArchive(path string) error {
	file, err := os.Open(path)
	if err != nil {
		return err
	}
	defer file.Close()
	reader, err := archiveMember(file, "vmlinux.kernel.o")
	if err != nil {
		return E.Cause(err, "read ", path)
	}
	object, err := macho.NewFile(reader)
	if err != nil {
		return E.Cause(err, "parse Mach-O ", path)
	}
	return verifyMachOSections(object)
}

func archiveMember(file *os.File, target string) (*io.SectionReader, error) {
	var magic [8]byte
	_, err := io.ReadFull(file, magic[:])
	if err != nil {
		return nil, err
	}
	if string(magic[:]) != "!<arch>\n" {
		return nil, E.New("invalid archive header")
	}
	offset := int64(len(magic))
	var header [60]byte
	for {
		_, err = file.ReadAt(header[:], offset)
		if err == io.EOF {
			return nil, E.New("missing archive member ", target)
		}
		if err != nil {
			return nil, err
		}
		if header[58] != '`' || header[59] != '\n' {
			return nil, E.New("corrupt archive member header")
		}
		size, err := strconv.ParseInt(strings.TrimSpace(string(header[48:58])), 10, 64)
		if err != nil || size < 0 {
			return nil, E.New("invalid archive member size")
		}
		dataOffset := offset + int64(len(header))
		name := strings.TrimRight(string(header[0:16]), " ")
		if extended, ok := strings.CutPrefix(name, "#1/"); ok {
			nameLength, err := strconv.ParseInt(extended, 10, 64)
			if err != nil || nameLength < 0 || nameLength > size {
				return nil, E.New("invalid extended archive member name")
			}
			nameBytes := make([]byte, nameLength)
			_, err = file.ReadAt(nameBytes, dataOffset)
			if err != nil {
				return nil, err
			}
			name = strings.TrimRight(string(nameBytes), "\x00")
			dataOffset += nameLength
			size -= nameLength
		}
		if name == target {
			return io.NewSectionReader(file, dataOffset, size), nil
		}
		offset = dataOffset + size
		if offset%2 != 0 {
			offset++
		}
	}
}

func verifyMachOSections(object *macho.File) error {
	for segment, expected := range expectedMachOSections {
		positions := make(map[string]int, len(expected))
		addrs := make(map[string]uint64, len(expected))
		for index, section := range object.Sections {
			if section.Seg == segment {
				positions[section.Name] = index
				addrs[section.Name] = section.Addr
			}
		}
		previousIndex := -1
		var previousAddr uint64
		var previousName string
		for _, name := range expected {
			index, exists := positions[name]
			if !exists {
				return E.New("missing Mach-O section ", segment, ",", name)
			}
			addr := addrs[name]
			if index <= previousIndex || addr < previousAddr {
				return E.New("out-of-order Mach-O section ", segment, ",", name, " after ", previousName)
			}
			previousIndex = index
			previousAddr = addr
			previousName = name
		}
	}
	return nil
}
