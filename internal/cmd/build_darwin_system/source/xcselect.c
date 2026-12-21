// xcode-select, xcrun and the developer tool commands of /usr/bin, which macOS implements with libxcselect: one
// program, dispatching on the name it runs as.

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static const char link_path[] = "/var/db/xcode_select_link";
static const char *const default_directories[] = {
    "/Applications/Xcode.app/Contents/Developer",
    "/Library/Developer/CommandLineTools",
};

static bool is_directory(const char *path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

// An Xcode bundle stands for its Contents/Developer directory.
static bool developer_path(const char *path, char out[PATH_MAX]) {
    char contents[PATH_MAX];
    if (snprintf(contents, sizeof(contents), "%s/Contents/Developer", path) < (int)sizeof(contents) &&
        is_directory(contents)) {
        return realpath(contents, out) != nullptr;
    }
    return is_directory(path) && realpath(path, out) != nullptr;
}

typedef enum {
    NO_DEVELOPER_DIRECTORY,
    DEVELOPER_ENVIRONMENT,
    DEVELOPER_SELECTION,
    DEVELOPER_DEFAULT,
} developer_source;

static developer_source developer_directory(char out[PATH_MAX]) {
    const char *environment = getenv("DEVELOPER_DIR");
    if (environment != nullptr && environment[0] != '\0') {
        return developer_path(environment, out) ? DEVELOPER_ENVIRONMENT : NO_DEVELOPER_DIRECTORY;
    }
    char target[PATH_MAX];
    ssize_t length = readlink(link_path, target, sizeof(target) - 1);
    if (length > 0) {
        target[length] = '\0';
        return developer_path(target, out) ? DEVELOPER_SELECTION : NO_DEVELOPER_DIRECTORY;
    }
    for (size_t index = 0; index < sizeof(default_directories) / sizeof(default_directories[0]); ++index) {
        if (developer_path(default_directories[index], out)) {
            return DEVELOPER_DEFAULT;
        }
    }
    return NO_DEVELOPER_DIRECTORY;
}

#ifdef XCSELECT_LIBRARY

bool xcselect_get_developer_dir_path(char *path, size_t size, bool *from_environment, bool *command_line_tools,
                                     bool *from_default) {
    char directory[PATH_MAX];
    developer_source source = developer_directory(directory);
    if (source == NO_DEVELOPER_DIRECTORY) {
        return false;
    }
    if (from_environment) {
        *from_environment = source == DEVELOPER_ENVIRONMENT;
    }
    if (command_line_tools) {
        *command_line_tools = strcmp(directory, "/Library/Developer/CommandLineTools") == 0;
    }
    if (from_default) {
        *from_default = source == DEVELOPER_DEFAULT;
    }
    strlcpy(path, directory, size);
    return true;
}

#endif

static const char no_tools_message[] =
    "xcode-select: note: No developer tools were found. Import Xcode or the Command Line Tools, or use `sudo "
    "xcode-select --switch path/to/Xcode.app` to select developer tools in a non-default location.\n";

static bool is_executable(const char *path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode) && access(path, X_OK) == 0;
}

// MARK: - SDKs

typedef struct {
    char path[PATH_MAX];
    char name[64];
    char version[32];
    // Named after the canonical name (iPhoneOS27.2.sdk).
    bool versioned;
    // The SDK's own directory (iPhoneOS.sdk) rather than a link to it.
    bool own;
} sdk;

