#pragma once

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/select.h>
#include <sys/ucontext.h>
#include <sys/uio.h>

// How the kernel layer reaches memory that a program names, which may not be there. Whatever else faults in the layer
// is a mistake of the runtime.

typedef struct {
    // 0 when nothing faulted.
    uint32_t number : 8;
    uint32_t code : 24;
    uint32_t syndrome;
    uintptr_t address;
} copy_fault;

copy_fault copy_bytes(const void *from, void *to, size_t size);
copy_fault copy_zeros(void *to, size_t size);
// Stops after the terminator.
copy_fault copy_string(const char *from, char *to, size_t capacity);
// Single accesses that synchronize, of 1 << `scale` bytes.
copy_fault copy_acquire(const void *from, uint64_t *value, unsigned scale);
copy_fault copy_release(uint64_t value, void *to, unsigned scale);

static inline bool copy_finish(copy_fault fault) {
    if (fault.number) {
        errno = EFAULT;
    }
    return !fault.number;
}

// These fail with EFAULT. Memory of the runtime is as good as that of the program.
static inline bool copyin(const void *user, void *data, size_t size) {
    return copy_finish(copy_bytes(user, data, size));
}

static inline bool copyout(const void *data, void *user, size_t size) {
    return copy_finish(copy_bytes(data, user, size));
}

static inline bool copyout_zeros(void *user, size_t size) {
    return copy_finish(copy_zeros(user, size));
}

// Fails with ENAMETOOLONG when the string and its terminator take more than `capacity`.
bool copyin_string(const char *user, char *text, size_t capacity);
// Allocate what they return. An array has a terminator of its own.
void *copyin_memory(const void *user, size_t size);
char *copyin_text(const char *user);

// Each runs `perform` with copies of what the call names, and copies what that changed back when it succeeds.
int copy_ioctl(unsigned long request, void *argument, int (^perform)(void *argument));
int copy_poll(struct pollfd *files, nfds_t count, int (^perform)(struct pollfd *files));
int copy_select(int count, fd_set *reading, fd_set *writing, fd_set *failing,
                int (^perform)(int count, fd_set *reading, fd_set *writing, fd_set *failing));

// Has the copy fail that `context` stands in. Returns false when it stands somewhere else.
bool copy_recover(int number, const siginfo_t *info, ucontext_t *context);
