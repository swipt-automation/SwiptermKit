package main

import (
	"bufio"
	"bytes"
	"fmt"
	"io/fs"
	"maps"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
)

const classSymbol = "_OBJC_CLASS_$_"

type classProviders map[string][]string

func (providers classProviders) add(library string, exports map[string]bool) {
	for symbol := range exports {
		if strings.HasPrefix(symbol, classSymbol) {
			providers[symbol] = append(providers[symbol], library)
		}
	}
}

func sdkClassExports(sdk string) (map[string]map[string]bool, error) {
	directory, err := filepath.EvalSymlinks(sdk)
	if err != nil {
		return nil, err
	}
	libraries := make(map[string]map[string]bool)
	dependencies := make(map[string][]string)
	err = filepath.WalkDir(directory, func(path string, entry fs.DirEntry, err error) error {
		if err != nil || entry.Type()&fs.ModeSymlink != 0 || !strings.HasSuffix(path, ".tbd") {
			return err
		}
		data, err := os.ReadFile(path)
		if err != nil {
			return err
		}
		for stub := range bytes.SplitSeq(data, []byte("\n--- !tapi-tbd")) {
			name := tbdInstallName.FindSubmatch(stub)
			if name == nil {
				continue
			}
			exports, deps := tbdExports(stub, platformHost)
			library := hostInstallName(string(name[1]))
			if libraries[library] == nil {
				libraries[library] = make(map[string]bool)
			}
			for name := range exports {
				if strings.HasPrefix(name, classSymbol) {
					libraries[library][name] = true
				}
			}
			dependencies[library] = append(dependencies[library], deps...)
		}
		return nil
	})
	mergeClassExports(libraries, dependencies)
	return libraries, err
}

// Include transitive umbrella imports. dyld_info -exports alone only lists direct exports and individual aliases.
func macOSClassExports(classes classHierarchy) (map[string]map[string]bool, error) {
	known := make(map[string]bool, len(classes))
	for _, c := range classes {
		known[classSymbol+c.name] = true
	}
	exports := make(map[string]map[string]bool)
	reexports := make(map[string][]string)
	command := exec.Command("xcrun", "dyld_info", "-linked_dylibs", "-exports", "-all_dyld_cache")
	command.Stderr = os.Stderr
	output, err := command.StdoutPipe()
	if err != nil {
		return nil, err
	}
	if err = command.Start(); err != nil {
		return nil, err
	}
	scanner := bufio.NewScanner(output)
	scanner.Buffer(make([]byte, 64*1024), 1024*1024)
	var library string
	for scanner.Scan() {
		line := scanner.Bytes()
		if len(line) > 0 && line[0] == '/' {
			path, _, _ := bytes.Cut(line, []byte(" ["))
			library = string(path)
			if strings.HasPrefix(library, "/System/iOSSupport/") {
				library = ""
			}
			continue
		}
		if library == "" {
			continue
		}
		line = bytes.TrimSpace(line)
		if bytes.HasPrefix(line, []byte("re-export ")) {
			reexports[library] = append(reexports[library], strings.TrimSpace(string(line[len("re-export "):])))
		} else if bytes.Contains(line, []byte(classSymbol)) {
			fields := bytes.Fields(line)
			if len(fields) >= 2 && known[string(fields[1])] {
				if exports[library] == nil {
					exports[library] = make(map[string]bool)
				}
				exports[library][string(fields[1])] = true
			}
		}
	}
	output.Close()
	err = command.Wait()
	if scanner.Err() != nil {
		return nil, scanner.Err()
	}
	if err != nil {
		return nil, err
	}
	mergeClassExports(exports, reexports)
	return exports, nil
}

func mergeClassExports(exports map[string]map[string]bool, reexports map[string][]string) {
	var merge func(string)
	merge = func(library string) {
		children := reexports[library]
		delete(reexports, library)
		for _, child := range children {
			merge(child)
			if exports[library] == nil {
				exports[library] = make(map[string]bool)
			}
			maps.Copy(exports[library], exports[child])
		}
	}
	for library := range reexports {
		merge(library)
	}
}

func (s system) reportClassCollisions(classes classHierarchy) error {
	native, err := macOSClassExports(classes)
	if err != nil {
		return err
	}
	libraries, err := sdkClassExports(s.hostSDK)
	if err != nil {
		return err
	}
	// Private frameworks can be embedded as documents of an SDK umbrella instead of having
	// their own stub. Resolve the guest graph against both complete sets of known class exports.
	s.images = make(map[string]*image)
	sdk, oldest := make(classProviders), make(classProviders)
	for library, exports := range libraries {
		sdk.add(library, exports)
		maps.Copy(exports, s.runner[library])
		s.images["@host"+library] = &image{exports: exports, oldest: s.oldest[library]}
	}
	for library, exports := range s.oldest {
		oldest.add(library, exports)
		if s.images["@host"+library] == nil {
			s.images["@host"+library] = &image{oldest: exports}
		}
	}
	var rows []string
	for library, exports := range native {
		if len(exports) == 0 {
			continue
		}
		resolved, err := s.image(library)
		if err != nil {
			return err
		}
		var current, first map[string]bool
		if resolved != nil {
			current, first = resolved.exports, resolved.oldest
		}
		if first == nil {
			first = s.oldest[hostInstallName(library)]
		}
		for symbol := range exports {
			report := func(version string, providers []string) {
				if len(providers) == 0 {
					return
				}
				slices.Sort(providers)
				rows = append(rows, strings.Join([]string{version, strings.TrimPrefix(symbol, classSymbol), library, strings.Join(slices.Compact(providers), ",")}, "\t"))
			}
			if !current[symbol] {
				report("SDK", sdk[symbol])
			}
			if !first[symbol] {
				report("iOS 15", oldest[symbol])
			}
		}
	}
	slices.Sort(rows)
	const path = "build/darwin-system.class-collisions.tsv"
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		return err
	}
	var report strings.Builder
	report.WriteString("host\tclass\tmacOS library\thost exports\n")
	for _, row := range rows {
		report.WriteString(row + "\n")
	}
	if err := os.WriteFile(path, []byte(report.String()), 0644); err != nil {
		return err
	}
	fmt.Fprintf(os.Stderr, "unresolved macOS class imports with names exported by iOS: %d (%s)\n", len(rows), path)
	return nil
}
