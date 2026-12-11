package main

import (
	"os"
	"os/exec"
	"path/filepath"

	"github.com/swipt-automation/SwiptermKit/internal/tool"

	E "github.com/sagernet/sing/common/exceptions"
)

// libxml2, libxslt and libexslt, built whole from upstream sources: every document, DTD, entity, inclusion, catalog,
// stylesheet and result they read or write is a file of the container, through the system calls of the guest, and
// their I/O callbacks and entity loaders are the process's own rather than the app's.

var (
	libxml2Source = archiveSource("libxml2-2.9.14", "https://download.gnome.org/sources/libxml2/2.9/libxml2-2.9.14.tar.xz",
		"60d74a257d1ccec0475e749cba2f21559e48139efba6ff28224357c7c798dfee")
	libxsltSource = archiveSource("libxslt-1.1.35", "https://download.gnome.org/sources/libxslt/1.1/libxslt-1.1.35.tar.xz",
		"8247f33e9a872c6ac859aa45018bc4c4d00b97e2feac9eebc10c93ce1f34dd79")
)

// xmlMemSize of libxml2 2.11, which macOS's libxml2 has and 2.9 lacks.
const xmlMemSize = `
size_t
xmlMemSize(void *ptr) {
    MEMHDR *p;

    if (ptr == NULL)
	return(0);

    p = CLIENT_2_HDR(ptr);
    if (p->mh_tag != MEMTAG)
        return(0);

    return(p->mh_size);
}

int
xmlMemUsed(void) {`

// Exports of macOS's libxslt that are Apple's own: a check of the release a program was linked for, and the release of
// result tree fragment lists, a structure of macOS 26 that no upstream release has.
var libxsltAbsent = []string{"_linkedOnOrAfterFall2023OSVersions", "_xsltReleaseRVTList"}

func (b *builder) buildXML(directory string, root string) error {
	err := edit(filepath.Join(directory, "xmlmemory.c"), "\nint\nxmlMemUsed(void) {", xmlMemSize)
	if err == nil {
		// The parser of DocBook SGML, which macOS's libxml2 has, builds with SAX1, not with trio.
		err = edit(filepath.Join(directory, "configure"), "if test \"${WITH_TRIO}\" = \"1\"; then\n  WITH_SAX1_SOURCES_TRUE=",
			"if test \"${WITH_SAX1}\" = \"1\"; then\n  WITH_SAX1_SOURCES_TRUE=")
	}
	if err == nil {
		err = edit(filepath.Join(directory, "include", "libxml", "xmlmemory.h"), "XMLPUBFUN int XMLCALL\n\txmlMemUsed",
			"XMLPUBFUN size_t XMLCALL\n\txmlMemSize\t(void *ptr);\nXMLPUBFUN int XMLCALL\n\txmlMemUsed")
	}
	if err == nil {
		err = b.buildAutotools(directory, root, nil, "--without-python", "--with-iconv", "--with-zlib", "--with-lzma",
			"--without-icu", "--with-legacy", "--with-docbook")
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
		err = b.buildAutotools(xslt, root, []string{"libxslt", "libexslt"}, "--without-python", "--without-crypto",
			"--with-libxml-src="+directory)
	}
	if err != nil {
		return err
	}
	for installName, absent := range map[string][]string{
		"/usr/lib/libxml2.2.dylib":  nil,
		"/usr/lib/libxslt.1.dylib":  libxsltAbsent,
		"/usr/lib/libexslt.0.dylib": nil,
	} {
		stub, err := os.ReadFile(sdkStub(b.sdk, installName))
		if err != nil {
			return err
		}
		err = checkCompleteExports(filepath.Join(root, installName), stub, absent)
		if err != nil {
			return E.Cause(err, installName)
		}
	}
	return nil
}

// buildAutotools configures the sources in `directory` and builds and installs `subdirectories` of them, or all.
func (b *builder) buildAutotools(directory string, root string, subdirectories []string, arguments ...string) error {
	err := b.configure(directory, append([]string{"--prefix=/usr", "--disable-static"}, arguments...)...)
	if err != nil {
		return err
	}
	if subdirectories == nil {
		subdirectories = []string{"."}
	}
	for _, subdirectory := range subdirectories {
		err = b.make(filepath.Join(directory, subdirectory))
		if err == nil {
			err = b.make(filepath.Join(directory, subdirectory), "install", "DESTDIR="+root)
		}
		if err != nil {
			return err
		}
	}
	return nil
}
