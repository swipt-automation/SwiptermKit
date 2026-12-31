#pragma once

// Named semaphores. XNU lets no other process take the descriptor of one, so that a forked child could not have those
// of its parent. These are shared files instead, which only the container can find.

// Forgets what the program used. No other thread may run.
void semaphores_reset(void);
