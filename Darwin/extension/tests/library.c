#include <sys/types.h>
#include <unistd.h>

pid_t constructor_child = -1;

__attribute__((constructor)) static void split(void) {
    constructor_child = fork();
}
