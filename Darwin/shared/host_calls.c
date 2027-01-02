#include "shared/host_calls.h"

const char *const darwin_host_call_names[DARWIN_HOST_CALL_COUNT] = {
#define NAME(name) #name,
    DARWIN_HOST_CALL_LIST(NAME)
#undef NAME
};

const char *const darwin_host_call_variants[DARWIN_HOST_CALL_VARIANTS] = {
    "%s", "%s$NOCANCEL", "__%s", "__%s_nocancel", "%s$INODE64", "%s64",
};
