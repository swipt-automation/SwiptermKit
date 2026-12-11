// Guest imports of Swift URL (Foundation). Like the NSURLs of guests (darwin_foundation_paths.m), their URLs hold host
// paths: Foundation reads and writes the files they name in host code, while guests build them from guest paths and
// read guest paths back. URLs that Foundation builds from guest strings itself (decoding them, say) hold guest paths,
// which the file entries of Data and String translate.
#include "darwin_internal.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <string.h>

char *shim_getcwd(char *buffer, size_t size);

typedef struct {
    uintptr_t bits;
    void *object;
} swift_string;

#define SWIFT __attribute__((swiftcall))
#define RESULT __attribute__((swift_indirect_result))
#define SELF __attribute__((swift_context))
#define ERROR __attribute__((swift_error_result))

typedef struct {
    uintptr_t first;
    uintptr_t second;
} swift_pair;

// Room for a URL value, which is two words in Foundation.
typedef struct {
    uintptr_t words[4];
} url_storage;

typedef SWIFT CFStringRef (*string_to_cf_function)(swift_string string);
typedef SWIFT swift_string (*string_from_cf_function)(CFStringRef string);
typedef SWIFT void (*url_from_path_function)(void *url RESULT, swift_string path);
typedef SWIFT void (*url_from_path_directory_function)(void *url RESULT, swift_string path, bool directory);
typedef SWIFT void (*url_from_path_base_function)(void *url RESULT, swift_string path, const void *base);
typedef SWIFT void (*url_from_path_directory_base_function)(void *url RESULT, swift_string path, bool directory,
                                                            const void *base);
typedef SWIFT void (*url_from_file_path_function)(void *url RESULT, swift_string path, void *hint, void *base);
typedef SWIFT void (*url_from_representation_function)(void *url RESULT, const char *path, bool directory,
                                                       const void *base);
typedef SWIFT swift_string (*url_path_function)(const void *url SELF);
typedef SWIFT swift_string (*url_encoded_path_function)(bool encoded, const void *url SELF);
typedef SWIFT bool (*url_is_file_function)(const void *url SELF);
typedef SWIFT const void *(*metadata_accessor_function)(uintptr_t request);
typedef SWIFT void (*value_destroy_function)(void *value, const void *metadata);
// Entries that take a URL first, then words, and throw.
typedef SWIFT swift_pair (*url_entry_function)(const void *url, uintptr_t a1, uintptr_t a2, uintptr_t a3,
                                               void *context SELF, void **error ERROR);
// Entries that take a path first, then words, and throw.
typedef SWIFT swift_pair (*path_entry_function)(swift_string path, uintptr_t a2, uintptr_t a3, void *context SELF,
                                                void **error ERROR);

static struct {
    string_to_cf_function string_to_cf;
    string_from_cf_function string_from_cf;
    void (*string_release)(void *object);
    url_from_path_function from_path;
    url_from_path_directory_function from_path_directory;
    url_from_path_base_function from_path_base;
    url_from_path_directory_base_function from_path_directory_base;
    url_from_file_path_function from_file_path;
    url_from_representation_function from_representation;
    url_path_function path;
    url_encoded_path_function encoded_path;
    url_path_function relative_path;
    url_is_file_function is_file;
    const void *url_metadata;
} swift;

static pthread_once_t swift_once = PTHREAD_ONCE_INIT;

static void swift_load(void) {
    swift.string_to_cf = dlsym(RTLD_DEFAULT, "$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF");
    swift.string_from_cf =
        dlsym(RTLD_DEFAULT, "$sSS10FoundationE36_unconditionallyBridgeFromObjectiveCySSSo8NSStringCSgFZ");
    swift.string_release = dlsym(RTLD_DEFAULT, "swift_bridgeObjectRelease");
    swift.from_path = dlsym(RTLD_DEFAULT, "$s10Foundation3URLV15fileURLWithPathACSSh_tcfC");
    swift.from_path_directory = dlsym(RTLD_DEFAULT, "$s10Foundation3URLV15fileURLWithPath11isDirectoryACSSh_SbtcfC");
    swift.from_path_base = dlsym(RTLD_DEFAULT, "$s10Foundation3URLV15fileURLWithPath10relativeToACSSh_ACSghtcfC");
    swift.from_path_directory_base =
        dlsym(RTLD_DEFAULT, "$s10Foundation3URLV15fileURLWithPath11isDirectory10relativeToACSSh_SbACSghtcfC");
    swift.from_file_path =
        dlsym(RTLD_DEFAULT, "$s10Foundation3URLV8filePath13directoryHint10relativeToACSS_AC09DirectoryF0OACSgtcfC");
    swift.from_representation = dlsym(
        RTLD_DEFAULT,
        "$s10Foundation3URLV35fileURLWithFileSystemRepresentation11isDirectory10relativeToACSPys4Int8VG_SbACSghtcfC");
    swift.path = dlsym(RTLD_DEFAULT, "$s10Foundation3URLV4pathSSvg");
    swift.encoded_path = dlsym(RTLD_DEFAULT, "$s10Foundation3URLV4path14percentEncodedSSSb_tF");
    swift.relative_path = dlsym(RTLD_DEFAULT, "$s10Foundation3URLV12relativePathSSvg");
    swift.is_file = dlsym(RTLD_DEFAULT, "$s10Foundation3URLV06isFileB0Sbvg");
    metadata_accessor_function url_metadata = dlsym(RTLD_DEFAULT, "$s10Foundation3URLVMa");
    if (url_metadata != nullptr) {
        const void *metadata = url_metadata(0);
        // The value witnesses precede the metadata; their size is the ninth word.
        const uintptr_t *witnesses = ((const uintptr_t *const *)metadata)[-1];
        swift.url_metadata = witnesses[8] <= sizeof(url_storage) ? metadata : nullptr;
    }
}

