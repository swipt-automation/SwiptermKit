#ifndef SWIPTERM_RUNTIME_H
#define SWIPTERM_RUNTIME_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Image

#ifdef __APPLE__
#define IMAGE_SYMBOL(macho, elf) __asm("_" #macho)
#else
#define IMAGE_SYMBOL(macho, elf) __asm(#elf) __attribute__((visibility("hidden")))
#endif

extern const uint8_t image_text_start[] IMAGE_SYMBOL(swipterm_kernel_text_start, __start__kernel_text);
extern const uint8_t image_text_end[] IMAGE_SYMBOL(swipterm_kernel_text_end, __stop__kernel_text);

int image_reset(void);

extern const uint8_t swipterm_modules_start[];
extern const uint8_t swipterm_modules_end[];

// Stack switching

typedef struct thread_context {
    void *host_stack;
    struct runtime_cpu *cpu;
} thread_context_t;

extern _Thread_local thread_context_t swipterm_thread;
extern const uint8_t swipterm_trampoline_start[];
extern const uint8_t swipterm_trampoline_end[];
extern const uint8_t swipterm_host_return_start[];
extern const uint8_t swipterm_host_return_end[];

enum {
    ATTEND_NONE = 0,
    ATTEND_STOP = 1,
    ATTEND_IRQ = 2,
};

// Returns through stack_leave. A null stack keeps the current one.
void stack_enter(void (*entry)(void *argument), void *argument, void *stack, void **host_stack);
_Noreturn void stack_leave(void *host_stack);

uint32_t runtime_attend(void);

#endif
