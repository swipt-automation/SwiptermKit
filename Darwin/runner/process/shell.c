#include "runner/process/spawn.h"

#include "runner/filesystem/filesystem.h"
#include "runner/process/process.h"
#include "runner/shim.h"
#include "runner/system/environment.h"
#include "shared/allocation.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wordexp.h>

static int shell_wait(pid_t pid) {
    int status;
    while (shim_waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    return status;
}

static int shim_system(const char *command) {
    pthread_testcancel();
    if (!command) {
        return 1;
    }
    struct sigaction ignore = {.sa_handler = SIG_IGN}, interrupt, quit;
    sigaction(SIGINT, &ignore, &interrupt);
    sigaction(SIGQUIT, &ignore, &quit);
    sigset_t previous, child = 0, defaults = 0;
    sigaddset(&child, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &child, &previous);
    if (interrupt.sa_handler != SIG_IGN) {
        sigaddset(&defaults, SIGINT);
    }
    if (quit.sa_handler != SIG_IGN) {
        sigaddset(&defaults, SIGQUIT);
    }
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    posix_spawnattr_setsigdefault(&attributes, &defaults);
    posix_spawnattr_setsigmask(&attributes, &previous);
    char *argv[] = {"sh", "-c", (char *)command, nullptr};
    pid_t pid;
    char **variables = darwin_environment_copy();
    int error = variables ? shim_posix_spawn(&pid, "/bin/sh", nullptr, &attributes, argv, variables) : ENOMEM;
    runtime_free(variables);
    posix_spawnattr_destroy(&attributes);
    int status = error ? 127 << 8 : shell_wait(pid);
    sigaction(SIGINT, &interrupt, nullptr);
    sigaction(SIGQUIT, &quit, nullptr);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    return status;
}
DARWIN_SHIM(system)

typedef struct shell_stream {
    struct shell_stream *next;
    FILE *stream;
    pid_t pid;
} shell_stream;

static shell_stream *shell_streams;

static int pass_file(posix_spawn_file_actions_t *actions, int fd, int target) {
    // A copy to the same number would stay close-on-exec.
    return fd == target ? shim_posix_spawn_file_actions_addinherit_np(actions, fd)
                        : shim_posix_spawn_file_actions_adddup2(actions, fd, target);
}

static int shell_pipe(char *const argv[], bool reading, bool duplex, bool quiet, pid_t *pid) {
    int pair[2];
    if ((duplex ? shim_socketpair(AF_UNIX, SOCK_STREAM, 0, pair) : shim_pipe(pair)) < 0) {
        return -1;
    }
    int parent = pair[reading ? 0 : 1], child = pair[reading ? 1 : 0];
    fcntl(parent, F_SETFD, FD_CLOEXEC);
    fcntl(child, F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    int error = shim_posix_spawn_file_actions_init(&actions);
    if (!error && (reading || duplex)) {
        error = pass_file(&actions, child, STDOUT_FILENO);
    }
    if (!error && (!reading || duplex)) {
        error = pass_file(&actions, child, STDIN_FILENO);
    }
    if (!error && quiet) {
        error = shim_posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    if (!error) {
        char **variables = darwin_environment_copy();
        error = variables ? shim_posix_spawn(pid, "/bin/sh", &actions, nullptr, argv, variables) : ENOMEM;
        runtime_free(variables);
    }
    if (actions) {
        shim_posix_spawn_file_actions_destroy(&actions);
    }
    shim_close(child);
    if (error) {
        shim_close(parent);
        errno = error;
        return -1;
    }
    return parent;
}

static FILE *shim_popen(const char *command, const char *mode) {
    bool duplex = strchr(mode, '+') != nullptr;
    bool reading = *mode == 'r';
    if (!reading && *mode != 'w') {
        errno = EINVAL;
        return nullptr;
    }
    shell_stream *entry = runtime_malloc(sizeof(*entry));
    if (!entry) {
        return nullptr;
    }
    char *argv[] = {"sh", "-c", (char *)command, nullptr};
    int fd = shell_pipe(argv, reading, duplex, false, &entry->pid);
    if (fd < 0) {
        runtime_free(entry);
        return nullptr;
    }
    entry->stream = fdopen(fd, duplex ? "r+" : reading ? "r" : "w");
    if (!entry->stream) {
        int error = errno;
        shim_close(fd);
        shell_wait(entry->pid);
        runtime_free(entry);
        errno = error;
        return nullptr;
    }
    pthread_mutex_lock(&darwin_locks.popen);
    entry->next = shell_streams;
    shell_streams = entry;
    pthread_mutex_unlock(&darwin_locks.popen);
    return entry->stream;
}
DARWIN_SHIM(popen)

static int shim_pclose(FILE *stream) {
    pthread_mutex_lock(&darwin_locks.popen);
    shell_stream **link = &shell_streams;
    while (*link && (*link)->stream != stream) {
        link = &(*link)->next;
    }
    shell_stream *entry = *link;
    if (entry) {
        *link = entry->next;
    }
    pthread_mutex_unlock(&darwin_locks.popen);
    if (!entry) {
        errno = ECHILD;
        return -1;
    }
    pid_t pid = entry->pid;
    runtime_free(entry);
    fclose(stream);
    return shell_wait(pid);
}
DARWIN_SHIM(pclose)

static int words_check(const char *words, int flags) {
    bool pending = false;
    bool single = false;
    bool dual = false;
    for (char c; (c = *words++) != '\0';) {
        bool escaped = pending;
        pending = false;
        switch (c) {
        case '\\':
            pending = !single && !escaped;
            break;
        case '\'':
            single ^= !escaped && !dual;
            break;
        case '"':
            dual ^= !escaped && !single;
            break;
        case '`':
            if (escaped || single) {
                break;
            }
            if ((flags & WRDE_NOCMD) != 0) {
                return WRDE_CMDSUB;
            }
            while ((c = *words++) != '\0' && c != '`') {
                if (c == '\\' && (c = *words++) == '\0') {
                    break;
                }
            }
            if (c == '\0') {
                return WRDE_SYNTAX;
            }
            break;
        case '|':
        case '&':
        case ';':
        case '<':
        case '>':
        case '{':
        case '}':
        case '(':
        case ')':
        case '\n':
            if (!escaped && !single && !dual) {
                return WRDE_BADCHAR;
            }
            break;
        case '$': {
            char open = *words;
            if (escaped || single || (open != '(' && open != '{')) {
                break;
            }
            if (open == '(' && (flags & WRDE_NOCMD) != 0 && words[1] != '(') {
                return WRDE_CMDSUB;
            }
            char close = open == '(' ? ')' : '}';
            int level = 1;
            for (words++; level > 0 && (c = *words++) != '\0';) {
                if (c == '\\' && (c = *words++) == '\0') {
                    break;
                }
                level += c == open ? 1 : c == close ? -1 : 0;
            }
            if (level != 0) {
                return WRDE_SYNTAX;
            }
            break;
        }
        default:
            break;
        }
    }
    return pending || single || dual ? WRDE_SYNTAX : 0;
}

static int shim_wordexp(const char *words, wordexp_t *result, int flags) {
    int error = words_check(words, flags);
    if (error != 0) {
        return error;
    }
    char *argv[] = {"sh",   (flags & WRDE_UNDEF) != 0 ? "-u" : "+u",
                    "-c",   "eval \"set -- $1\" && for word do printf '%s\\0' \"$word\"; done",
                    "sh",   (char *)words,
                    nullptr};
    pid_t pid;
    int fd = shell_pipe(argv, true, false, !(flags & WRDE_SHOWERR), &pid);
    if (fd < 0) {
        return WRDE_NOSPACE;
    }
    char *output = nullptr;
    size_t length = 0;
    size_t capacity = 0;
    for (;;) {
        if (length == capacity) {
            capacity = capacity ? capacity * 2 : 512;
            char *next = runtime_realloc(output, capacity);
            if (!next) {
                error = WRDE_NOSPACE;
                break;
            }
            output = next;
        }
        ssize_t count = read(fd, output + length, capacity - length);
        if (count > 0) {
            length += count;
        } else if (count == 0) {
            break;
        } else if (errno != EINTR) {
            error = WRDE_NOSPACE;
            break;
        }
    }
    shim_close(fd);
    int status = shell_wait(pid);
    if (error || !WIFEXITED(status) || WEXITSTATUS(status)) {
        runtime_free(output);
        return error ? error : (flags & WRDE_UNDEF) ? WRDE_BADVAL : WRDE_SYNTAX;
    }
    size_t offset = (flags & WRDE_DOOFFS) != 0 ? result->we_offs : 0;
    size_t kept = (flags & WRDE_APPEND) != 0 ? result->we_wordc : 0;
    size_t kept_bytes = 0;
    for (size_t index = 0; index < kept; ++index) {
        kept_bytes += strlen(result->we_wordv[offset + index]) + 1;
    }
    size_t added = 0;
    for (size_t index = 0; index < length; ++index) {
        added += output[index] == '\0';
    }
    size_t slots = offset + kept + added + 1;
    char **vector = runtime_malloc(slots * sizeof(char *) + kept_bytes + length);
    if (vector == nullptr) {
        runtime_free(output);
        return WRDE_NOSPACE;
    }
    char *strings = (char *)(vector + slots);
    memset(vector, 0, offset * sizeof(char *));
    for (size_t index = 0; index < kept; ++index) {
        size_t size = strlen(result->we_wordv[offset + index]) + 1;
        memcpy(strings, result->we_wordv[offset + index], size);
        vector[offset + index] = strings;
        strings += size;
    }
    memcpy(strings, output, length);
    runtime_free(output);
    for (size_t index = 0; index < added; ++index) {
        vector[offset + kept + index] = strings;
        strings += strlen(strings) + 1;
    }
    vector[slots - 1] = nullptr;
    if ((flags & (WRDE_APPEND | WRDE_REUSE)) != 0) {
        runtime_free(result->we_wordv);
    }
    result->we_wordv = vector;
    result->we_wordc = kept + added;
    return 0;
}
DARWIN_SHIM(wordexp)

static void shim_wordfree(wordexp_t *result) {
    if (result == nullptr) {
        return;
    }
    runtime_free(result->we_wordv);
    result->we_wordv = nullptr;
    result->we_wordc = 0;
}
DARWIN_SHIM(wordfree)
