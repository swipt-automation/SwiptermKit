// File streams and std::filesystem, whose host implementations work on host paths: these take guest paths to host
// paths on the way in and back on the way out.
#include <climits>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "swipterm.h"

#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"

namespace fs = std::filesystem;

namespace {

// The host library's function `symbol`, as Mach-O names it.
template <typename Function> Function original(const char *symbol) {
    static void *library = dlopen("@host/usr/lib/libc++.1.dylib", RTLD_LAZY | RTLD_LOCAL);
    return reinterpret_cast<Function>(dlsym(library, symbol + 1));
}

const char *host_path(const char *path, bool follow, char host[PATH_MAX]) {
    return path[0] != '\0' && swipterm_path_to_host(path, host, follow) ? host : path;
}

fs::path to_host(const fs::path &path, bool follow) {
    char host[PATH_MAX];
    return host_path(path.c_str(), follow, host);
}

fs::path to_guest(const fs::path &path) {
    char guest[PATH_MAX];
    swipterm_path_to_guest(path.c_str(), guest);
    return guest;
}

void report(std::error_code *error, int value) {
    if (error != nullptr) {
        *error = std::error_code(value, std::generic_category());
    } else if (value != 0) {
        throw fs::filesystem_error("", std::error_code(value, std::generic_category()));
    }
}

} // namespace

// An export of the host library that this library defines as `name`.
#define EXPORT(result, name, symbol, ...)                                                                              \
    extern "C" SWIPTERM_EXPORT result name(__VA_ARGS__) __asm__(symbol);                                               \
    result name(__VA_ARGS__)

// EXPORT that reaches the host library's implementation through name_original().
#define ENTRY(result, name, symbol, ...)                                                                               \
    extern "C" SWIPTERM_EXPORT result name(__VA_ARGS__) __asm__(symbol);                                               \
    static auto name##_original() {                                                                                    \
        static auto function = original<decltype(&name)>(symbol);                                                      \
        return function;                                                                                               \
    }                                                                                                                  \
    result name(__VA_ARGS__)

// MARK: - File streams

ENTRY(void *, filebuf_open, "__ZNSt3__113basic_filebufIcNS_11char_traitsIcEEE4openEPKcj", void *buffer,
      const char *path, unsigned mode) {
    char host[PATH_MAX];
    return filebuf_open_original()(buffer, host_path(path, true, host), mode);
}

ENTRY(void, ifstream_open, "__ZNSt3__114basic_ifstreamIcNS_11char_traitsIcEEE4openEPKcj", void *stream,
      const char *path, unsigned mode) {
    char host[PATH_MAX];
    ifstream_open_original()(stream, host_path(path, true, host), mode);
}

ENTRY(void, ofstream_open, "__ZNSt3__114basic_ofstreamIcNS_11char_traitsIcEEE4openEPKcj", void *stream,
      const char *path, unsigned mode) {
    char host[PATH_MAX];
    ofstream_open_original()(stream, host_path(path, true, host), mode);
}

ENTRY(void, ifstream_open_string,
      "__ZNSt3__114basic_ifstreamIcNS_11char_traitsIcEEE4openERKNS_12basic_stringIcS2_NS_9allocatorIcEEEEj",
      void *stream, const std::string &path, unsigned mode) {
    char host[PATH_MAX];
    ifstream_open_string_original()(stream, host_path(path.c_str(), true, host), mode);
}

ENTRY(void, ofstream_open_string,
      "__ZNSt3__114basic_ofstreamIcNS_11char_traitsIcEEE4openERKNS_12basic_stringIcS2_NS_9allocatorIcEEEEj",
      void *stream, const std::string &path, unsigned mode) {
    char host[PATH_MAX];
    ofstream_open_string_original()(stream, host_path(path.c_str(), true, host), mode);
}

// MARK: - Operations

#define FS(name) "__ZNSt3__14__fs10filesystem" name

// Operations on the files that paths name, which follow a final symbolic link or act on the link itself.
#define PATH1(result, name, symbol, follow)                                                                            \
    ENTRY(result, name, FS(symbol), const fs::path &path, std::error_code *error) {                                    \
        return name##_original()(to_host(path, follow), error);                                                        \
    }
