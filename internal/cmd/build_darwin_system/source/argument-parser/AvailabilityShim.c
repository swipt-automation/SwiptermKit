// Swift 6 guards back-deployed runtime hooks (swift_willThrowTypedImpl) with this standard library function, which the
// Swift 5.9 runtime of iOS 17 lacks. Every check that survives to runtime targets a release newer than the deployment
// target, which that runtime never reports.
#include <stdbool.h>
#include <stdint.h>

__attribute__((visibility("hidden"))) bool
is_os_version_at_least(intptr_t major, intptr_t minor, intptr_t patch, intptr_t variant_major, intptr_t variant_minor,
                       intptr_t variant_patch) __asm__("_$ss042_stdlib_isOSVersionAtLeastOrVariantVersiondE0yBi1_Bw_BwBwBwBwBwtF");

bool is_os_version_at_least(intptr_t major, intptr_t minor, intptr_t patch, intptr_t variant_major,
                            intptr_t variant_minor, intptr_t variant_patch) {
    (void)major, (void)minor, (void)patch, (void)variant_major, (void)variant_minor, (void)variant_patch;
    return false;
}