static char *read_file(const char *path) {
    FILE *file = fopen(path, "r");
    if (file == nullptr) {
        return nullptr;
    }
    char *data = nullptr;
    size_t size = 0;
    FILE *stream = open_memstream(&data, &size);
    char buffer[4096];
    size_t count;
    while ((count = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        fwrite(buffer, 1, count, stream);
    }
    fclose(stream);
    fclose(file);
    return data;
}

// The string value of `"key": "value"` in a JSON document, which is all SDKSettings.json needs.
static bool json_string(const char *json, const char *key, char *out, size_t size) {
    char pattern[64];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *found = strstr(json, pattern);
    if (found == nullptr) {
        return false;
    }
    found = strchr(found + strlen(pattern), '"');
    if (found == nullptr) {
        return false;
    }
    const char *end = strchr(++found, '"');
    if (end == nullptr || (size_t)(end - found) >= size) {
        return false;
    }
    memcpy(out, found, (size_t)(end - found));
    out[end - found] = '\0';
    return true;
}

#ifndef XCSELECT_LIBRARY
// The string value of `<key>key</key><string>value</string>` in a property list.
static bool plist_string(const char *plist, const char *key, char *out, size_t size) {
    char pattern[128];
    snprintf(pattern, sizeof(pattern), "<key>%s</key>", key);
    const char *found = strstr(plist, pattern);
    if (found == nullptr || (found = strstr(found, "<string>")) == nullptr) {
        return false;
    }
    found += strlen("<string>");
    const char *end = strstr(found, "</string>");
    if (end == nullptr || (size_t)(end - found) >= size) {
        return false;
    }
    memcpy(out, found, (size_t)(end - found));
    out[end - found] = '\0';
    return true;
}

#endif

static int compare_versions(const char *left, const char *right) {
    while (*left != '\0' || *right != '\0') {
        long a = strtol(left, (char **)&left, 10);
        long b = strtol(right, (char **)&right, 10);
        if (a != b) {
            return a < b ? -1 : 1;
        }
        left += *left == '.';
        right += *right == '.';
    }
    return 0;
}

static void scan_sdks(const char *directory, sdk **sdks, size_t *count) {
    DIR *handle = opendir(directory);
    if (handle == nullptr) {
        return;
    }
    struct dirent *item;
    while ((item = readdir(handle)) != nullptr) {
        size_t length = strlen(item->d_name);
        if (length < 5 || strcmp(item->d_name + length - 4, ".sdk") != 0) {
            continue;
        }
        sdk candidate = {};
        char settings[PATH_MAX];
        snprintf(candidate.path, sizeof(candidate.path), "%s/%s", directory, item->d_name);
        snprintf(settings, sizeof(settings), "%s/SDKSettings.json", candidate.path);
        char *json = read_file(settings);
        bool valid = json != nullptr && json_string(json, "CanonicalName", candidate.name, sizeof(candidate.name)) &&
                     json_string(json, "Version", candidate.version, sizeof(candidate.version));
        free(json);
        if (valid) {
            struct stat link;
            candidate.versioned = strlen(candidate.name) == length - 4 &&
                                  strncasecmp(candidate.name, item->d_name, length - 4) == 0;
            candidate.own = lstat(candidate.path, &link) == 0 && !S_ISLNK(link.st_mode);
            *sdks = realloc(*sdks, (*count + 1) * sizeof(sdk));
            (*sdks)[(*count)++] = candidate;
        }
    }
    closedir(handle);
}

// Finds an SDK by path, canonical name (macosx15.2) or platform name (macosx), preferring the newest version. Of the
// directories of one SDK, xcrun names the one named after its version (iPhoneOS27.2.sdk), or the SDK's own directory
// (MacOSX.sdk) when it falls back to the default SDK.
static bool find_sdk(const char *developer, const char *name, bool versioned, sdk *out) {
    if (strchr(name, '/') != nullptr) {
        snprintf(out->path, sizeof(out->path), "%s", name);
        char settings[PATH_MAX];
        snprintf(settings, sizeof(settings), "%s/SDKSettings.json", name);
        char *json = read_file(settings);
        bool valid = json != nullptr && json_string(json, "CanonicalName", out->name, sizeof(out->name)) &&
                     json_string(json, "Version", out->version, sizeof(out->version));
        free(json);
        return valid;
    }
    sdk *sdks = nullptr;
    size_t count = 0;
    char directory[PATH_MAX];
    snprintf(directory, sizeof(directory), "%s/SDKs", developer);
    scan_sdks(directory, &sdks, &count);
    snprintf(directory, sizeof(directory), "%s/Platforms", developer);
    DIR *platforms = opendir(directory);
    if (platforms != nullptr) {
        struct dirent *item;
        while ((item = readdir(platforms)) != nullptr) {
            if (item->d_name[0] == '.') {
                continue;
            }
            char sdks_directory[PATH_MAX];
            snprintf(sdks_directory, sizeof(sdks_directory), "%s/%s/Developer/SDKs", directory, item->d_name);
            scan_sdks(sdks_directory, &sdks, &count);
        }
        closedir(platforms);
    }
    size_t name_length = strlen(name);
    bool found = false;
    for (size_t index = 0; index < count; ++index) {
        const sdk *candidate = &sdks[index];
        bool exact = strcmp(candidate->name, name) == 0;
        bool platform = strncmp(candidate->name, name, name_length) == 0 && candidate->name[name_length] >= '0' &&
                        candidate->name[name_length] <= '9';
        if (!exact && !platform) {
            continue;
        }
        int order = !found ? 1 : compare_versions(candidate->version, out->version);
        bool preferred = versioned ? candidate->versioned && !out->versioned : candidate->own && !out->own;
        if (order > 0 || (order == 0 && preferred)) {
            *out = *candidate;
            found = true;
        }
    }
    free(sdks);
    return found;
}

// MARK: - Tools

static bool own_program(const char *path) {
    struct stat candidate;
    struct stat self;
    return stat(path, &candidate) == 0 && stat("/usr/bin/xcrun", &self) == 0 && candidate.st_dev == self.st_dev &&
           candidate.st_ino == self.st_ino;
}

static bool find_in(const char *directory, const char *tool, char out[PATH_MAX]) {
    return snprintf(out, PATH_MAX, "%s/%s", directory, tool) < PATH_MAX && is_executable(out) && !own_program(out);
}

// Searches the toolchains, the platform of the SDK, the developer directory and, for tools that are not developer
// tools, PATH.
static bool find_tool(const char *developer, const sdk *selected, const char *tool, bool search_path,
                      char out[PATH_MAX]) {
    char directory[PATH_MAX];
    const char *toolchains = getenv("TOOLCHAINS");
    char list[PATH_MAX];
    snprintf(list, sizeof(list), "%s", toolchains != nullptr && toolchains[0] != '\0' ? toolchains : "XcodeDefault");
    for (char *state = nullptr, *name = strtok_r(list, " ,", &state); name != nullptr;
         name = strtok_r(nullptr, " ,", &state)) {
        const char *bundle = strcmp(name, "com.apple.dt.toolchain.XcodeDefault") == 0 ? "XcodeDefault" : name;
        snprintf(directory, sizeof(directory), "%s/Toolchains/%s.xctoolchain/usr/bin", developer, bundle);
        if (find_in(directory, tool, out)) {
            return true;
        }
    }
    if (selected != nullptr) {
        snprintf(directory, sizeof(directory), "%s/../../usr/bin", selected->path);
        if (find_in(directory, tool, out)) {
            return true;
        }
    }
    snprintf(directory, sizeof(directory), "%s/usr/bin", developer);
    if (find_in(directory, tool, out)) {
        return true;
    }
    const char *path = getenv("PATH");
    if (!search_path || path == nullptr) {
        return false;
    }
    char entries[PATH_MAX * 4];
    snprintf(entries, sizeof(entries), "%s", path);
    for (char *state = nullptr, *entry = strtok_r(entries, ":", &state); entry != nullptr;
         entry = strtok_r(nullptr, ":", &state)) {
        if (find_in(entry, tool, out)) {
            return true;
        }
    }
    return false;
}

static int run_tool(const char *developer, const sdk *selected, const char *tool, bool search_path, char **argv) {
    char path[PATH_MAX];
    if (!find_tool(developer, selected, tool, search_path, path)) {
        fprintf(stderr, "xcrun: error: unable to find utility \"%s\", not a developer tool or in PATH\n", tool);
        return 72;
    }
    if (selected != nullptr) {
        setenv("SDKROOT", selected->path, 1);
    }
    argv[0] = path;
    execv(path, argv);
    fprintf(stderr, "xcrun: error: unable to exec utility \"%s\": %s\n", path, strerror(errno));
    return 72;
}

static const sdk *default_sdk(const char *developer, sdk *storage) {
    const char *root = getenv("SDKROOT");
    bool set = root != nullptr && root[0] != '\0';
    return find_sdk(developer, set ? root : "macosx", set, storage) ? storage : nullptr;
}

// MARK: - Commands

static int shim_main(const char *tool, char **argv) {
    char developer[PATH_MAX];
    if (!developer_directory(developer)) {
        fputs(no_tools_message, stderr);
        return 1;
    }
    sdk storage;
    return run_tool(developer, default_sdk(developer, &storage), tool, false, argv);
}

#ifdef XCSELECT_LIBRARY

// genwrap passes the argument vector after the wrapper name. Use the same
// lookup as /usr/bin's tools so a PATH entry cannot recurse into the wrapper.
_Noreturn void xcselect_invoke_xcrun(const char *tool, int argc, char *const argv[], bool is_shim) {
    if (argc < 0 || !tool || !tool[0] || (argc && !argv)) {
        exit(64);
    }
    char **arguments = calloc((size_t)argc + 2, sizeof(*arguments));
    if (!arguments) {
        perror("xcrun");
        exit(71);
    }
    if (argc) {
        memcpy(arguments + 1, argv, (size_t)argc * sizeof(*argv));
    }
    if (is_shim) {
        exit(shim_main(tool, arguments));
    }
    char developer[PATH_MAX];
    if (!developer_directory(developer)) {
        fputs(no_tools_message, stderr);
        exit(1);
    }
    sdk storage;
    exit(run_tool(developer, default_sdk(developer, &storage), tool, true, arguments));
}

#else

static void xcrun_usage(FILE *stream) {
    fputs("Usage: xcrun [options] <tool name> ... arguments ...\n\n"
          "Find and execute the named command line tool from the active developer directory.\n\n"
          "Options:\n"
          "  -h, --help                  show this help message and exit\n"
          "  --version                   show the xcrun version\n"
          "  -v, --verbose               show verbose logging output\n"
          "  --sdk <sdk name>            find the tool for the given SDK name\n"
          "  --toolchain <name>          find the tool for the given toolchain\n"
          "  -l, --log                   show commands to be executed (with --run)\n"
          "  -f, --find                  only find and print the tool path\n"
          "  -r, --run                   find and execute the tool (the default behavior)\n"
          "  -n, --no-cache              do not use the lookup cache\n"
          "  -k, --kill-cache            invalidate all existing cache entries\n"
          "  --show-sdk-path             show selected SDK install path\n"
          "  --show-sdk-version          show selected SDK version\n"
          "  --show-sdk-build-version    show selected SDK build version\n"
          "  --show-sdk-platform-path    show selected SDK platform path\n"
          "  --show-sdk-platform-version show selected SDK platform version\n"
          "  --show-toolchain-path       show selected SDK preferred toolchain path\n",
          stream);
}

static int xcrun_main(int argc, char **argv) {
    const char *sdk_name = nullptr;
    const char *show = nullptr;
    bool find = false;
    bool log = false;
    int index = 1;
    for (; index < argc && argv[index][0] == '-'; ++index) {
        const char *option = argv[index];
        option += option[1] == '-' ? 2 : 1;
        if (strcmp(option, "sdk") == 0 || strcmp(option, "toolchain") == 0) {
            if (++index == argc) {
                fprintf(stderr, "xcrun: error: missing argument for %s\n", argv[index - 1]);
                return 64;
            }
            if (option[0] == 's') {
                sdk_name = argv[index];
            } else {
                setenv("TOOLCHAINS", argv[index], 1);
            }
        } else if (strcmp(option, "f") == 0 || strcmp(option, "find") == 0) {
            find = true;
        } else if (strcmp(option, "l") == 0 || strcmp(option, "log") == 0) {
            log = true;
        } else if (strcmp(option, "r") == 0 || strcmp(option, "run") == 0 || strcmp(option, "n") == 0 ||
                   strcmp(option, "no-cache") == 0 || strcmp(option, "k") == 0 || strcmp(option, "kill-cache") == 0 ||
                   strcmp(option, "v") == 0 || strcmp(option, "verbose") == 0) {
        } else if (strncmp(option, "show-sdk-", 9) == 0) {
            show = option + 9;
        } else if (strcmp(option, "show-toolchain-path") == 0) {
            show = "toolchain-path";
        } else if (strcmp(option, "version") == 0) {
            puts("xcrun version 72.");
            return 0;
        } else if (strcmp(option, "h") == 0 || strcmp(option, "help") == 0) {
            xcrun_usage(stdout);
            return 0;
        } else {
            fprintf(stderr, "xcrun: error: unrecognized option: %s\n", argv[index]);
            xcrun_usage(stderr);
            return 64;
        }
    }
    char developer[PATH_MAX];
    if (!developer_directory(developer)) {
        fputs(no_tools_message, stderr);
        return 1;
    }
    sdk storage;
    const sdk *selected = nullptr;
    if (sdk_name != nullptr) {
        if (!find_sdk(developer, sdk_name, true, &storage)) {
            fprintf(stderr, "xcrun: error: SDK \"%s\" cannot be located\n", sdk_name);
            return 1;
        }
        selected = &storage;
    } else {
        selected = default_sdk(developer, &storage);
    }
    if (show != nullptr && strcmp(show, "toolchain-path") == 0) {
        const char *toolchains = getenv("TOOLCHAINS");
        char name[PATH_MAX];
        snprintf(name, sizeof(name), "%s", toolchains != nullptr && toolchains[0] != '\0' ? toolchains : "XcodeDefault");
        name[strcspn(name, " ,")] = '\0';
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/Toolchains/%s.xctoolchain", developer,
                 strcmp(name, "com.apple.dt.toolchain.XcodeDefault") == 0 ? "XcodeDefault" : name);
        if (!is_directory(path)) {
            fprintf(stderr, "xcrun: error: unable to find toolchain \"%s\"\n", name);
            return 1;
        }
        puts(path);
        return 0;
    }
    if (show != nullptr) {
        if (selected == nullptr) {
            fprintf(stderr, "xcrun: error: unable to find an SDK\n");
            return 1;
        }
        if (strcmp(show, "path") == 0) {
            puts(selected->path);
        } else if (strcmp(show, "version") == 0 || strcmp(show, "platform-version") == 0) {
            puts(selected->version);
        } else if (strcmp(show, "platform-path") == 0) {
            char platform[PATH_MAX];
            snprintf(platform, sizeof(platform), "%s/../../..", selected->path);
            char resolved[PATH_MAX];
            puts(realpath(platform, resolved) != nullptr ? resolved : platform);
        } else if (strcmp(show, "build-version") == 0) {
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%s/System/Library/CoreServices/SystemVersion.plist", selected->path);
            char *plist = read_file(path);
            char build[64];
            if (plist == nullptr || !plist_string(plist, "ProductBuildVersion", build, sizeof(build))) {
                free(plist);
                fprintf(stderr, "xcrun: error: unable to lookup item 'ProductBuildVersion' in SDK '%s'\n",
                        selected->path);
                return 1;
            }
            free(plist);
            puts(build);
        } else {
            fprintf(stderr, "xcrun: error: unrecognized option: --show-sdk-%s\n", show);
            return 64;
        }
        return 0;
    }
    if (index == argc) {
        xcrun_usage(stderr);
        return 64;
    }
    if (find) {
        char path[PATH_MAX];
        if (!find_tool(developer, selected, argv[index], true, path)) {
            fprintf(stderr, "xcrun: error: unable to find utility \"%s\", not a developer tool or in PATH\n",
                    argv[index]);
            return 72;
        }
        puts(path);
        return 0;
    }
    if (log) {
        fprintf(stderr, "env SDKROOT=%s %s\n", selected != nullptr ? selected->path : "", argv[index]);
    }
    return run_tool(developer, selected, argv[index], true, argv + index);
}