PATH1(fs::file_status, fs_status, "8__statusERKNS1_4pathEPNS_10error_codeE", true)
PATH1(fs::file_status, fs_symlink_status, "16__symlink_statusERKNS1_4pathEPNS_10error_codeE", false)
PATH1(uintmax_t, fs_file_size, "11__file_sizeERKNS1_4pathEPNS_10error_codeE", true)
PATH1(uintmax_t, fs_hard_link_count, "17__hard_link_countERKNS1_4pathEPNS_10error_codeE", true)
PATH1(bool, fs_is_empty, "13__fs_is_emptyERKNS1_4pathEPNS_10error_codeE", true)
PATH1(fs::space_info, fs_space, "7__spaceERKNS1_4pathEPNS_10error_codeE", true)
PATH1(fs::file_time_type, fs_last_write_time, "17__last_write_timeERKNS1_4pathEPNS_10error_codeE", true)
PATH1(bool, fs_create_directory, "18__create_directoryERKNS1_4pathEPNS_10error_codeE", true)
PATH1(bool, fs_create_directories, "20__create_directoriesERKNS1_4pathEPNS_10error_codeE", true)
PATH1(bool, fs_remove, "8__removeERKNS1_4pathEPNS_10error_codeE", false)
PATH1(uintmax_t, fs_remove_all, "12__remove_allERKNS1_4pathEPNS_10error_codeE", false)
// The contents of a symbolic link are guest data.
PATH1(fs::path, fs_read_symlink, "14__read_symlinkERKNS1_4pathEPNS_10error_codeE", false)
#undef PATH1

ENTRY(void, fs_last_write_time_set,
      FS("17__last_write_timeERKNS1_4pathENS_6chrono10time_pointINS1_16_FilesystemClockENS5_8durationInNS_5ratioILl1ELl1000000000EEEEEEEPNS_10error_codeE"),
      const fs::path &path, fs::file_time_type time, std::error_code *error) {
    fs_last_write_time_set_original()(to_host(path, true), time, error);
}

ENTRY(void, fs_resize_file, FS("13__resize_fileERKNS1_4pathEmPNS_10error_codeE"), const fs::path &path,
      uintmax_t size, std::error_code *error) {
    fs_resize_file_original()(to_host(path, true), size, error);
}

ENTRY(void, fs_permissions, FS("13__permissionsERKNS1_4pathENS1_5permsENS1_12perm_optionsEPNS_10error_codeE"),
      const fs::path &path, fs::perms permissions, fs::perm_options options, std::error_code *error) {
    bool follow = (options & fs::perm_options::nofollow) == fs::perm_options{};
    fs_permissions_original()(to_host(path, follow), permissions, options, error);
}

ENTRY(bool, fs_create_directory_like, FS("18__create_directoryERKNS1_4pathES4_PNS_10error_codeE"),
      const fs::path &path, const fs::path &attributes, std::error_code *error) {
    return fs_create_directory_like_original()(to_host(path, true), to_host(attributes, true), error);
}

ENTRY(bool, fs_equivalent, FS("12__equivalentERKNS1_4pathES4_PNS_10error_codeE"), const fs::path &first,
      const fs::path &second, std::error_code *error) {
    return fs_equivalent_original()(to_host(first, true), to_host(second, true), error);
}

ENTRY(void, fs_rename, FS("8__renameERKNS1_4pathES4_PNS_10error_codeE"), const fs::path &from, const fs::path &to,
      std::error_code *error) {
    fs_rename_original()(to_host(from, false), to_host(to, false), error);
}

ENTRY(bool, fs_copy_file, FS("11__copy_fileERKNS1_4pathES4_NS1_12copy_optionsEPNS_10error_codeE"),
      const fs::path &from, const fs::path &to, fs::copy_options options, std::error_code *error) {
    return fs_copy_file_original()(to_host(from, true), to_host(to, true), options, error);
}

