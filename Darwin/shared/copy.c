#include "shared/copy.h"

#include "shared/allocation.h"
#include "shared/registry.h"

#include <mach/arm/thread_status.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>
#include <sys/ioccom.h>
#include <sys/param.h>

extern const char copy_begin[], copy_end[];

bool copyin_string(const char *user, char *text, size_t capacity) {
    if (!copy_finish(copy_string(user, text, capacity))) {
        return false;
    }
    if (strnlen(text, capacity) == capacity) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

void *copyin_memory(const void *user, size_t size) {
    char *data = size < SIZE_MAX ? runtime_malloc(size + 1) : nullptr;
    if (!data) {
        errno = ENOMEM;
        return nullptr;
    }
    if (!copyin(user, data, size)) {
        runtime_free(data);
        return nullptr;
    }
    data[size] = '\0';
    return data;
}

char *copyin_text(const char *user) {
    char *text = nullptr;
    size_t capacity = 64, length = 0;
    for (;;) {
        text = runtime_reallocf(text, capacity);
        if (!text) {
            errno = ENOMEM;
            return nullptr;
        }
        if (copyin_string(user + length, text + length, capacity - length)) {
            return text;
        }
        if (errno != ENAMETOOLONG) {
            runtime_free(text);
            return nullptr;
        }
        length = capacity;
        capacity *= 2;
    }
}

// Where XNU copies the argument too (xnu-12377.1.9, bsd/kern/sys_generic.c, ioctl).
int copy_ioctl(unsigned long request, void *argument, int (^perform)(void *argument)) {
    size_t size = IOCPARM_LEN(request);
    if (!(request & IOC_INOUT) || !size) {
        return perform(argument);
    }
    _Alignas(max_align_t) char data[size];
    if (!(request & IOC_IN)) {
        memset(data, 0, size);
    } else if (!copyin(argument, data, size)) {
        return -1;
    }
    int result = perform(data);
    return result < 0 || !(request & IOC_OUT) || copyout(data, argument, size) ? result : -1;
}

int copy_poll(struct pollfd *files, nfds_t count, int (^perform)(struct pollfd *files)) {
    size_t size = count * sizeof(*files);
    struct pollfd *copy = copyin_memory(files, size);
    if (!copy) {
        return -1;
    }
    int result = perform(copy);
    if (result >= 0 && !copyout(copy, files, size)) {
        result = -1;
    }
    int saved = errno;
    runtime_free(copy);
    errno = saved;
    return result;
}

int copy_select(int count, fd_set *reading, fd_set *writing, fd_set *failing,
                int (^perform)(int count, fd_set *reading, fd_set *writing, fd_set *failing)) {
    if (count < 0) {
        errno = EINVAL;
        return -1;
    }
    if (count == 0) {
        return perform(0, nullptr, nullptr, nullptr);
    }
    // XNU takes no more than there can be (xnu-12377.1.9, bsd/kern/sys_generic.c, select_internal).
    count = MIN(count, DARWIN_MAX_FILES);
    size_t words = howmany((size_t)count, NFDBITS), size = words * sizeof(fd_mask);
    fd_mask data[3][words];
    fd_set *users[] = {reading, writing, failing}, *copies[3];
    for (size_t index = 0; index < 3; ++index) {
        copies[index] = users[index] ? (fd_set *)data[index] : nullptr;
        if (users[index] && !copyin(users[index], data[index], size)) {
            return -1;
        }
    }
    int result = perform(count, copies[0], copies[1], copies[2]);
    for (size_t index = 0; result >= 0 && index < 3; ++index) {
        if (users[index] && !copyout(data[index], users[index], size)) {
            result = -1;
        }
    }
    return result;
}

bool copy_recover(int number, const siginfo_t *info, ucontext_t *context) {
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
    uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(*state);
    if (pc < (uintptr_t)copy_begin || pc >= (uintptr_t)copy_end) {
        return false;
    }
    copy_fault fault = {
        .number = (uint32_t)number,
        .code = (uint32_t)info->si_code,
        .syndrome = context->uc_mcontext->__es.__esr,
        .address = (uintptr_t)info->si_addr,
    };
    static_assert(sizeof(fault) == 2 * sizeof(state->__x[0]));
    memcpy(state->__x, &fault, sizeof(fault));
    // The functions there keep no frame.
    arm_thread_state64_set_pc_fptr(*state, (void *)arm_thread_state64_get_lr(*state));
    return true;
}
