package main

import (
	"bufio"
	"bytes"
	_ "embed"
	"os"
	"path"
	"path/filepath"
	"slices"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
)

// The Darwin and System overlays of the Swift SDK, built whole from upstream sources: the host's would make their
// system calls with guest paths and descriptors in the host's namespace.

var swiftSource = gitSource("swift-5.9-RELEASE", "https://github.com/apple/swift.git", "swift-5.9-RELEASE",
	"stdlib/public/Platform", "utils/gyb.py", "utils/availability-macros.def")

var swiftSystemSource = gitSource("swift-system-1.9.1", "https://github.com/apple/swift-system.git", "1.9.1")

// Exports of the macOS libraries that are Apple's own, in no upstream release: audit tokens and EOPNOTSUPP of
// POSIXErrorCode for the Darwin overlay, and the markers of the libraries that macOS splits it into, which guests
// reference weakly.
var (
	swiftDarwinAbsent = []string{
		"_$s6Darwin14POSIXErrorCodeO10EOPNOTSUPPACvgZ", "_$s6Darwin14POSIXErrorCodeO10EOPNOTSUPPACvpZMV",
		"__swift_FORCE_LOAD_$_swift_Builtin_float", "__swift_FORCE_LOAD_$_swift_DarwinFoundation1",
		"__swift_FORCE_LOAD_$_swift_DarwinFoundation2", "__swift_FORCE_LOAD_$_swift_DarwinFoundation3",
		"_$s6Darwin24KERNEL_AUDIT_TOKEN_VALUEs6UInt32V_A7Dtvg", "_$s6Darwin25INVALID_AUDIT_TOKEN_VALUEs6UInt32V_A7Dtvg",
		"_$sSo13audit_token_ta6DarwinE2eeoiySbAB_ABtFZ", "_$sSo13audit_token_ta6DarwinE4fromABs7Decoder_p_tKcfC",
		"_$sSo13audit_token_ta6DarwinE4hash4intoys6HasherVz_tF", "_$sSo13audit_token_ta6DarwinE6encode2toys7Encoder_p_tKF",
		"_$sSo13audit_token_ta6DarwinE9hashValueSivg", "_$sSo13audit_token_ta6DarwinE9hashValueSivpMV",
		"_$sSo13audit_token_taSE6DarwinMc", "_$sSo13audit_token_taSH6DarwinMc", "_$sSo13audit_token_taSQ6DarwinMc",
		"_$sSo13audit_token_taSe6DarwinMc",
	}
	swiftSystemAbsent = []string{
		"_$s6System13MachPortRightTL", "_$s6System18SensitiveRawBufferV16insecureReadByteys5UInt8VSiF",
		"_$s6System18SensitiveRawBufferV17withInsecureBytesyxxs0C4SpanVq_YKXEq_YKs5ErrorR_Ri_zr0_lF",
		"_$s6System18SensitiveRawBufferV24withInsecureMutableBytesyxxs0gC4SpanVzq_YKXEq_YKs5ErrorR_Ri_zr0_lF",
		"_$s6System18SensitiveRawBufferV4_ptrSwvg", "_$s6System18SensitiveRawBufferV5cloneACyF",
		"_$s6System18SensitiveRawBufferV8copyFromACx_tcSlRzs5UInt8V7ElementRtzlufC",
		"_$s6System18SensitiveRawBufferV9byteCountACSi_tcfC", "_$s6System18SensitiveRawBufferV9byteCountSivg",
		"_$s6System18SensitiveRawBufferV9writeByte_5valueySi_s5UInt8VtF", "_$s6System18SensitiveRawBufferVMa",
		"_$s6System18SensitiveRawBufferVMn", "_$s6System18SensitiveRawBufferVN", "_$s6System18SensitiveRawBufferVfD",
	}
)

// Entries of the Darwin System ABI whose upstream declarations no longer throw.
//
//go:embed source/overlays/SystemCompat.swift
var swiftSystemCompat []byte

// The availability of System releases in the Darwin ABI, as swift-system's Package.swift declares it.
var swiftSystemAvailability = []string{
	"0.0.1:macOS 11.0, iOS 14.0, watchOS 7.0, tvOS 14.0",
	"0.0.2:macOS 12.0, iOS 15.0, watchOS 8.0, tvOS 15.0",
	"0.0.3:macOS 12.3, iOS 15.4, watchOS 8.5, tvOS 15.4",
	"1.1.0:macOS 12.3, iOS 15.4, watchOS 8.5, tvOS 15.4",
	"1.1.1:macOS 14.4, iOS 17.4, watchOS 10.4, tvOS 17.4",
	"1.2.0:macOS 14.4, iOS 17.4, watchOS 10.4, tvOS 17.4",
	"1.2.1:macOS 14.4, iOS 17.4, watchOS 10.4, tvOS 17.4",
	"1.3.0:macOS 14.4, iOS 17.4, watchOS 10.4, tvOS 17.4",
	"1.3.1:macOS 14.4, iOS 17.4, watchOS 10.4, tvOS 17.4, visionOS 1.0",
	"1.3.2:macOS 14.4, iOS 17.4, watchOS 10.4, tvOS 17.4, visionOS 1.0",
	"1.4.0:macOS 14.4, iOS 17.4, watchOS 10.4, tvOS 17.4, visionOS 1.0",
	"1.7.0:macOS 27.0, iOS 27.0, watchOS 27.0, tvOS 27.0, visionOS 27.0",
	"1.9.0:macOS 9999, iOS 9999, watchOS 9999, tvOS 9999, visionOS 9999",
	"199:macOS 9999, iOS 9999, watchOS 9999, tvOS 9999, visionOS 9999",
}