ENTRY(void, fs_copy, FS("6__copyERKNS1_4pathES4_NS1_12copy_optionsEPNS_10error_codeE"), const fs::path &from,
      const fs::path &to, fs::copy_options options, std::error_code *error) {
    bool links = (options & (fs::copy_options::copy_symlinks | fs::copy_options::skip_symlinks)) !=
                 fs::copy_options::none;
    fs_copy_original()(to_host(from, !links), to_host(to, true), options, error);
}

ENTRY(void, fs_copy_symlink, FS("14__copy_symlinkERKNS1_4pathES4_PNS_10error_codeE"), const fs::path &from,
      const fs::path &to, std::error_code *error) {
    fs_copy_symlink_original()(to_host(from, false), to_host(to, false), error);
}

ENTRY(void, fs_create_hard_link, FS("18__create_hard_linkERKNS1_4pathES4_PNS_10error_codeE"),
      const fs::path &target, const fs::path &link, std::error_code *error) {
    fs_create_hard_link_original()(to_host(target, true), to_host(link, false), error);
}

// The target of a symbolic link is stored as it is.
ENTRY(void, fs_create_symlink, FS("16__create_symlinkERKNS1_4pathES4_PNS_10error_codeE"), const fs::path &target,
      const fs::path &link, std::error_code *error) {
    fs_create_symlink_original()(target, to_host(link, false), error);
}

ENTRY(void, fs_create_directory_symlink, FS("26__create_directory_symlinkERKNS1_4pathES4_PNS_10error_codeE"),
      const fs::path &target, const fs::path &link, std::error_code *error) {
    fs_create_directory_symlink_original()(target, to_host(link, false), error);
}

// Paths that operations return are guest paths.
#define RESULT(name, symbol)                                                                                           \
    ENTRY(fs::path, name, FS(symbol), const fs::path &path, std::error_code *error) {                                  \
        fs::path result = name##_original()(to_host(path, true), error);                                               \
        return result.empty() ? result : to_guest(result);                                                             \
    }
RESULT(fs_canonical, "11__canonicalERKNS1_4pathEPNS_10error_codeE")
RESULT(fs_weakly_canonical, "18__weakly_canonicalERKNS1_4pathEPNS_10error_codeE")
#undef RESULT

// The working directory is the process's.
EXPORT(fs::path, fs_current_path, FS("14__current_pathEPNS_10error_codeE"), std::error_code *error) {
    char directory[PATH_MAX];
    bool found = getcwd(directory, sizeof(directory)) != nullptr;
    report(error, found ? 0 : errno);
    return found ? directory : fs::path();
}

EXPORT(void, fs_current_path_set, FS("14__current_pathERKNS1_4pathEPNS_10error_codeE"), const fs::path &path,
      std::error_code *error) {
    report(error, chdir(path.c_str()) == 0 ? 0 : errno);
}

EXPORT(fs::path, fs_absolute, FS("10__absoluteERKNS1_4pathEPNS_10error_codeE"), const fs::path &path,
      std::error_code *error) {
    if (path.is_absolute()) {
        report(error, 0);
        return path;
    }
    fs::path directory = fs_current_path(error);
    return directory.empty() ? directory : directory / path;
}

// TMPDIR and its siblings of the process's environment, or /tmp, as libc++ looks them up.
EXPORT(fs::path, fs_temp_directory_path, FS("21__temp_directory_pathEPNS_10error_codeE"), std::error_code *error) {
    const char *directory = nullptr;
    for (const char *name : {"TMPDIR", "TMP", "TEMP", "TEMPDIR"}) {
        directory = directory != nullptr ? directory : getenv(name);
    }
    fs::path path = directory != nullptr ? directory : "/tmp";
    std::error_code status_error;
    fs::file_status status = fs_status(path, &status_error);
    if (!fs::status_known(status)) {
        report(error, status_error.value());
        return {};
    }
    if (!fs::is_directory(status)) {
        report(error, ENOTDIR);
        return {};
    }
    report(error, 0);
    return path;
}

// MARK: - Directory entries and iterators

