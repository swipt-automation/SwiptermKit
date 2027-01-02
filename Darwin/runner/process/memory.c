#include "runner/process/process.h"

#include "runner/runtime.h"
#include "shared/gate.h"

#include <TargetConditionals.h>
#include <errno.h>
#include <unistd.h>

// XNU resets both properties on fork and exec, and takes a limit of 0 or less as the default one.
int darwin_memory_init(void) {
#if TARGET_OS_IPHONE
    enum {
        MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES = 2,
        MEMORYSTATUS_CMD_SET_JETSAM_HIGH_WATER_MARK = 5,
    };

    extern int memorystatus_control(uint32_t, int32_t, uint32_t, void *, size_t);

    struct {
        int32_t band;
        uint64_t data;
    } priority = {.band = darwin_runtime.registry->jetsam_band};

    if (memorystatus_control(MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES, getpid(), 0, &priority, sizeof(priority)) != 0 ||
        memorystatus_control(MEMORYSTATUS_CMD_SET_JETSAM_HIGH_WATER_MARK, getpid(), INT32_MAX, nullptr, 0) != 0) {
        return errno;
    }
#endif
    return 0;
}
DARWIN_ENTRY(darwin_memory_init)
