package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"regexp"

	"github.com/swipt-automation/SwiptermKit/internal/tool"

	E "github.com/sagernet/sing/common/exceptions"
)

// libxml2, libxslt and libexslt, built from Apple's sources of the releases whose headers the SDK has, with their
// lists of exports: their structures and exports are macOS's, and every document, DTD, entity, inclusion, catalog,
// stylesheet and result they read or write is a file of the container, through the system calls of the guest.

var (
	libxml2Source = appleSource("libxml2-39.10")
	libxsltSource = appleSource("libxslt-21.13")
	// The private headers the sources include: dyld's, for the checks of the release a program was linked for, and
	// ICU's, whose converters libxml2 uses and the host's libicucore has.
	dyldSource = gitSource("dyld-1378", "https://github.com/apple-oss-distributions/dyld.git", "dyld-1378",
		"include/mach-o/dyld_priv.h")
	icuSource = gitSource("ICU-76142.5.1.200", "https://github.com/apple-oss-distributions/ICU.git", "ICU-76142.5.1.200",
		"icu/icu4c/source/common/unicode")
)

// The releases that dyld's private header of Apple's SDK defines and its published one lacks, as macOS releases: the
// checks of the sources that use them name the releases in their own names.
const dyldReleases = `#define DYLD_MACOSX_VERSION_10_9 0x000A0900
#define dyld_fall_2022_os_versions ((dyld_build_version_t){PLATFORM_MACOS, 0x000D0000})
#define dyld_fall_2023_os_versions ((dyld_build_version_t){PLATFORM_MACOS, 0x000E0000})
#define dyld_2024_SU_E_os_versions ((dyld_build_version_t){PLATFORM_MACOS, 0x000F0400})
`

// The conditions of the headers on the release a build requires, which macOS's own build of its release meets: the
// libraries have every field and function the headers know of, and decide by the release a program was linked for
// how to behave.
var releaseCondition = regexp.MustCompile(`defined\(__MAC_OS_X_VERSION_MIN_REQUIRED\) && __MAC_OS_X_VERSION_MIN_REQUIRED >= \d+`)

// Availability for bridgeOS, which only the internal SDK knows.
var bridgeAvailability = regexp.MustCompile(`, bridgeos\([0-9.]+\)`)

func meetReleaseConditions(files ...string) error {
	for _, file := range files {
		content, err := os.ReadFile(file)
		if err != nil {
			return err
		}
		if !releaseCondition.Match(content) {
			return E.New("no conditions on the release in ", file)
		}
		err = os.WriteFile(file, releaseCondition.ReplaceAll(content, []byte("defined(__MAC_OS_X_VERSION_MIN_REQUIRED)")), 0o644)
		if err != nil {
			return err
		}
	}
	return nil
}

func (b *builder) buildXML(directory string, root string) error {
	include := filepath.Join(filepath.Dir(directory), "libxml2-include")
	err := os.RemoveAll(include)
	if err == nil {
		err = os.MkdirAll(filepath.Join(include, "mach-o"), 0o755)
	}
	if err != nil {
		return err
	}
	dyld, err := b.sourcePath(dyldSource)
	if err != nil {
		return err
	}
	header, err := os.ReadFile(filepath.Join(dyld, "include", "mach-o", "dyld_priv.h"))
	if err != nil {
		return err
	}
	err = os.WriteFile(filepath.Join(include, "mach-o", "dyld_priv.h"), bridgeAvailability.ReplaceAll(header, nil), 0o644)
	if err != nil {
		return err
	}
	icu, err := b.sourcePath(icuSource)
	if err != nil {
		return err
	}
	err = tool.Run(exec.Command("cp", "-R", filepath.Join(icu, "icu", "icu4c", "source", "common", "unicode"), include))
	if err != nil {
		return err
	}
	releases := filepath.Join(include, "dyld_releases.h")
	err = os.WriteFile(releases, []byte(dyldReleases), 0o644)
	if err != nil {
		return err
	}
	settings := []string{
		"SYSTEM_HEADER_SEARCH_PATHS=$(inherited) " + include,
		"OTHER_CFLAGS=$(inherited) -include " + releases,
	}
	err = meetReleaseConditions(
		filepath.Join(directory, "libxml2", "xmlversionInternal.h"),
		filepath.Join(directory, "libxml2", "include", "libxml", "tree.h"),
		filepath.Join(directory, "Pregenerated Files", "include", "libxml", "xmlversion.h"),
	)
	if err == nil {
		err = b.xcode(directory, root, "libxml2", []string{"libxml2"}, settings...)
	}
	if err != nil {
		return err
	}
	source, err := b.sourcePath(libxsltSource)
	if err != nil {
		return err
	}
	xslt := filepath.Join(filepath.Dir(directory), "libxslt")
	err = os.RemoveAll(xslt)
	if err == nil {
		err = tool.Run(exec.Command("cp", "-c", "-R", source, xslt))
	}
	if err == nil {
		err = meetReleaseConditions(
			filepath.Join(xslt, "libxslt", "libxslt", "xsltutilsInternal.h"),
			filepath.Join(xslt, "Pregenerated Files", "include", "libxslt", "xsltconfig.h"),
		)
	}
	if err == nil {
		// The headers of the libxml2 just built, whose conditions are met.
		err = b.xcode(xslt, root, "libxslt", []string{"libxslt", "libexslt"},
			append(settings, "LIBXML2_HEADER_PATH="+filepath.Join(root, "usr", "include"))...)
	}
	if err != nil {
		return err
	}
	for _, installName := range []string{"/usr/lib/libxml2.2.dylib", "/usr/lib/libxslt.1.dylib", "/usr/lib/libexslt.0.dylib"} {
		stub, err := os.ReadFile(sdkStub(b.sdk, installName))
		if err != nil {
			return err
		}
		err = checkExports(filepath.Join(root, installName), stub, nil)
		if err != nil {
			return E.Cause(err, installName)
		}
	}
	return nil
}
