#pragma once

#include <signal.h>

// Runs in place of every handler of the program.
void darwin_signal_arrives(int sig, siginfo_t *info, void *context);
