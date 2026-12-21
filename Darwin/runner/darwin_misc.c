#include "darwin_internal.h"

#include <errno.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <utmpx.h>

DARWIN_SHIM_AS(syslog$DARWIN_EXTSN, syslog)

void shim_setutxent(void) {
}
DARWIN_SHIM(setutxent)

void shim_endutxent(void) {
}
DARWIN_SHIM(endutxent)

struct utmpx *shim_getutxent(void) {
    return nullptr;
}
DARWIN_SHIM(getutxent)

int shim_utmpxname(const char *path) {
    (void)path;
    return 1;
}
DARWIN_SHIM(utmpxname)

struct utmpx *shim_getutxline(const struct utmpx *line) {
    (void)line;
    return nullptr;
}
DARWIN_SHIM(getutxline)

struct utmpx *shim_pututxline(const struct utmpx *record) {
    (void)record;
    errno = EPERM;
    return nullptr;
}
DARWIN_SHIM(pututxline)

void shim_setutxent_wtmp(int forward) {
    (void)forward;
}
DARWIN_SHIM(setutxent_wtmp)

void shim_endutxent_wtmp(void) {
}
DARWIN_SHIM(endutxent_wtmp)

struct utmpx *shim_getutxent_wtmp(void) {
    return nullptr;
}
DARWIN_SHIM(getutxent_wtmp)

int shim_wtmpxname(const char *path) {
    (void)path;
    return 1;
}
DARWIN_SHIM(wtmpxname)

struct ttyent *shim_getttynam(const char *name) {
    (void)name;
    return nullptr;
}
DARWIN_SHIM(getttynam)

void *shim__vprocmgr_detach_from_console(unsigned int flags) {
    (void)flags;
    return nullptr;
}
DARWIN_SHIM(_vprocmgr_detach_from_console)

kern_return_t shim_host_kernel_version(host_t host, kernel_version_t version) {
    (void)host;
    strlcpy(version, darwin_identity_current()->kernel_version, sizeof(kernel_version_t));
    return KERN_SUCCESS;
}
DARWIN_SHIM(host_kernel_version)

[[noreturn]] void shim_dyld_stub_binder(void) {
    abort();
}
DARWIN_SHIM(dyld_stub_binder)

// iOS has no LDAP.framework; libcurl asks it for its API version when reporting its own.
int shim_ldap_get_option(void *ld, int option, void *value) {
    (void)ld;
    (void)option;
    (void)value;
    return -1;
}
DARWIN_SHIM(ldap_get_option)
