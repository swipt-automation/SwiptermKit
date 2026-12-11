// Guest imports of host C libraries that open files by path: libxml2 and libxslt. The host libraries
// open host paths, so these entries translate the guest paths they take and the host paths they return.
#include "darwin_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void *host_symbol(const char *library, const char *name) {
    void *handle = dlopen(library, RTLD_LAZY | RTLD_LOCAL);
    void *symbol = handle == nullptr ? nullptr : dlsym(handle, name);
    return symbol != nullptr ? symbol : dlsym(RTLD_DEFAULT, name);
}

// A host path for the guest file name `name`; names with a scheme other than file: stay as they are.
static const char *host_name(const char *name, char host[PATH_MAX]) {
    if (name == nullptr || darwin_thread_current() == nullptr) {
        return name;
    }
    const char *path = name;
    if (strncmp(name, "file://", 7) == 0) {
        path = name + 7;
        if (strncmp(path, "localhost/", 10) == 0) {
            path += 9;
        }
    } else if (strstr(name, "://") != nullptr) {
        return name;
    }
    return darwin_path_to_host(path, host) ? host : name;
}

typedef uintptr_t (*forward8)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

// An entry of `library` whose argument `index` is a file name and whose other arguments are integers or pointers.
#define PATH_ENTRY(library, symbol, index)                                                                             \
    static uintptr_t path_entry_##symbol(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4,        \
                                         uintptr_t a5, uintptr_t a6, uintptr_t a7) {                                  \
        static forward8 original;                                                                                      \
        if (original == nullptr) {                                                                                     \
            original = (forward8)host_symbol(library, #symbol);                                                       \
        }                                                                                                              \
        uintptr_t arguments[8] = {a0, a1, a2, a3, a4, a5, a6, a7};                                                     \
        char host[PATH_MAX];                                                                                           \
        arguments[index] = (uintptr_t)host_name((const char *)arguments[index], host);                                \
        return original(arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5],            \
                        arguments[6], arguments[7]);                                                                   \
    }                                                                                                                  \
    DARWIN_OVERRIDE(library, "_" #symbol, path_entry_##symbol)

// MARK: - libxml2

#define LIBXML2 "/usr/lib/libxml2.2.dylib"

PATH_ENTRY(LIBXML2, xmlReadFile, 0)
PATH_ENTRY(LIBXML2, xmlParseFile, 0)
PATH_ENTRY(LIBXML2, xmlRecoverFile, 0)
PATH_ENTRY(LIBXML2, xmlCtxtReadFile, 1)
PATH_ENTRY(LIBXML2, xmlCreateFileParserCtxt, 0)
PATH_ENTRY(LIBXML2, xmlCreateURLParserCtxt, 0)
PATH_ENTRY(LIBXML2, xmlReaderForFile, 0)
PATH_ENTRY(LIBXML2, xmlNewTextReaderFilename, 0)
PATH_ENTRY(LIBXML2, xmlReaderNewFile, 1)
PATH_ENTRY(LIBXML2, xmlSaveFile, 0)
PATH_ENTRY(LIBXML2, xmlSaveFileEnc, 0)
PATH_ENTRY(LIBXML2, xmlSaveFormatFile, 0)
PATH_ENTRY(LIBXML2, xmlSaveFormatFileEnc, 0)
PATH_ENTRY(LIBXML2, xmlSaveToFilename, 0)
PATH_ENTRY(LIBXML2, xmlNewTextWriterFilename, 0)
PATH_ENTRY(LIBXML2, xmlParserInputBufferCreateFilename, 0)
PATH_ENTRY(LIBXML2, xmlOutputBufferCreateFilename, 0)
PATH_ENTRY(LIBXML2, xmlSchemaNewParserCtxt, 0)
PATH_ENTRY(LIBXML2, xmlSchemaValidateFile, 1)
PATH_ENTRY(LIBXML2, xmlSchemaValidateSetFilename, 1)
PATH_ENTRY(LIBXML2, xmlRelaxNGNewParserCtxt, 0)
PATH_ENTRY(LIBXML2, htmlReadFile, 0)
PATH_ENTRY(LIBXML2, htmlParseFile, 0)
PATH_ENTRY(LIBXML2, htmlCtxtReadFile, 1)
#define LIBXSLT "/usr/lib/libxslt.1.dylib"

PATH_ENTRY(LIBXSLT, xsltParseStylesheetFile, 0)
