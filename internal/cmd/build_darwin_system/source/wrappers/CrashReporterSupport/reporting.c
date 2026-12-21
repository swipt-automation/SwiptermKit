#include <stdint.h>

#include "swipterm.h"

// CrashReporterSupport on macOS uses version 7 of __crash_info. The process
// opt-out byte follows the other annotations at offset 0x140.
static struct {
    uint64_t version;
    uint8_t annotations[0x140 - sizeof(uint64_t)];
    volatile uint8_t disabled;
} crash_info __attribute__((section("__DATA,__crash_info"))) = {.version = 7};

SWIPTERM_EXPORT int CRDisableCrashReporting(void) {
    crash_info.disabled = 1;
    return 0;
}

SWIPTERM_EXPORT int CREnableCrashReporting(void) {
    crash_info.disabled = 0;
    return 0;
}
