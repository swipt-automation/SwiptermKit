// Guest imports of host C and C++ libraries that open files by path: SQLite, libxml2 and libc++. The host libraries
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

// MARK: - libc++ strings

#define LIBCXX "/usr/lib/libc++.1.dylib"

// std::string and std::filesystem::path, whose layout is the one the host libc++ was built with.
typedef struct {
    uint8_t bytes[24];
} cxx_string;

typedef enum {
    LAYOUT_UNKNOWN,
    // Short strings keep their size shifted left by one in the first byte, which has bit 0 clear.
    LAYOUT_STANDARD,
    // Short strings keep their size in the last byte, whose top bit marks long strings.
    LAYOUT_ALTERNATE,
} cxx_layout;

static cxx_layout layout;
static void (*string_assign)(cxx_string *, const char *, size_t);
static void (*string_destroy)(cxx_string *);

static void cxx_detect(void) {
    string_assign = host_symbol(LIBCXX, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEPKcm");
    string_destroy = host_symbol(LIBCXX, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED1Ev");
    if (string_destroy == nullptr) {
        string_destroy = host_symbol(LIBCXX, "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED2Ev");
    }
    if (string_assign == nullptr || string_destroy == nullptr) {
        return;
    }
    cxx_string probe = {0};
    string_assign(&probe, "abc", 3);
    if (probe.bytes[0] == 6 && memcmp(probe.bytes + 1, "abc", 3) == 0) {
        layout = LAYOUT_STANDARD;
    } else if (memcmp(probe.bytes, "abc", 3) == 0 && probe.bytes[23] == 3) {
        layout = LAYOUT_ALTERNATE;
    }
    string_destroy(&probe);
}

static bool cxx_init(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, cxx_detect);
    return layout != LAYOUT_UNKNOWN;
}

static void cxx_view(const cxx_string *string, const char **data, size_t *size) {
    uint64_t words[3];
    memcpy(words, string->bytes, sizeof(words));
    if (layout == LAYOUT_STANDARD) {
        if ((string->bytes[0] & 1) != 0) {
            *data = (const char *)(uintptr_t)words[2];
            *size = (size_t)words[1];
        } else {
            *data = (const char *)string->bytes + 1;
            *size = string->bytes[0] >> 1;
        }
    } else {
        if ((string->bytes[23] & 0x80) != 0) {
            *data = (const char *)(uintptr_t)words[0];
            *size = (size_t)words[1];
        } else {
            *data = (const char *)string->bytes;
            *size = string->bytes[23];
        }
    }
}

// Translates the guest path held by `string` into `out`, a new string the caller destroys. Returns false when the
// string stays as it is.
static bool cxx_host(const cxx_string *string, cxx_string *out) {
    if (darwin_thread_current() == nullptr || !cxx_init()) {
        return false;
    }
    const char *data;
    size_t size;
    cxx_view(string, &data, &size);
    char guest[DARWIN_PATH_MAX];
    char host[PATH_MAX];
    if (size == 0 || size >= sizeof(guest)) {
        return false;
    }
    memcpy(guest, data, size);
    guest[size] = '\0';
    if (!darwin_path_to_host(guest, host) || strcmp(guest, host) == 0) {
        return false;
    }
    *out = (cxx_string){0};
    string_assign(out, host, strlen(host));
    return true;
}

// Replaces the host path held by `string` with its guest path.
static void cxx_guest(cxx_string *string) {
    if (darwin_thread_current() == nullptr || !cxx_init()) {
        return;
    }
    const char *data;
    size_t size;
    cxx_view(string, &data, &size);
    char host[PATH_MAX];
    char guest[DARWIN_PATH_MAX];
    if (size == 0 || size >= sizeof(host)) {
        return;
    }
    memcpy(host, data, size);
    host[size] = '\0';
    darwin_path_to_guest(host, guest);
    if (strcmp(guest, host) != 0) {
        string_assign(string, guest, strlen(guest));
    }
}

// MARK: - libc++ streams

PATH_ENTRY(LIBCXX, _ZNSt3__113basic_filebufIcNS_11char_traitsIcEEE4openEPKcj, 1)
PATH_ENTRY(LIBCXX, _ZNSt3__114basic_ifstreamIcNS_11char_traitsIcEEE4openEPKcj, 1)
PATH_ENTRY(LIBCXX, _ZNSt3__114basic_ofstreamIcNS_11char_traitsIcEEE4openEPKcj, 1)
PATH_ENTRY(LIBCXX, _ZNSt3__113basic_fstreamIcNS_11char_traitsIcEEE4openEPKcj, 1)

static void ofstream_open_string(void *stream, const cxx_string *path, unsigned mode) {
    static void (*original)(void *, const cxx_string *, unsigned);
    if (original == nullptr) {
        original = host_symbol(
            LIBCXX, "_ZNSt3__114basic_ofstreamIcNS_11char_traitsIcEEE4openERKNS_12basic_stringIcS2_NS_9allocatorIcEEEEj");
    }
    cxx_string host;
    bool translated = cxx_host(path, &host);
    original(stream, translated ? &host : path, mode);
    if (translated) {
        string_destroy(&host);
    }
}
DARWIN_OVERRIDE(LIBCXX, "__ZNSt3__114basic_ofstreamIcNS_11char_traitsIcEEE4openERKNS_12basic_stringIcS2_NS_9allocatorIcEEEEj",
                ofstream_open_string)

static void ifstream_open_string(void *stream, const cxx_string *path, unsigned mode) {
    static void (*original)(void *, const cxx_string *, unsigned);
    if (original == nullptr) {
        original = host_symbol(
            LIBCXX, "_ZNSt3__114basic_ifstreamIcNS_11char_traitsIcEEE4openERKNS_12basic_stringIcS2_NS_9allocatorIcEEEEj");
    }
    cxx_string host;
    bool translated = cxx_host(path, &host);
    original(stream, translated ? &host : path, mode);
    if (translated) {
        string_destroy(&host);
    }
}
DARWIN_OVERRIDE(LIBCXX, "__ZNSt3__114basic_ifstreamIcNS_11char_traitsIcEEE4openERKNS_12basic_stringIcS2_NS_9allocatorIcEEEEj",
                ifstream_open_string)

// MARK: - std::filesystem

#define FS(name) "_ZNSt3__14__fs10filesystem" name

// An operation on one path followed by integer arguments, such as __status(path const&, error_code*).
#define FS_PATH1(entry, symbol)                                                                                        \
    static uintptr_t entry(const cxx_string *path, uintptr_t a1, uintptr_t a2, uintptr_t a3) {                       \
        static uintptr_t (*original)(const cxx_string *, uintptr_t, uintptr_t, uintptr_t);                             \
        if (original == nullptr) {                                                                                     \
            original = host_symbol(LIBCXX, symbol);                                                                    \
        }                                                                                                              \
        cxx_string host;                                                                                               \
        bool translated = cxx_host(path, &host);                                                                       \
        uintptr_t result = original(translated ? &host : path, a1, a2, a3);                                            \
        if (translated) {                                                                                              \
            string_destroy(&host);                                                                                     \
        }                                                                                                              \
        return result;                                                                                                 \
    }                                                                                                                  \
    DARWIN_OVERRIDE(LIBCXX, "_" symbol, entry)

FS_PATH1(fs_status, FS("8__statusERKNS1_4pathEPNS_10error_codeE"))
FS_PATH1(fs_symlink_status, FS("16__symlink_statusERKNS1_4pathEPNS_10error_codeE"))
FS_PATH1(fs_remove, FS("8__removeERKNS1_4pathEPNS_10error_codeE"))
FS_PATH1(fs_remove_all, FS("12__remove_allERKNS1_4pathEPNS_10error_codeE"))
FS_PATH1(fs_create_directories, FS("20__create_directoriesERKNS1_4pathEPNS_10error_codeE"))
FS_PATH1(fs_create_directory, FS("18__create_directoryERKNS1_4pathEPNS_10error_codeE"))
FS_PATH1(fs_file_size, FS("11__file_sizeERKNS1_4pathEPNS_10error_codeE"))

typedef struct {
    int value;
    const void *category;
} cxx_error_code;

// The working directory is the process's, not the runtime's.
static void fs_current_path_set(const cxx_string *path, cxx_error_code *error) {
    static void (*original)(const cxx_string *, cxx_error_code *);
    static const void *(*generic_category)(void);
    static const void *(*system_category)(void);
    if (original == nullptr) {
        original = host_symbol(LIBCXX, FS("14__current_pathERKNS1_4pathEPNS_10error_codeE"));
        generic_category = host_symbol(LIBCXX, "_ZNSt3__116generic_categoryEv");
        system_category = host_symbol(LIBCXX, "_ZNSt3__115system_categoryEv");
    }
    if (darwin_thread_current() == nullptr || !cxx_init()) {
        original(path, error);
        return;
    }
    const char *data;
    size_t size;
    cxx_view(path, &data, &size);
    char guest[DARWIN_PATH_MAX];
    snprintf(guest, sizeof(guest), "%.*s", (int)size, data);
    int shim_chdir(const char *path);
    int result = shim_chdir(guest);
    if (error != nullptr) {
        *error = result == 0 ? (cxx_error_code){0, system_category()} : (cxx_error_code){errno, generic_category()};
    }
}
DARWIN_OVERRIDE(LIBCXX, "_" FS("14__current_pathERKNS1_4pathEPNS_10error_codeE"), fs_current_path_set)

// Operations that return a path, through the indirect result register.
#define FS_RESULT(entry, symbol)                                                                                       \
    static cxx_string entry(const cxx_string *path, uintptr_t a1) {                                                    \
        static cxx_string (*original)(const cxx_string *, uintptr_t);                                                  \
        if (original == nullptr) {                                                                                     \
            original = host_symbol(LIBCXX, symbol);                                                                    \
        }                                                                                                              \
        cxx_string host;                                                                                               \
        bool translated = cxx_host(path, &host);                                                                       \
        cxx_string result = original(translated ? &host : path, a1);                                                   \
        if (translated) {                                                                                              \
            string_destroy(&host);                                                                                     \
        }                                                                                                              \
        cxx_guest(&result);                                                                                            \
        return result;                                                                                                 \
    }                                                                                                                  \
    DARWIN_OVERRIDE(LIBCXX, "_" symbol, entry)

FS_RESULT(fs_canonical, FS("11__canonicalERKNS1_4pathEPNS_10error_codeE"))
FS_RESULT(fs_weakly_canonical, FS("18__weakly_canonicalERKNS1_4pathEPNS_10error_codeE"))
FS_RESULT(fs_absolute, FS("10__absoluteERKNS1_4pathEPNS_10error_codeE"))

static cxx_string fs_current_path(uintptr_t error) {
    static cxx_string (*original)(uintptr_t);
    if (original == nullptr) {
        original = host_symbol(LIBCXX, FS("14__current_pathEPNS_10error_codeE"));
    }
    // The host working directory is the runtime's; the process has its own.
    char cwd[DARWIN_PATH_MAX];
    char *shim_getcwd(char *buffer, size_t size);
    cxx_string result = original(error);
    if (darwin_thread_current() != nullptr && cxx_init() && shim_getcwd(cwd, sizeof(cwd)) != nullptr) {
        string_assign(&result, cwd, strlen(cwd));
    }
    return result;
}
DARWIN_OVERRIDE(LIBCXX, "_" FS("14__current_pathEPNS_10error_codeE"), fs_current_path)

static cxx_string fs_temp_directory_path(uintptr_t error) {
    static cxx_string (*original)(uintptr_t);
    if (original == nullptr) {
        original = host_symbol(LIBCXX, FS("21__temp_directory_pathEPNS_10error_codeE"));
    }
    cxx_string result = original(error);
    char directory[DARWIN_PATH_MAX];
    if (darwin_thread_current() != nullptr && cxx_init() &&
        darwin_confstr_user(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof(directory)) != 0) {
        size_t length = strlen(directory);
        string_assign(&result, directory, length > 1 && directory[length - 1] == '/' ? length - 1 : length);
    }
    return result;
}
DARWIN_OVERRIDE(LIBCXX, "_" FS("21__temp_directory_pathEPNS_10error_codeE"), fs_temp_directory_path)

#define FS_PATH2(entry, symbol, first)                                                                                 \
    static uintptr_t entry(const cxx_string *from, const cxx_string *to, uintptr_t a2, uintptr_t a3) {               \
        static uintptr_t (*original)(const cxx_string *, const cxx_string *, uintptr_t, uintptr_t);                    \
        if (original == nullptr) {                                                                                     \
            original = host_symbol(LIBCXX, symbol);                                                                    \
        }                                                                                                              \
        cxx_string host_from, host_to;                                                                                 \
        bool translated_from = first && cxx_host(from, &host_from);                                                    \
        bool translated_to = cxx_host(to, &host_to);                                                                   \
        uintptr_t result = original(translated_from ? &host_from : from, translated_to ? &host_to : to, a2, a3);       \
        if (translated_from) {                                                                                         \
            string_destroy(&host_from);                                                                                \
        }                                                                                                              \
        if (translated_to) {                                                                                           \
            string_destroy(&host_to);                                                                                  \
        }                                                                                                              \
        return result;                                                                                                 \
    }                                                                                                                  \
    DARWIN_OVERRIDE(LIBCXX, "_" symbol, entry)

FS_PATH2(fs_rename, FS("8__renameERKNS1_4pathES4_PNS_10error_codeE"), true)
FS_PATH2(fs_copy_file, FS("11__copy_fileERKNS1_4pathES4_NS1_12copy_optionsEPNS_10error_codeE"), true)
FS_PATH2(fs_copy, FS("6__copyERKNS1_4pathES4_NS1_12copy_optionsEPNS_10error_codeE"), true)
FS_PATH2(fs_create_hard_link, FS("18__create_hard_linkERKNS1_4pathES4_PNS_10error_codeE"), true)
// The target of a symbolic link is guest data, stored as it is.
FS_PATH2(fs_create_symlink, FS("16__create_symlinkERKNS1_4pathES4_PNS_10error_codeE"), false)
FS_PATH2(fs_create_directory_symlink, FS("26__create_directory_symlinkERKNS1_4pathES4_PNS_10error_codeE"), false)

// MARK: - std::filesystem iterators

// The iterators walk host directories; the entry an iterator shows holds the guest path while the guest looks at it
// and the host path again when the iterator advances, which derives the next paths from it.
typedef struct shown_entry {
    const void *iterator;
    cxx_string *entry;
    char *host;
    char *guest;
    struct shown_entry *next;
} shown_entry;

static shown_entry *shown_entries;
static pthread_mutex_t shown_lock = PTHREAD_MUTEX_INITIALIZER;

static void shown_restore(const void *iterator) {
    pthread_mutex_lock(&shown_lock);
    for (shown_entry **link = &shown_entries; *link != nullptr;) {
        shown_entry *shown = *link;
        if (shown->iterator == iterator) {
            *link = shown->next;
            // An iterator destroyed while showing an entry leaves a record whose entry is gone.
            const char *data;
            size_t size;
            cxx_view(shown->entry, &data, &size);
            if (size == strlen(shown->guest) && memcmp(data, shown->guest, size) == 0) {
                string_assign(shown->entry, shown->host, strlen(shown->host));
            }
            free(shown->host);
            free(shown->guest);
            free(shown);
        } else {
            link = &shown->next;
        }
    }
    pthread_mutex_unlock(&shown_lock);
}

#define ITERATOR(kind, ctor, increment, dereference)                                                                   \
    static void kind##_create(void *iterator, const cxx_string *path, uintptr_t a2, uintptr_t a3) {                   \
        static void (*original)(void *, const cxx_string *, uintptr_t, uintptr_t);                                     \
        if (original == nullptr) {                                                                                     \
            original = host_symbol(LIBCXX, ctor);                                                                      \
        }                                                                                                              \
        cxx_string host;                                                                                               \
        bool translated = cxx_host(path, &host);                                                                       \
        original(iterator, translated ? &host : path, a2, a3);                                                         \
        if (translated) {                                                                                              \
            string_destroy(&host);                                                                                     \
        }                                                                                                              \
    }                                                                                                                  \
    DARWIN_OVERRIDE(LIBCXX, "_" ctor, kind##_create)                                                                  \
    static void *kind##_increment(void *iterator, uintptr_t error) {                                                  \
        static void *(*original)(void *, uintptr_t);                                                                   \
        if (original == nullptr) {                                                                                     \
            original = host_symbol(LIBCXX, increment);                                                                 \
        }                                                                                                              \
        shown_restore(iterator);                                                                                       \
        return original(iterator, error);                                                                              \
    }                                                                                                                  \
    DARWIN_OVERRIDE(LIBCXX, "_" increment, kind##_increment)                                                          \
    static cxx_string *kind##_dereference(const void *iterator) {                                                     \
        static cxx_string *(*original)(const void *);                                                                  \
        if (original == nullptr) {                                                                                     \
            original = host_symbol(LIBCXX, dereference);                                                               \
        }                                                                                                              \
        cxx_string *entry = original(iterator);                                                                        \
        if (darwin_thread_current() == nullptr || !cxx_init()) {                                                       \
            return entry;                                                                                              \
        }                                                                                                              \
        const char *data;                                                                                              \
        size_t size;                                                                                                   \
        cxx_view(entry, &data, &size);                                                                                 \
        char host[PATH_MAX];                                                                                           \
        char guest[DARWIN_PATH_MAX];                                                                                   \
        if (size == 0 || size >= sizeof(host)) {                                                                       \
            return entry;                                                                                              \
        }                                                                                                              \
        memcpy(host, data, size);                                                                                      \
        host[size] = '\0';                                                                                             \
        darwin_path_to_guest(host, guest);                                                                             \
        if (strcmp(host, guest) != 0) {                                                                                \
            shown_restore(iterator);                                                                                   \
            shown_entry *shown = malloc(sizeof(*shown));                                                               \
            *shown = (shown_entry){.iterator = iterator, .entry = entry, .host = strdup(host), .guest = strdup(guest)}; \
            pthread_mutex_lock(&shown_lock);                                                                           \
            shown->next = shown_entries;                                                                               \
            shown_entries = shown;                                                                                     \
            pthread_mutex_unlock(&shown_lock);                                                                         \
            string_assign(entry, guest, strlen(guest));                                                                \
        }                                                                                                              \
        return entry;                                                                                                  \
    }                                                                                                                  \
    DARWIN_OVERRIDE(LIBCXX, "_" dereference, kind##_dereference)

ITERATOR(recursive_iterator, FS("28recursive_directory_iteratorC1ERKNS1_4pathENS1_17directory_optionsEPNS_10error_codeE"),
         FS("28recursive_directory_iterator11__incrementEPNS_10error_codeE"),
         "_ZNKSt3__14__fs10filesystem28recursive_directory_iterator13__dereferenceEv")
ITERATOR(directory_iterator, FS("18directory_iteratorC1ERKNS1_4pathEPNS_10error_codeENS1_17directory_optionsE"),
         FS("18directory_iterator11__incrementEPNS_10error_codeE"),
         "_ZNKSt3__14__fs10filesystem18directory_iterator13__dereferenceEv")