func (b *builder) buildSwiftDarwin(directory string, root string) error {
	platform := filepath.Join(directory, "stdlib", "public", "Platform")
	sources := []string{"Platform.swift", "TiocConstants.swift", "POSIXError.swift", "MachError.swift"}
	for _, template := range []string{"Darwin", "tgmath"} {
		err := b.command(directory, nil, "python3", filepath.Join(directory, "utils", "gyb.py"), "--line-directive", "",
			"-o", filepath.Join(platform, template+".swift"), filepath.Join(platform, template+".swift.gyb"))
		if err != nil {
			return err
		}
		sources = append(sources, template+".swift")
	}
	macros, err := os.ReadFile(filepath.Join(directory, "utils", "availability-macros.def"))
	if err != nil {
		return err
	}
	var arguments []string
	scanner := bufio.NewScanner(bytes.NewReader(macros))
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		if line != "" && !strings.HasPrefix(line, "#") {
			arguments = append(arguments, "-Xfrontend", "-define-availability", "-Xfrontend", line)
		}
	}
	// The SDK splits the Darwin overlay into libraries that older hosts lack; this library is all of them.
	for _, library := range []string{"swift_Builtin_float", "swift_DarwinFoundation1", "swift_DarwinFoundation2", "swift_DarwinFoundation3"} {
		arguments = append(arguments, "-Xfrontend", "-disable-autolink-library", "-Xfrontend", library)
	}
	arguments = append(arguments, "-Xfrontend", "-disable-force-load-symbols",
		"-module-name", "Darwin", "-module-link-name", "swiftDarwin", "-Xfrontend", "-autolink-force-load",
		"-enable-library-evolution", "-Xfrontend", "-disable-objc-attr-requires-foundation-module",
		"-D", "SWIFT_ENABLE_REFLECTION", "-D", "SWIFT_STDLIB_HAS_ENVIRON", "-Xcc", "-DSWIFT_STDLIB_HAS_ENVIRON")
	return b.buildOverlay(platform, root, "/usr/lib/swift/libswiftDarwin.dylib", swiftDarwinAbsent, arguments, sources)
}

func (b *builder) buildSwiftSystem(directory string, root string) error {
	system := filepath.Join(directory, "Sources", "System")
	var sources []string
	for _, pattern := range []string{"*.swift", "FilePath/*.swift", "FileSystem/*.swift", "Internals/*.swift"} {
		matches, err := filepath.Glob(filepath.Join(system, pattern))
		if err != nil {
			return err
		}
		sources = append(sources, matches...)
	}
	compat := filepath.Join(system, "Compat.swift")
	err := os.WriteFile(compat, swiftSystemCompat, 0o644)
	if err != nil {
		return err
	}
	sources = append(sources, compat)
	include := filepath.Join(directory, "Sources", "CSystem", "include")
	shims := filepath.Join(directory, "Sources", "CSystem", "shims.o")
	err = b.command(directory, nil, b.cc, slices.Concat(b.cflags, []string{
		"-fvisibility=hidden", "-I", include, "-c", filepath.Join(directory, "Sources", "CSystem", "shims.c"), "-o", shims,
	})...)
	if err != nil {
		return err
	}
	sources = append(sources, shims)
	arguments := []string{
		"-module-name", "System", "-module-link-name", "swiftSystem", "-Xfrontend", "-autolink-force-load",
		"-swift-version", "6", "-enable-library-evolution",
		"-D", "SYSTEM_PACKAGE_DARWIN", "-D", "SYSTEM_ABI_STABLE", "-enable-experimental-feature", "Lifetimes",
		"-I", include,
	}
	for _, availability := range swiftSystemAvailability {
		arguments = append(arguments, "-enable-experimental-feature", "AvailabilityMacro=System "+availability)
	}
	return b.buildOverlay(system, root, "/usr/lib/swift/libswiftSystem.dylib", swiftSystemAbsent, arguments, sources)
}

func (b *builder) buildOverlay(directory string, root string, installName string, absent []string, arguments []string, sources []string) error {
	output := filepath.Join(root, installName)
	err := os.MkdirAll(filepath.Dir(output), 0o755)
	if err != nil {
		return err
	}
	stub, err := os.ReadFile(sdkStub(b.sdk, installName))
	if err != nil {
		return err
	}
	known, err := b.macosExports(installName)
	if err != nil {
		return err
	}
	exports := filepath.Join(directory, path.Base(installName)+".exp")
	err = exportList(known, absent, exports)
	if err != nil {
		return err
	}
	linker := linkerArguments(slices.Concat([]string{"-install_name", installName, "-exported_symbols_list", exports},
		tbdVersions(stub))...)
	err = b.swiftc(directory, slices.Concat(arguments, linker, []string{"-o", output}, sources)...)
	if err != nil {
		return err
	}
	err = checkExports(output, known, absent)
	if err != nil {
		return E.Cause(err, installName)
	}
	return b.command(directory, nil, "codesign", "-f", "-s", "-", output)
}
