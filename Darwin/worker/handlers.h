#pragma once

#include "worker/signals.h"

bool signal_enter(int number, siginfo_t *info, void *context, signal_frame *frame);

// Starts the thread that receives the events of the broker.
int signals_init(void);
[[noreturn]] void signals_abort(void);
void signals_leave_alternate_stack(void);