static void swift_ensure(void) {
    pthread_once(&swift_once, swift_load);
}

static bool string_to_c(swift_string string, char *buffer, size_t size) {
    CFStringRef cf = swift.string_to_cf(string);
    bool converted = CFStringGetCString(cf, buffer, (CFIndex)size, kCFStringEncodingUTF8);
    CFRelease(cf);
    return converted;
}

static swift_string string_from_c(const char *string) {
    CFStringRef cf = CFStringCreateWithCString(nullptr, string, kCFStringEncodingUTF8);
    swift_string result = swift.string_from_cf(cf);
    CFRelease(cf);
    return result;
}

// The host path of the guest path in `path`, as a new string; false when it stays as it is. Paths relative to a base
// URL are relative to a host path already.
static bool host_string(swift_string path, bool relative, swift_string *host) {
    char guest[DARWIN_PATH_MAX];
    char translated[PATH_MAX];
    if (darwin_thread_current() == nullptr || !string_to_c(path, guest, sizeof(guest)) ||
        (!relative && guest[0] != '/') || !darwin_path_to_host(guest, translated) || strcmp(guest, translated) == 0) {
        return false;
    }
    *host = string_from_c(translated);
    return true;
}

// The guest path of the host path in `path`, which it consumes.
static swift_string guest_string(swift_string path) {
    char host[DARWIN_PATH_MAX];
    char guest[DARWIN_PATH_MAX];
    if (darwin_thread_current() == nullptr || !string_to_c(path, host, sizeof(host)) || host[0] != '/') {
        return path;
    }
    darwin_path_to_guest(host, guest);
    if (strcmp(host, guest) == 0) {
        return path;
    }
    swift.string_release(path.object);
    return string_from_c(guest);
}

// MARK: - Construction

