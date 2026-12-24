#include "extension/tests/host.h"

#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

// usage: extension_run worker system data path [argument ...]
int main(int argc, char **argv) {
    static host host;
    if (argc < 5) {
        return 64;
    }
    host_open(&host, argv[1], argv[2], argv[3], false);
    pid_t process = host_spawn(&host, (const char *const *)&argv[4], (int[]){0, 1, 2}, false);
    int status = host_wait(&host, process);
    host_close(&host);
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "signal %d\n", WTERMSIG(status));
        return 128 + WTERMSIG(status);
    }
    return WEXITSTATUS(status);
}
