package main

import _ "embed"

//go:embed source/xcselect.c
var xcselectSource []byte

//go:embed source/sandbox-exec.c
var sandboxExecSource []byte

//go:embed source/chsh.c
var chshSource []byte

//go:embed source/sw_vers.c
var swVersSource []byte

// The commands of /usr/bin that, as on macOS, run the tool of the same name from the selected developer directory;
// /usr/bin/xcrun and /usr/bin/xcode-select are the same program.
var developerTools = []string{
	"DeRez", "GetFileInfo", "ResMerger", "Rez", "SetFile", "SplitForks", "actool", "agvtool", "ar", "as", "asa",
	"atos", "bison", "bm4", "c++", "c++filt", "c89", "c99", "cc", "clang", "clang++", "clangd", "cmpdylib",
	"codesign_allocate", "cpp", "ctags", "ctf_insert", "desdp", "devicectl", "dsymutil", "dwarfdump",
	"dyld_info", "filtercalltree", "flex", "flex++", "g++", "gatherheaderdoc", "gcc", "gcov", "genstrings",
	"git", "git-receive-pack", "git-shell", "git-upload-archive", "git-upload-pack", "gm4", "gnumake", "gperf",
	"hdxml2manxml", "headerdoc2html", "heap", "ibtool", "ictool", "indent", "install_name_tool", "kmutil", "ld",
	"leaks", "lex", "libtool", "lipo", "lldb", "llvm-g++", "llvm-gcc", "lorder", "m4", "make", "malloc_history",
	"mig", "nm", "nmedit", "objdump", "opendiff", "otool", "pagestuff", "pip3", "python3", "ranlib",
	"resolveLinks", "rpcgen", "sample", "sdef", "sdp", "segedit", "size", "sourcekit-lsp", "stapler",
	"stringdups", "strings", "strip", "swift", "swiftc", "symbols", "unifdef", "unifdefall", "vmmap", "vtool",
	"xcdebug", "xcodebuild", "xcscontrol", "xcsdiagnose", "xctrace", "xed", "xml2man", "yacc",
}
