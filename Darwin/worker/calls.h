#pragma once

#include "shared/common.h"

typedef struct {
    void *function;
    uintptr_t arguments[5];
    uintptr_t result;
} call_frame;

typedef enum : uint32_t {
    CALLS_INITIALIZERS,
    CALLS_MAIN,
    CALLS_MAIN_RETURNED,
    CALLS_EXIT,
} calls_phase;

typedef struct exit_handler {
    struct exit_handler *next;
    void (*function)(void *);
    void *argument;
    const void *image;
} exit_handler;

typedef struct atfork_handler {
    struct atfork_handler *next;
    struct atfork_handler *previous;
    void (*prepare)(void);
    void (*parent)(void);
    void (*child)(void);
} atfork_handler;

typedef struct {
    // The images of the program are being loaded.
    bool loading;
    calls_phase phase;
    int status;
    void **initializers;
    size_t initializer_count;
    size_t next_initializer;
    uintptr_t arguments[5];
    void *entry;
    exit_handler *exit_handlers;
    atfork_handler *atfork_first;
    atfork_handler *atfork_last;
} calls_state;

// Fills in the next guest function that glue_calls calls.
void calls_next(call_frame *frame);
void calls_add_initializer(void *function);
void calls_reset(void);
void calls_atfork_prepare(void);
void calls_atfork_parent(void);
void calls_atfork_child(void);

// Runs the handlers of exit(3) and ends the program.
[[noreturn]] void guest_exit(int status);
