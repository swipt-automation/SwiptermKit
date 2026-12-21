#include "darwin_internal.h"

#include <Security/SecBase.h>
#include <TargetConditionals.h>
#include <fcntl.h>
#include <unistd.h>

#define SECURITY_FRAMEWORK "/System/Library/Frameworks/Security.framework/Versions/A/Security"

// There is no desktop keychain in a container. Never subscribe guest callbacks to host keychain changes.
static OSStatus keychain_add_callback(void *, uint32_t, void *) {
    return errSecUnimplemented;
}
DARWIN_OVERRIDE(SECURITY_FRAMEWORK, "_SecKeychainAddCallback", .address = keychain_add_callback)

static OSStatus keychain_remove_callback(void *) {
    return errSecUnimplemented;
}
DARWIN_OVERRIDE(SECURITY_FRAMEWORK, "_SecKeychainRemoveCallback", .address = keychain_remove_callback)

#if TARGET_OS_IPHONE
// iOS has no desktop login session. On macOS the asset tools need the actual
// session attributes to select how they start the Interface Builder service.
static OSStatus session_get_info(uint32_t requested, uint32_t *identifier, uint32_t *attributes) {
    enum { session_has_tty = 0x20, invalid_session = -60500 };
    uint32_t session = (uint32_t)getsid(0);
    if (requested != UINT32_MAX && requested != session) {
        return invalid_session;
    }
    if (identifier != nullptr) {
        *identifier = session;
    }
    if (attributes != nullptr) {
        int tty = open("/dev/tty", O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        *attributes = tty >= 0 ? session_has_tty : 0;
        if (tty >= 0) {
            close(tty);
        }
    }
    return errSecSuccess;
}
DARWIN_OVERRIDE(SECURITY_FRAMEWORK, "_SessionGetInfo", .address = session_get_info)
#endif
