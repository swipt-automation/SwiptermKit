#pragma once

// Returns what the hook of a function of the host jumps to, or null if the host keeps it. It has the arguments of this
// function, in registers and on the stack, and calls the function again with darwin_gate.host_bypass set if the call is
// about a file of the host itself. The gates have to be there already.
void *darwin_host_call_handler(const char *name);
// Finds what belongs to the host. Has to come before the first call of a handler.
void darwin_host_calls_init(void);
