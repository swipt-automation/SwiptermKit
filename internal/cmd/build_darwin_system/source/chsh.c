#include <CoreFoundation/CoreFoundation.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char users[] = "/private/var/db/dslocal/nodes/Default/users";

static void check_shells(const char *current, const char *shell) {
    FILE *file = fopen("/etc/shells", "r");
    if (file == nullptr) {
        err(1, "/etc/shells");
    }
    bool allowed = false;
    bool found = false;
    char *line = nullptr;
    size_t size = 0;
    while (getline(&line, &size, file) >= 0) {
        char *entry = line + strspn(line, " \t");
        entry[strcspn(entry, " \t\r\n#")] = '\0';
        allowed |= strcmp(entry, current) == 0;
        found |= strcmp(entry, shell) == 0;
    }
    free(line);
    fclose(file);
    if (!allowed) {
        errx(1, "current shell %s is restricted", current);
    }
    if (!found) {
        errx(1, "%s is not listed in /etc/shells", shell);
    }
}

static CFMutableDictionaryRef read_record(const char *path) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0) {
        err(1, "%s", path);
    }
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 || info.st_size >= (16 << 20)) {
        errx(1, "invalid account record: %s", path);
    }
    CFMutableDataRef data = CFDataCreateMutable(nullptr, 0);
    CFDataSetLength(data, info.st_size);
    if (read(fd, CFDataGetMutableBytePtr(data), (size_t)info.st_size) != info.st_size) {
        errx(1, "cannot read %s", path);
    }
    close(fd);
    CFPropertyListRef record =
        CFPropertyListCreateWithData(nullptr, data, kCFPropertyListMutableContainers, nullptr, nullptr);
    CFRelease(data);
    if (record == nullptr || CFGetTypeID(record) != CFDictionaryGetTypeID()) {
        errx(1, "invalid account record: %s", path);
    }
    return (CFMutableDictionaryRef)record;
}

static void save_shell(const char *name, const char *shell) {
    char path[PATH_MAX];
    if (name[0] == '.' || strchr(name, '/') != nullptr ||
        snprintf(path, sizeof(path), "%s/%s.plist", users, name) >= (int)sizeof(path)) {
        errx(1, "invalid account name");
    }
    CFMutableDictionaryRef record = read_record(path);
    CFStringRef value = CFStringCreateWithCString(nullptr, shell, kCFStringEncodingUTF8);
    if (value == nullptr) {
        errx(1, "invalid shell path");
    }
    CFArrayRef values = CFArrayCreate(nullptr, (const void **)&value, 1, &kCFTypeArrayCallBacks);
    CFDictionarySetValue(record, CFSTR("shell"), values);
    CFRelease(values);
    CFRelease(value);
    CFDataRef data = CFPropertyListCreateData(nullptr, record, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    CFRelease(record);
    if (data == nullptr) {
        errx(1, "cannot encode %s", path);
    }
    char temporary[PATH_MAX];
    snprintf(temporary, sizeof(temporary), "%s/.chsh.XXXXXX", users);
    int fd = mkstemp(temporary);
    if (fd < 0) {
        err(1, "%s", users);
    }
    int error = 0;
    if (fchown(fd, 0, 0) != 0 || fchmod(fd, 0600) != 0) {
        error = errno;
    } else {
        ssize_t count = write(fd, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data));
        if (count != CFDataGetLength(data)) {
            error = count < 0 ? errno : EIO;
        }
    }
    CFRelease(data);
    if (close(fd) != 0 && error == 0) {
        error = errno;
    }
    if (error != 0 || rename(temporary, path) != 0) {
        error = error != 0 ? error : errno;
        unlink(temporary);
        errx(1, "%s: %s", path, strerror(error));
    }
}

int main(int argc, char **argv) {
    const char *shell = nullptr;
    int option;
    while ((option = getopt(argc, argv, "s:")) != -1) {
        if (option != 's') {
            return 1;
        }
        shell = optarg;
    }
    if (argc - optind > 1) {
        errx(1, "usage: chsh [-s shell] [user]");
    }
    uid_t uid = getuid();
    const struct passwd *user = optind < argc ? getpwnam(argv[optind]) : getpwuid(uid);
    if (user == nullptr) {
        errx(1, "unknown user");
    }
    if (uid != 0 && uid != user->pw_uid) {
        errx(1, "permission denied");
    }
    char *line = nullptr;
    if (shell == nullptr) {
        printf("New shell [%s]: ", user->pw_shell);
        fflush(stdout);
        size_t size = 0;
        if (getline(&line, &size, stdin) < 0) {
            return 1;
        }
        line[strcspn(line, "\r\n")] = '\0';
        shell = *line != '\0' ? line : user->pw_shell;
    }
    if (shell[0] != '/' || strpbrk(shell, ":\r\n") != nullptr) {
        errx(1, "invalid shell: %s", shell);
    }
    if (uid != 0) {
        check_shells(user->pw_shell, shell);
    }
    struct stat info;
    if (stat(shell, &info) != 0 || access(shell, X_OK) != 0) {
        err(1, "%s", shell);
    }
    if (!S_ISREG(info.st_mode)) {
        errx(1, "%s is not a regular file", shell);
    }
    if (strcmp(user->pw_shell, shell) != 0) {
        save_shell(user->pw_name, shell);
    }
    free(line);
    return 0;
}