static int xcode_select_main(int argc, char **argv) {
    const char *option = argc > 1 ? argv[1] : "-h";
    option += option[0] == '-' && option[1] == '-' ? 2 : option[0] == '-' ? 1 : 0;
    if (strcmp(option, "show-manpaths") == 0) {
        char developer[PATH_MAX];
        if (is_directory("/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk/usr/share/man")) {
            puts("/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk/usr/share/man");
        }
        if (developer_directory(developer)) {
            if (strcmp(developer, "/Library/Developer/CommandLineTools") != 0) {
                printf("%s/Platforms/MacOSX.platform/usr/share/man\n", developer);
            }
            printf("%s/usr/share/man\n%s/Toolchains/XcodeDefault.xctoolchain/usr/share/man\n", developer, developer);
        }
        return 0;
    }
    if (strcmp(option, "p") == 0 || strcmp(option, "print-path") == 0) {
        char developer[PATH_MAX];
        if (!developer_directory(developer)) {
            fputs("xcode-select: error: unable to get active developer directory. Use `sudo xcode-select --switch "
                  "path/to/Xcode.app` to set one (or see `man xcode-select`)\n",
                  stderr);
            return 2;
        }
        puts(developer);
        return 0;
    }
    if (strcmp(option, "s") == 0 || strcmp(option, "switch") == 0 || strcmp(option, "r") == 0 ||
        strcmp(option, "reset") == 0) {
        bool reset = option[0] == 'r';
        if (geteuid() != 0) {
            fprintf(stderr, "xcode-select: error: --%s must be run as root (e.g. `sudo xcode-select --%s%s`).\n",
                    reset ? "reset" : "switch", reset ? "reset" : "switch", reset ? "" : " <xcode_folder_path>");
            return 1;
        }
        if (reset) {
            if (unlink(link_path) != 0 && errno != ENOENT) {
                fprintf(stderr, "xcode-select: error: %s: %s\n", link_path, strerror(errno));
                return 1;
            }
            return 0;
        }
        char developer[PATH_MAX];
        if (argc < 3 || !developer_path(argv[2], developer)) {
            fprintf(stderr, "xcode-select: error: invalid developer directory '%s'\n", argc < 3 ? "" : argv[2]);
            return 1;
        }
        char temporary[PATH_MAX];
        snprintf(temporary, sizeof(temporary), "%s.%d", link_path, getpid());
        if (symlink(developer, temporary) != 0 || rename(temporary, link_path) != 0) {
            fprintf(stderr, "xcode-select: error: %s: %s\n", link_path, strerror(errno));
            unlink(temporary);
            return 1;
        }
        return 0;
    }
    if (strcmp(option, "install") == 0) {
        fputs("xcode-select: error: developer tools cannot be installed from the command line here; import Xcode or "
              "the Command Line Tools instead.\n",
              stderr);
        return 1;
    }
    if (strcmp(option, "v") == 0 || strcmp(option, "version") == 0) {
        puts("xcode-select version 2412.");
        return 0;
    }
    FILE *stream = strcmp(option, "h") == 0 || strcmp(option, "help") == 0 ? stdout : stderr;
    fputs("Usage: xcode-select [options]\n\n"
          "Print or change the path to the active developer directory. This directory\n"
          "controls which tools are used for the Xcode command line tools (for example,\n"
          "xcodebuild) as well as the BSD development commands (such as cc and make).\n\n"
          "Options:\n"
          "  -h, --help                  print this help message and exit\n"
          "  -p, --print-path            print the path of the active developer directory\n"
          "  -s <path>, --switch <path>  set the path for the active developer directory\n"
          "  --install                   open a dialog for installation of the command line developer tools\n"
          "  -v, --version               print the xcode-select version\n"
          "  -r, --reset                 reset to the default command line tools path\n",
          stream);
    return stream == stdout ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *name = strrchr(argv[0], '/');
    name = name != nullptr ? name + 1 : argv[0];
    if (strcmp(name, "xcrun") == 0) {
        return xcrun_main(argc, argv);
    }
    if (strcmp(name, "xcode-select") == 0) {
        return xcode_select_main(argc, argv);
    }
    return shim_main(name, argv);
}
#endif
