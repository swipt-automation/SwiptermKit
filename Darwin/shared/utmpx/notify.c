#include "shared/allocation.h"
#include "shared/utmpx/utmpx.h"

#include "shared/registry.h"

#include <notify.h>
#include <stdlib.h>

void darwin_utmpx_notify(darwin_container *container) {
    char *name = darwin_notify_name(container, UTMPX_CHANGE_NOTIFICATION);
    if (name != nullptr) {
        notify_post(name);
        runtime_free(name);
    }
}
