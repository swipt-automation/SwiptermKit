#import "darwin_storage.h"
#include <crt_externs.h>
#include <errno.h>
#include <spawn.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

static int archive_tool(darwin_container *container, NSString *source, NSString *volume, uint64_t *size) {
    NSString *tool = [@(container->runner_path).stringByDeletingLastPathComponent stringByAppendingPathComponent:@"7zz"];
    NSString *output = volume ? [@"-o" stringByAppendingString:volume] : @"-slt";
    char *argv[] = {(char *)tool.fileSystemRepresentation, volume ? "x" : "l", "-bsp0", volume ? "-bso0" : "-sns",
                    "-p-", "-y", (char *)output.fileSystemRepresentation, (char *)source.fileSystemRepresentation, NULL};
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    int pipefd[2] = {-1, -1};
    int result = 0;
    if (size) {
        if (pipe(pipefd)) result = errno;
        if (!result) result = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    }
    pid_t child;
    if (!result) result = posix_spawn(&child, argv[0], &actions, &attributes, argv, *_NSGetEnviron());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    if (size && !result) {
        close(pipefd[1]);
        FILE *reader = fdopen(pipefd[0], "r");
        if (reader) {
            bool listing = false;
            char *line = NULL;
            size_t capacity = 0;
            while (getline(&line, &capacity, reader) >= 0) {
                if (result) continue;
                if (!listing) {
                    // The HFS handler exposes raw private directories and hard-link placeholders.
                    if (!strcmp(line, "Type = HFS\n")) result = ENOTSUP;
                    if (!strcmp(line, "----------\n")) listing = true;
                    continue;
                }
                if (!strcmp(line, "Alternate Stream = +\n") ||
                    (!strncmp(line, "Links = ", 8) && strtoull(line + 8, NULL, 10) > 1)) {
                    result = ENOTSUP;
                } else if (!strncmp(line, "Size = ", 7) && line[7] != '\n') {
                    errno = 0;
                    char *end;
                    uint64_t length = strtoull(line + 7, &end, 10);
                    if (errno || end == line + 7 || *end != '\n') result = EINVAL;
                    else if (__builtin_add_overflow(*size, length, size)) result = EFBIG;
                }
            }
            free(line);
            if (!result && !listing) result = EINVAL;
            if (ferror(reader)) result = EIO;
            fclose(reader);
        } else {
            result = errno;
            close(pipefd[0]);
        }
    } else if (result) {
        if (size && pipefd[0] >= 0) {
            close(pipefd[0]);
            close(pipefd[1]);
        }
        return result;
    }
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) return errno;
    }
    return result ?: (status ? EIO : 0);
}

int darwin_image_extract(darwin_container *container, NSString *source, NSString *volume) {
    uint64_t size = 0;
    int code = archive_tool(container, source, nil, &size);
    if (code) return code;
    struct statfs fs;
    if (statfs(volume.stringByDeletingLastPathComponent.fileSystemRepresentation, &fs)) return errno;
    if (size > fs.f_bavail * fs.f_bsize) return ENOSPC;
    code = archive_tool(container, source, volume, NULL);
    if (code) return code;
    NSFileManager *manager = NSFileManager.defaultManager;
    NSArray *paths = [manager subpathsOfDirectoryAtPath:volume error:NULL];
    if (!paths.count) return EINVAL;
    NSString *prefix = [volume stringByAppendingString:@"/"];
    for (NSString *relative in paths) {
        NSString *path = [volume stringByAppendingPathComponent:relative];
        struct stat info;
        if (lstat(path.fileSystemRepresentation, &info)) return errno;
        if (S_ISLNK(info.st_mode)) {
            NSString *link = [manager destinationOfSymbolicLinkAtPath:path error:NULL];
            char target[PATH_MAX];
            if (!link || link.isAbsolutePath || !realpath(path.fileSystemRepresentation, target) ||
                ![@(target) hasPrefix:prefix]) return EINVAL;
        } else if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) {
            return EINVAL;
        }
    }
    return 0;
}