static SWIFT void url_from_path(void *url RESULT, swift_string path) {
    swift_ensure();
    swift_string host;
    bool translated = host_string(path, true, &host);
    swift.from_path(url, translated ? host : path);
    if (translated) {
        swift.string_release(host.object);
    }
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV15fileURLWithPathACSSh_tcfC", url_from_path)

static SWIFT void url_from_path_directory(void *url RESULT, swift_string path, bool directory) {
    swift_ensure();
    swift_string host;
    bool translated = host_string(path, true, &host);
    swift.from_path_directory(url, translated ? host : path, directory);
    if (translated) {
        swift.string_release(host.object);
    }
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV15fileURLWithPath11isDirectoryACSSh_SbtcfC", url_from_path_directory)

static SWIFT void url_from_path_base(void *url RESULT, swift_string path, const void *base) {
    swift_ensure();
    swift_string host;
    bool translated = host_string(path, false, &host);
    swift.from_path_base(url, translated ? host : path, base);
    if (translated) {
        swift.string_release(host.object);
    }
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV15fileURLWithPath10relativeToACSSh_ACSghtcfC", url_from_path_base)

static SWIFT void url_from_path_directory_base(void *url RESULT, swift_string path, bool directory, const void *base) {
    swift_ensure();
    swift_string host;
    bool translated = host_string(path, false, &host);
    swift.from_path_directory_base(url, translated ? host : path, directory, base);
    if (translated) {
        swift.string_release(host.object);
    }
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV15fileURLWithPath11isDirectory10relativeToACSSh_SbACSghtcfC",
                url_from_path_directory_base)

// The path, the directory hint and the base URL are owned: the original consumes them.
static SWIFT void url_from_file_path(void *url RESULT, swift_string path, void *hint, void *base) {
    swift_ensure();
    swift_string host;
    if (host_string(path, false, &host)) {
        swift.string_release(path.object);
        path = host;
    }
    swift.from_file_path(url, path, hint, base);
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV8filePath13directoryHint10relativeToACSS_AC09DirectoryF0OACSgtcfC",
                url_from_file_path)

static SWIFT void url_from_representation(void *url RESULT, const char *path, bool directory, const void *base) {
    swift_ensure();
    char host[PATH_MAX];
    if (darwin_thread_current() != nullptr && path != nullptr && path[0] == '/' && darwin_path_to_host(path, host)) {
        path = host;
    }
    swift.from_representation(url, path, directory, base);
}
DARWIN_OVERRIDE(
    DARWIN_FOUNDATION,
    "_$s10Foundation3URLV35fileURLWithFileSystemRepresentation11isDirectory10relativeToACSPys4Int8VG_SbACSghtcfC",
    url_from_representation)

// The working directory of the guest, not of the host.
static SWIFT void url_current_directory(void *url RESULT) {
    swift_ensure();
    char guest[DARWIN_PATH_MAX];
    char host[PATH_MAX];
    if (shim_getcwd(guest, sizeof(guest)) == nullptr || !darwin_path_to_host(guest, host)) {
        strlcpy(host, "/", sizeof(host));
    }
    swift_string path = string_from_c(host);
    swift.from_path_directory(url, path, true);
    swift.string_release(path.object);
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV16currentDirectoryACyFZ", url_current_directory)

// MARK: - Paths

static SWIFT swift_string url_path(const void *url SELF) {
    swift_ensure();
    return guest_string(swift.path(url));
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV4pathSSvg", url_path)

static SWIFT swift_string url_encoded_path(bool encoded, const void *url SELF) {
    swift_ensure();
    return guest_string(swift.encoded_path(encoded, url));
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV4path14percentEncodedSSSb_tF", url_encoded_path)

static SWIFT swift_string url_relative_path(const void *url SELF) {
    swift_ensure();
    return guest_string(swift.relative_path(url));
}
DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_$s10Foundation3URLV12relativePathSSvg", url_relative_path)

// MARK: - Files

// `url`, or a URL of the host path in `storage` when `url` is a file URL that holds a guest path.
static const void *host_url(const void *url, url_storage *storage) {
    if (darwin_thread_current() == nullptr || swift.url_metadata == nullptr || !swift.is_file(url)) {
        return url;
    }
    swift_string path = swift.path(url);
    swift_string host;
    bool translated = host_string(path, false, &host);
    swift.string_release(path.object);
    if (!translated) {
        return url;
    }
    swift.from_path(storage, host);
    swift.string_release(host.object);
    return storage;
}

static void host_url_release(const void *url, url_storage *storage) {
    if (url == storage) {
        const uintptr_t *witnesses = ((const uintptr_t *const *)swift.url_metadata)[-1];
        ((value_destroy_function)witnesses[1])(storage, swift.url_metadata);
    }
}

#define URL_ENTRY(symbol, entry)                                                                                       \
    static SWIFT swift_pair entry(const void *url, uintptr_t a1, uintptr_t a2, uintptr_t a3, void *context SELF,      \
                                  void **error ERROR) {                                                                \
        static url_entry_function original;                                                                            \
        swift_ensure();                                                                                                \
        if (original == nullptr) {                                                                                     \
            original = (url_entry_function)dlsym(RTLD_DEFAULT, symbol);                                               \
        }                                                                                                              \
        url_storage storage;                                                                                           \
        const void *host = host_url(url, &storage);                                                                    \
        swift_pair result = original(host, a1, a2, a3, context, error);                                               \
        host_url_release(host, &storage);                                                                              \
        return result;                                                                                                 \
    }                                                                                                                  \
    DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_" symbol, entry)

#define PATH_ENTRY(symbol, entry)                                                                                      \
    static SWIFT swift_pair entry(swift_string path, uintptr_t a2, uintptr_t a3, void *context SELF,                  \
                                  void **error ERROR) {                                                                \
        static path_entry_function original;                                                                           \
        swift_ensure();                                                                                                \
        if (original == nullptr) {                                                                                     \
            original = (path_entry_function)dlsym(RTLD_DEFAULT, symbol);                                              \
        }                                                                                                              \
        swift_string host;                                                                                             \
        bool translated = host_string(path, true, &host);                                                              \
        swift_pair result = original(translated ? host : path, a2, a3, context, error);                               \
        if (translated) {                                                                                              \
            swift.string_release(host.object);                                                                         \
        }                                                                                                              \
        return result;                                                                                                 \
    }                                                                                                                  \
    DARWIN_OVERRIDE(DARWIN_FOUNDATION, "_" symbol, entry)

URL_ENTRY("$s10Foundation4DataV10contentsOf7optionsAcA3URLVh_So20NSDataReadingOptionsVtKcfC", data_read)
URL_ENTRY("$s10Foundation4DataV5write2to7optionsyAA3URLV_So20NSDataWritingOptionsVtKF", data_write)
URL_ENTRY("$sSS10FoundationE10contentsOfSSAA3URLVh_tKcfC", string_read)
URL_ENTRY("$sSS10FoundationE10contentsOf8encodingSSAA3URLVh_SSAAE8EncodingVtKcfC", string_read_encoding)
URL_ENTRY("$sSS10FoundationE10contentsOf12usedEncodingSSAA3URLVh_SSAAE0E0VztKcfC", string_read_used_encoding)
PATH_ENTRY("$sSS10FoundationE14contentsOfFileS2Sh_tKcfC", string_read_file)
PATH_ENTRY("$sSS10FoundationE14contentsOfFile8encodingS2Sh_SSAAE8EncodingVtKcfC", string_read_file_encoding)
PATH_ENTRY("$sSS10FoundationE14contentsOfFile12usedEncodingS2Sh_SSAAE0F0VztKcfC", string_read_file_used_encoding)