namespace {

// libc++'s directory_entry starts with its path.
fs::path &entry_path(fs::directory_entry &entry) {
    return *reinterpret_cast<fs::path *>(&entry);
}

// Iterators hold their current entry under its guest path between calls, and under its host path within the host
// library's operations, which walk and descend by it. An iterator at its end has no state.
template <const char *Symbol> void show_entry(void *iterator, bool guest) {
    static auto dereference = original<const fs::directory_entry &(*)(const void *)>(Symbol);
    if (*static_cast<void **>(iterator) == nullptr) {
        return;
    }
    fs::path &path = entry_path(const_cast<fs::directory_entry &>(dereference(iterator)));
    path = guest ? to_guest(path) : to_host(path, false);
}

constexpr char directory_dereference[] = "__ZNKSt3__14__fs10filesystem18directory_iterator13__dereferenceEv";
constexpr char recursive_dereference[] = "__ZNKSt3__14__fs10filesystem28recursive_directory_iterator13__dereferenceEv";

} // namespace

// Refreshes the cached attributes of an entry from the file its guest path names.
ENTRY(std::error_code, entry_refresh, FS("15directory_entry12__do_refreshEv"), fs::directory_entry *entry) {
    fs::directory_entry host = *entry;
    entry_path(host) = to_host(entry->path(), false);
    std::error_code error = entry_refresh_original()(&host);
    fs::path guest = entry->path();
    *entry = host;
    entry_path(*entry) = guest;
    return error;
}

ENTRY(void *, directory_iterator_create,
      FS("18directory_iteratorC1ERKNS1_4pathEPNS_10error_codeENS1_17directory_optionsE"), void *iterator,
      const fs::path &path, std::error_code *error, fs::directory_options options) {
    directory_iterator_create_original()(iterator, to_host(path, true), error, options);
    show_entry<directory_dereference>(iterator, true);
    return iterator;
}

ENTRY(void *, directory_iterator_create2,
      FS("18directory_iteratorC2ERKNS1_4pathEPNS_10error_codeENS1_17directory_optionsE"), void *iterator,
      const fs::path &path, std::error_code *error, fs::directory_options options) {
    directory_iterator_create2_original()(iterator, to_host(path, true), error, options);
    show_entry<directory_dereference>(iterator, true);
    return iterator;
}

ENTRY(void *, directory_iterator_increment, FS("18directory_iterator11__incrementEPNS_10error_codeE"), void *iterator,
      std::error_code *error) {
    show_entry<directory_dereference>(iterator, false);
    directory_iterator_increment_original()(iterator, error);
    show_entry<directory_dereference>(iterator, true);
    return iterator;
}

ENTRY(void *, recursive_iterator_create,
      FS("28recursive_directory_iteratorC1ERKNS1_4pathENS1_17directory_optionsEPNS_10error_codeE"), void *iterator,
      const fs::path &path, fs::directory_options options, std::error_code *error) {
    recursive_iterator_create_original()(iterator, to_host(path, true), options, error);
    show_entry<recursive_dereference>(iterator, true);
    return iterator;
}

ENTRY(void *, recursive_iterator_create2,
      FS("28recursive_directory_iteratorC2ERKNS1_4pathENS1_17directory_optionsEPNS_10error_codeE"), void *iterator,
      const fs::path &path, fs::directory_options options, std::error_code *error) {
    recursive_iterator_create2_original()(iterator, to_host(path, true), options, error);
    show_entry<recursive_dereference>(iterator, true);
    return iterator;
}

ENTRY(void *, recursive_iterator_increment, FS("28recursive_directory_iterator11__incrementEPNS_10error_codeE"),
      void *iterator, std::error_code *error) {
    show_entry<recursive_dereference>(iterator, false);
    recursive_iterator_increment_original()(iterator, error);
    show_entry<recursive_dereference>(iterator, true);
    return iterator;
}

ENTRY(void, recursive_iterator_pop, FS("28recursive_directory_iterator5__popEPNS_10error_codeE"), void *iterator,
      std::error_code *error) {
    show_entry<recursive_dereference>(iterator, false);
    recursive_iterator_pop_original()(iterator, error);
    show_entry<recursive_dereference>(iterator, true);
}
