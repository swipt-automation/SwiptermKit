#pragma once

#include "shared/volume.h"

#include <dispatch/dispatch.h>

typedef struct darwin_watch darwin_watch;

// Calls `changed` on the queue after any of `events`, which are NOTE_* flags. No call follows after the watch stopped,
// which has to happen on the queue as well.
darwin_watch *darwin_watch_start(const darwin_node *node, uint32_t events, dispatch_queue_t queue,
                                 void (^changed)(uint32_t events));
void darwin_watch_stop(darwin_watch *watch);
