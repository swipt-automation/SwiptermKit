#include "runner/kernel.h"

#include "runner/filesystem/filesystem.h"
#include "runner/runtime.h"
#include "runner/system/environment.h"
#include "shared/gate.h"

#include <limits.h>

darwin_container darwin_runtime;
DARWIN_UNGATED(darwin_runtime)
darwin_slot *darwin_self;
DARWIN_UNGATED(darwin_self)
#ifdef DARWIN_WORKER
__attribute__((section("__GUEST,__bss")))
#endif
darwin_program darwin_guest;
DARWIN_UNGATED(darwin_guest)
char **darwin_host_env;
DARWIN_UNGATED(darwin_host_env)
char darwin_host_temporary[PATH_MAX];
DARWIN_UNGATED(darwin_host_temporary)
char darwin_host_bundle[PATH_MAX];
DARWIN_UNGATED(darwin_host_bundle)

struct darwin_kernel_locks darwin_kernel_locks;
