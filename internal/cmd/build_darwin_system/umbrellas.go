package main

import (
	"os"
	"path"
	"path/filepath"
	"slices"
	"strconv"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
)

type umbrellaStub struct {
	installName string
	reexports   []string
	source      string
}

var umbrellaStubs = []umbrellaStub{
	{
		installName: "/System/Library/Frameworks/System.framework/Versions/B/System",
		reexports:   []string{"/usr/lib/libSystem.B.dylib"},
	},
	subframeworkStub("CoreServices", "A", "AE", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	subframeworkStub("CoreServices", "A", "CarbonCore", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	subframeworkStub("CoreServices", "A", "DictionaryServices", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	subframeworkStub("CoreServices", "A", "FSEvents", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	subframeworkStub("CoreServices", "A", "LaunchServices", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	subframeworkStub("CoreServices", "A", "Metadata", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	subframeworkStub("CoreServices", "A", "OSServices", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	subframeworkStub("CoreServices", "A", "SearchKit", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	subframeworkStub("CoreServices", "A", "SharedFileList", "A", "/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices"),
	{
		installName: "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices",
		reexports: []string{
			"/System/Library/Frameworks/ColorSync.framework/Versions/A/ColorSync",
			"/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics",
			"/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices",
			"/System/Library/Frameworks/CoreText.framework/Versions/A/CoreText",
			"/System/Library/Frameworks/ImageIO.framework/Versions/A/ImageIO",
		},
		source: `
__attribute__((visibility("default"))) int SetApplicationIsDaemon(unsigned char daemon) { return daemon ? 0 : -4; }
__attribute__((visibility("default"))) const double ApplicationServicesVersionNumber = 66.0;
__attribute__((visibility("default"))) const unsigned char ApplicationServicesVersionString[] = "@(#)PROGRAM:ApplicationServices  PROJECT:ApplicationServices-66\n";
`,
	},
	subframeworkStub("ApplicationServices", "A", "ATS", "A", "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices"),
	subframeworkStub("ApplicationServices", "A", "ATSUI", "A", "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices"),
	subframeworkStub("ApplicationServices", "A", "ColorSync", "A", "/System/Library/Frameworks/ColorSync.framework/Versions/A/ColorSync"),
	subframeworkStub("ApplicationServices", "A", "ColorSyncLegacy", "A", "/System/Library/Frameworks/ColorSync.framework/Versions/A/ColorSync"),
	subframeworkStub("ApplicationServices", "A", "CoreGraphics", "A", "/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics"),
	subframeworkStub("ApplicationServices", "A", "CoreText", "A", "/System/Library/Frameworks/CoreText.framework/Versions/A/CoreText"),
	subframeworkStub("ApplicationServices", "A", "HIServices", "A", "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices"),
	subframeworkStub("ApplicationServices", "A", "ImageIO", "A", "/System/Library/Frameworks/ImageIO.framework/Versions/A/ImageIO"),
	subframeworkStub("ApplicationServices", "A", "PrintCore", "A", "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices"),
	subframeworkStub("ApplicationServices", "A", "QD", "A", "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices"),
	subframeworkStub("ApplicationServices", "A", "SpeechSynthesis", "A", "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices"),
	{
		installName: "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon",
		reexports: []string{
			"/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices",
			"/System/Library/Frameworks/CoreServices.framework/Versions/A/CoreServices",
		},
	},
	subframeworkStub("Carbon", "A", "CommonPanels", "A", "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon"),
	subframeworkStub("Carbon", "A", "HIToolbox", "A", "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon"),
	subframeworkStub("Carbon", "A", "Help", "A", "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon"),
	subframeworkStub("Carbon", "A", "ImageCapture", "A", "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon"),
	subframeworkStub("Carbon", "A", "Ink", "A", "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon"),
	subframeworkStub("Carbon", "A", "OpenScripting", "A", "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon"),
	subframeworkStub("Carbon", "A", "SecurityHI", "A", "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon"),
	subframeworkStub("Carbon", "A", "SpeechRecognition", "A", "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon"),
	{
		installName: "/System/Library/Frameworks/Cocoa.framework/Versions/A/Cocoa",
		reexports: []string{
			"/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit",
			"/System/Library/Frameworks/CoreData.framework/Versions/A/CoreData",
			"/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation",
		},
		source: `
__attribute__((visibility("default"))) const double CocoaVersionNumber = 24.0;
__attribute__((visibility("default"))) const unsigned char CocoaVersionString[] = "@(#)PROGRAM:Cocoa  PROJECT:Cocoa-24\n";
`,
	},
	{
		installName: "/System/Library/Frameworks/QuickLookUI.framework/Versions/A/QuickLookUI",
		reexports:   []string{"/System/Library/Frameworks/QuickLook.framework/Versions/A/QuickLook"},
	},
	subframeworkStub("Quartz", "A", "ImageKit", "A", "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore"),
	subframeworkStub("Quartz", "A", "PDFKit", "A", "/System/Library/Frameworks/PDFKit.framework/Versions/A/PDFKit"),
	subframeworkStub("Quartz", "A", "QuartzComposer", "A", "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore"),
	subframeworkStub("Quartz", "A", "QuartzFilters", "A", "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore"),
	subframeworkStub("Quartz", "A", "QuickLookUI", "A", "/System/Library/Frameworks/QuickLookUI.framework/Versions/A/QuickLookUI"),
	{
		installName: "/System/Library/Frameworks/Quartz.framework/Versions/A/Quartz",
		reexports: []string{
			"/System/Library/Frameworks/PDFKit.framework/Versions/A/PDFKit",
			"/System/Library/Frameworks/Quartz.framework/Versions/A/Frameworks/ImageKit.framework/Versions/A/ImageKit",
			"/System/Library/Frameworks/Quartz.framework/Versions/A/Frameworks/QuartzComposer.framework/Versions/A/QuartzComposer",
			"/System/Library/Frameworks/Quartz.framework/Versions/A/Frameworks/QuartzFilters.framework/Versions/A/QuartzFilters",
			"/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore",
			"/System/Library/Frameworks/QuickLookUI.framework/Versions/A/QuickLookUI",
		},
	},
	{
		installName: "/System/Library/Frameworks/SecurityFoundation.framework/Versions/A/SecurityFoundation",
		reexports:   []string{"/System/Library/Frameworks/Security.framework/Versions/A/Security"},
	},
	{
		installName: "/System/Library/Frameworks/SecurityInterface.framework/Versions/A/SecurityInterface",
		reexports:   []string{"/System/Library/Frameworks/SecurityFoundation.framework/Versions/A/SecurityFoundation"},
	},
	{
		installName: "/System/Library/Frameworks/CoreMIDIServer.framework/Versions/A/CoreMIDIServer",
		reexports:   []string{"/System/Library/Frameworks/CoreMIDI.framework/Versions/A/CoreMIDI"},
	},
	{
		installName: "/System/Library/Frameworks/IOBluetooth.framework/Versions/A/IOBluetooth",
		reexports:   []string{"/System/Library/Frameworks/CoreBluetooth.framework/Versions/A/CoreBluetooth"},
	},
	subframeworkStub("AVFoundation", "A", "AVFAudio", "A", "/System/Library/Frameworks/AVFAudio.framework/Versions/A/AVFAudio"),
}

func subframeworkStub(umbrella string, umbrellaVersion string, name string, version string, reexport string) umbrellaStub {
	return umbrellaStub{
		installName: "/System/Library/Frameworks/" + umbrella + ".framework/Versions/" + umbrellaVersion +
			"/Frameworks/" + name + ".framework/Versions/" + version + "/" + name,
		reexports: []string{reexport},
	}
}

func umbrellasPackage() pkg {
	return pkg{
		name: "umbrellas",
		build: func(b *builder, directory string, root string) error {
			for index, u := range umbrellaStubs {
				err := b.buildUmbrella(filepath.Join(directory, strconv.Itoa(index)), root, u)
				if err != nil {
					return E.Cause(err, u.installName)
				}
			}
			return nil
		},
		ship: []string{"System/Library/Frameworks/"},
	}
}

func (b *builder) earlierPackageHas(relative string) bool {
	relative = strings.TrimPrefix(relative, "/")
	roots, err := os.ReadDir(filepath.Join(b.work, "root"))
	if err != nil {
		return false
	}
	for _, entry := range roots {
		if !entry.IsDir() || entry.Name() == "umbrellas" {
			continue
		}
		if _, err := os.Lstat(filepath.Join(b.work, "root", entry.Name(), relative)); err == nil {
			return true
		}
	}
	return false
}

func (b *builder) ensureFrameworkLink(root string, relative string, target string) error {
	relative = strings.TrimPrefix(relative, "/")
	if b.earlierPackageHas(relative) {
		return nil
	}
	full := filepath.Join(root, relative)
	if _, err := os.Lstat(full); err == nil {
		return nil
	}
	err := os.MkdirAll(filepath.Dir(full), 0o755)
	if err != nil {
		return err
	}
	return os.Symlink(target, full)
}

func (b *builder) buildUmbrella(directory string, root string, u umbrellaStub) error {
	if b.earlierPackageHas(u.installName) {
		return b.linkParentSubframeworkDirectory(root, u.installName)
	}
	err := os.MkdirAll(directory, 0o755)
	if err != nil {
		return err
	}
	source := filepath.Join(directory, "stub.c")
	err = os.WriteFile(source, []byte(u.source), 0o644)
	if err != nil {
		return err
	}
	versions := []string{"-current_version", "1", "-compatibility_version", "1"}
	if content, readErr := os.ReadFile(sdkStub(b.sdk, u.installName)); readErr == nil {
		versions = tbdVersions(content)
	}
	link := []string{"-install_name", u.installName, "-not_for_dyld_shared_cache"}
	link = append(link, versions...)
	for index, target := range u.reexports {
		stub := filepath.Join(directory, "reexport"+strconv.Itoa(index)+".tbd")
		tbd := strings.Join([]string{
			"--- !tapi-tbd",
			"tbd-version: 4",
			"targets: [ arm64-macos ]",
			"install-name: '" + target + "'",
			"exports:",
			"  - targets: [ arm64-macos ]",
			"    symbols: [ ___swipterm_umbrella_reexport ]",
			"...",
			"",
		}, "\n")
		err = os.WriteFile(stub, []byte(tbd), 0o644)
		if err != nil {
			return err
		}
		link = append(link, "-reexport_library", stub)
	}
	output := filepath.Join(root, u.installName)
	err = os.MkdirAll(filepath.Dir(output), 0o755)
	if err != nil {
		return err
	}
	var linker []string
	for _, argument := range link {
		linker = append(linker, "-Wl,"+argument)
	}
	err = b.command(directory, nil, b.cc, slices.Concat(b.cflags, []string{
		"-std=c2x", "-dynamiclib", "-o", output,
	}, linker, []string{source})...)
	if err != nil {
		return err
	}
	err = b.command(directory, nil, "codesign", "-f", "-s", "-", output)
	if err != nil {
		return err
	}
	index := strings.LastIndex(u.installName, ".framework/Versions/")
	if index < 0 {
		return nil
	}
	framework := u.installName[:index+len(".framework")]
	version, _, _ := strings.Cut(strings.TrimPrefix(u.installName, framework+"/Versions/"), "/")
	leaf := path.Base(u.installName)
	err = b.ensureFrameworkLink(root, path.Join(framework, "Versions", "Current"), version)
	if err == nil {
		err = b.ensureFrameworkLink(root, path.Join(framework, leaf), path.Join("Versions", "Current", leaf))
	}
	if err != nil {
		return err
	}
	return b.linkParentSubframeworkDirectory(root, u.installName)
}

func (b *builder) linkParentSubframeworkDirectory(root string, installName string) error {
	first := strings.Index(installName, ".framework/Versions/")
	last := strings.LastIndex(installName, ".framework/Versions/")
	if first < 0 || first == last {
		return nil
	}
	parent := installName[:first+len(".framework")]
	rest := strings.TrimPrefix(installName, parent+"/Versions/")
	parentVersion, afterVersion, found := strings.Cut(rest, "/")
	if !found || !strings.HasPrefix(afterVersion, "Frameworks/") {
		return nil
	}
	err := b.ensureFrameworkLink(root, path.Join(parent, "Versions", "Current"), parentVersion)
	if err != nil {
		return err
	}
	return b.ensureFrameworkLink(root, path.Join(parent, "Frameworks"), path.Join("Versions", "Current", "Frameworks"))
}
