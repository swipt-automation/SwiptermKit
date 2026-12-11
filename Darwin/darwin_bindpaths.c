// Guest imports of host C libraries that open files by path: SQLite and libxml2. The host libraries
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

// MARK: - SQLite

#define SQLITE "/usr/lib/libsqlite3.dylib"

// In-memory and temporary databases have no file.
static const char *sqlite_name(const char *name, char host[PATH_MAX]) {
    if (name == nullptr || name[0] == '\0' || strcmp(name, ":memory:") == 0 || darwin_thread_current() == nullptr) {
        return name;
    }
    if (strncmp(name, "file:", 5) != 0) {
        return darwin_path_to_host(name, host) ? host : name;
    }
    const char *path = name + 5;
    if (strncmp(path, "//", 2) == 0) {
        path = strchr(path + 2, '/');
        if (path == nullptr) {
            return name;
        }
    }
    size_t length = strcspn(path, "?#");
    if (length == 0 || strncmp(path, ":memory:", 8) == 0) {
        return name;
    }
    char guest[DARWIN_PATH_MAX];
    char translated[PATH_MAX];
    snprintf(guest, sizeof(guest), "%.*s", (int)length, path);
    if (!darwin_path_to_host(guest, translated)) {
        return name;
    }
    snprintf(host, PATH_MAX, "file:%s%s", translated, path + length);
    return host;
}

static int sqlite_open(const char *name, void **database) {
    static int (*original)(const char *, void **);
    if (original == nullptr) {
        original = host_symbol(SQLITE, "sqlite3_open");
    }
    char host[PATH_MAX];
    return original(sqlite_name(name, host), database);
}
DARWIN_OVERRIDE(SQLITE, "_sqlite3_open", sqlite_open)

static int sqlite_open_v2(const char *name, void **database, int flags, const char *vfs) {
    static int (*original)(const char *, void **, int, const char *);
    if (original == nullptr) {
        original = host_symbol(SQLITE, "sqlite3_open_v2");
    }
    char host[PATH_MAX];
    return original(sqlite_name(name, host), database, flags, vfs);
}
DARWIN_OVERRIDE(SQLITE, "_sqlite3_open_v2", sqlite_open_v2)

// Guest names of databases, which live as long as the process.
typedef struct database_name {
    char *host;
    char *guest;
    struct database_name *next;
} database_name;

static database_name *database_names;
static pthread_mutex_t database_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *sqlite_db_filename(void *database, const char *schema) {
    static const char *(*original)(void *, const char *);
    if (original == nullptr) {
        original = host_symbol(SQLITE, "sqlite3_db_filename");
    }
    const char *host = original(database, schema);
    if (host == nullptr || host[0] != '/' || darwin_thread_current() == nullptr) {
        return host;
    }
    char guest[DARWIN_PATH_MAX];
    darwin_path_to_guest(host, guest);
    if (strcmp(guest, host) == 0) {
        return host;
    }
    pthread_mutex_lock(&database_lock);
    const char *found = nullptr;
    for (database_name *entry = database_names; entry != nullptr && found == nullptr; entry = entry->next) {
        if (strcmp(entry->host, host) == 0 && strcmp(entry->guest, guest) == 0) {
            found = entry->guest;
        }
    }
    if (found == nullptr) {
        database_name *entry = malloc(sizeof(*entry));
        entry->host = strdup(host);
        entry->guest = strdup(guest);
        entry->next = database_names;
        database_names = entry;
        found = entry->guest;
    }
    pthread_mutex_unlock(&database_lock);
    return found;
}
DARWIN_OVERRIDE(SQLITE, "_sqlite3_db_filename", sqlite_db_filename)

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
