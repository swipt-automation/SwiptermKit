package main

import (
	"bytes"
	"os"
	"os/exec"
	"path/filepath"
	"strings"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

var localeToolsSource = gitSource(
	"adv_cmds-locale-216.100.1",
	"https://github.com/apple-oss-distributions/adv_cmds.git",
	"adv_cmds-216.100.1",
	"mklocale", "colldef",
)

var localePackage = pkg{
	// iOS 15-17 libsystem_c accepts only RuneMagA LC_CTYPE and 1.1A LC_COLLATE; iOS 18+ supports both.
	name: "locale",
	source: gitSource(
		"freebsd-locale-10.4.0",
		"https://github.com/freebsd/freebsd-src.git",
		"release/10.4.0",
		"share/mklocale", "share/colldef", "share/timedef", "share/monetdef", "share/numericdef", "share/msgdef",
	),
	extra: []source{localeToolsSource},
	build: (*builder).buildLocale,
	ship:  []string{"usr/share/locale/"},
}

type localeCategory struct {
	directory string
	output    string
	compile   func(source string, output string) error
}

const (
	cLocaleMessages = "^[yY]\n^[nN]\nyes\nno\n"
	cLocaleNumeric  = ".\n\n\n"
	cLocaleMonetary = "\n\n\n\n\n\n\n-1\n-1\n-1\n-1\n-1\n-1\n-1\n-1\n"
	cLocaleTime     = "Jan\nFeb\nMar\nApr\nMay\nJun\nJul\nAug\nSep\nOct\nNov\nDec\n" +
		"January\nFebruary\nMarch\nApril\nMay\nJune\nJuly\nAugust\nSeptember\nOctober\nNovember\nDecember\n" +
		"Sun\nMon\nTue\nWed\nThu\nFri\nSat\n" +
		"Sunday\nMonday\nTuesday\nWednesday\nThursday\nFriday\nSaturday\n" +
		"%H:%M:%S\n%m/%d/%y\n%a %b %e %H:%M:%S %Y\nAM\nPM\n%a %b %e %H:%M:%S %Z %Y\n" +
		"January\nFebruary\nMarch\nApril\nMay\nJune\nJuly\nAugust\nSeptember\nOctober\nNovember\nDecember\n" +
		"md\n%I:%M:%S %p\n"
)

func (b *builder) buildLocale(directory string, root string) error {
	toolsOrigin, err := b.sourcePath(localeToolsSource)
	if err != nil {
		return err
	}
	toolsDir := filepath.Join(directory, "tools")
	err = tool.Run(exec.Command("cp", "-c", "-R", toolsOrigin, toolsDir))
	if err != nil {
		return err
	}
	mklocaleBin, err := b.buildLocaleTool(filepath.Join(toolsDir, "mklocale"), "yacc.y", "lex.l")
	if err != nil {
		return E.Cause(err, "build mklocale")
	}
	colldefBin, err := b.buildLocaleTool(filepath.Join(toolsDir, "colldef"), "parse.y", "scan.l", "-Ilocale")
	if err != nil {
		return E.Cause(err, "build colldef")
	}

	colldefShare := filepath.Join(directory, "share", "colldef")
	categories := []localeCategory{
		{
			directory: "mklocale",
			output:    "LC_CTYPE",
			compile: func(source string, output string) error {
				return b.command(directory, nil, mklocaleBin, "-o", output, source)
			},
		},
		{
			directory: "colldef",
			output:    "LC_COLLATE",
			compile: func(source string, output string) error {
				return b.command(directory, nil, colldefBin, "-I", colldefShare, "-o", output, source)
			},
		},
		{directory: "timedef", output: "LC_TIME", compile: writeStrippedLocale},
		{directory: "monetdef", output: "LC_MONETARY", compile: writeStrippedLocale},
		{directory: "numericdef", output: "LC_NUMERIC", compile: writeStrippedLocale},
		{directory: "msgdef", output: filepath.Join("LC_MESSAGES", "LC_MESSAGES"), compile: writeStrippedLocale},
	}

	localeRoot := filepath.Join(root, "usr", "share", "locale")
	for _, cat := range categories {
		catDir := filepath.Join(directory, "share", cat.directory)
		vars, err := parseLocaleMakefile(filepath.Join(catDir, "Makefile"))
		if err != nil {
			return E.Cause(err, "parse ", cat.directory)
		}
		for _, loc := range vars("LOCALES") {
			target := filepath.Join(localeRoot, loc, cat.output)
			err = os.MkdirAll(filepath.Dir(target), 0o755)
			if err == nil {
				err = cat.compile(filepath.Join(catDir, loc+".src"), target)
			}
			if err != nil {
				return E.Cause(err, cat.directory, " ", loc)
			}
		}
		encodings := vars("ENCODINGS")
		for _, enc1 := range encodings {
			for _, enc2 := range encodings {
				for _, pair := range vars(enc1 + "_" + enc2) {
					var srcLocale, dstLocale string
					if src, dst, hasColon := strings.Cut(pair, ":"); hasColon {
						if src == "" {
							srcLocale = enc1
						} else {
							srcLocale = src + "." + enc1
						}
						dstLocale = dst + "." + enc2
					} else {
						srcLocale = pair + "." + enc1
						dstLocale = pair + "." + enc2
					}
					err = linkLocaleCategory(localeRoot, srcLocale, dstLocale, cat.output)
					if err != nil {
						return err
					}
				}
			}
		}
	}

	err = writeCLocaleUTF8(localeRoot)
	if err != nil {
		return err
	}
	entries, err := os.ReadDir(localeRoot)
	if err != nil {
		return err
	}
	for _, entry := range entries {
		base, ok := strings.CutSuffix(entry.Name(), ".UTF-8")
		if !ok || base == "C" {
			continue
		}
		alias := filepath.Join(localeRoot, base)
		if _, statErr := os.Lstat(alias); os.IsNotExist(statErr) {
			err = os.Symlink(entry.Name(), alias)
			if err != nil {
				return err
			}
		}
	}
	return nil
}

func (b *builder) buildLocaleTool(dir string, yaccFile string, lexFile string, extraFlags ...string) (string, error) {
	output := filepath.Join(dir, filepath.Base(dir))
	err := b.command(dir, nil, "yacc", "-d", yaccFile)
	if err == nil {
		err = b.command(dir, nil, "lex", "-o", "lex.yy.c", lexFile)
	}
	if err == nil {
		args := append([]string{"-O2", "-Wno-error", "-D__FBSDID(id)=", "-I.", "-isystem", b.headers}, extraFlags...)
		args = append(args, "y.tab.c", "lex.yy.c", "-ll", "-o", output)
		err = b.command(dir, nil, b.cc, args...)
	}
	return output, err
}

func writeStrippedLocale(source string, output string) error {
	content, err := os.ReadFile(source)
	if err != nil {
		return err
	}
	var filtered bytes.Buffer
	for _, line := range bytes.SplitAfter(content, []byte{'\n'}) {
		if len(line) > 0 && line[0] != '#' {
			filtered.Write(line)
		}
	}
	return os.WriteFile(output, filtered.Bytes(), 0o644)
}

func linkLocaleCategory(localeRoot string, srcLocale string, dstLocale string, output string) error {
	destination := filepath.Join(localeRoot, dstLocale, output)
	err := os.MkdirAll(filepath.Dir(destination), 0o755)
	if err != nil {
		return err
	}
	prefix := "../"
	if strings.Contains(output, string(filepath.Separator)) {
		prefix = "../../"
	}
	os.Remove(destination)
	return os.Symlink(prefix+filepath.ToSlash(filepath.Join(srcLocale, output)), destination)
}

func writeCLocaleUTF8(localeRoot string) error {
	err := linkLocaleCategory(localeRoot, "UTF-8", "C.UTF-8", "LC_CTYPE")
	if err == nil {
		err = linkLocaleCategory(localeRoot, "la_LN.US-ASCII", "C.UTF-8", "LC_COLLATE")
	}
	if err != nil {
		return err
	}
	files := map[string]string{
		filepath.Join("LC_MESSAGES", "LC_MESSAGES"): cLocaleMessages,
		"LC_NUMERIC":  cLocaleNumeric,
		"LC_MONETARY": cLocaleMonetary,
		"LC_TIME":     cLocaleTime,
	}
	for rel, content := range files {
		target := filepath.Join(localeRoot, "C.UTF-8", rel)
		err = os.MkdirAll(filepath.Dir(target), 0o755)
		if err == nil {
			err = os.WriteFile(target, []byte(content), 0o644)
		}
		if err != nil {
			return err
		}
	}
	return nil
}

func parseLocaleMakefile(path string) (func(string) []string, error) {
	content, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	raw := make(map[string][]string)
	var joined strings.Builder
	for _, line := range strings.Split(string(content), "\n") {
		trimmed := strings.TrimSpace(line)
		if joined.Len() == 0 && (trimmed == "" || strings.HasPrefix(trimmed, "#")) {
			continue
		}
		if before, hasSlash := strings.CutSuffix(line, "\\"); hasSlash {
			joined.WriteString(before)
			joined.WriteByte(' ')
			continue
		}
		joined.WriteString(line)
		full := joined.String()
		joined.Reset()
		if strings.HasPrefix(full, "SYMLINKS=") || strings.HasPrefix(full, "beforeinstall:") || strings.HasPrefix(full, ".include") {
			break
		}
		if strings.HasPrefix(full, ".") || strings.HasPrefix(full, "\t") {
			continue
		}
		key, value, ok := strings.Cut(full, "=")
		if !ok {
			continue
		}
		raw[strings.TrimSpace(key)] = strings.Fields(value)
	}
	var expand func(name string) []string
	expand = func(name string) []string {
		var result []string
		for _, token := range raw[name] {
			if strings.HasPrefix(token, "${") && strings.HasSuffix(token, "}") {
				inner := token[2 : len(token)-1]
				if ref, mod, hasMod := strings.Cut(inner, ":C/^/"); hasMod && strings.HasSuffix(mod, "/") {
					prefix := strings.TrimSuffix(mod, "/")
					result = append(result, common.Map(expand(ref), func(item string) string { return prefix + item })...)
				} else if !strings.Contains(inner, ":") {
					result = append(result, expand(inner)...)
				}
			} else {
				result = append(result, token)
			}
		}
		return result
	}
	return expand, nil
}
