#pragma once

#define SIGNAL_FRAME_SIZE 1280
#define CALL_FRAME_SIZE 64

#ifndef __ASSEMBLER__

#include <signal.h>

// The parts of the runner whose frames lie below those of guest code.
void glue_signal(int number, siginfo_t *info, void *context);
[[noreturn]] void glue_calls(void);
[[noreturn]] void glue_thread(void *(*entry)(void *), void *argument);

#endif
