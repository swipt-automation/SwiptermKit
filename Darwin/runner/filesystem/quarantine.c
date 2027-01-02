#include "runner/filesystem/quarantine.h"

#include "runner/filesystem/filesystem.h"
#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/random.h"

#include <errno.h>
#include <string.h>
#include <sys/xattr.h>
#include <time.h>

// What the program chose for its files instead of its own name.
static char program_identifier[DARWIN_QUARANTINE_IDENTIFIER_SIZE];

void darwin_quarantine_set(uint32_t flags, const char *identifier) {
    darwin_self->quarantine = flags;
    strlcpy(program_identifier, identifier, sizeof(program_identifier));
}
DARWIN_ENTRY(darwin_quarantine_set)

uint32_t darwin_quarantine_flags(void) {
    return darwin_self->quarantine;
}
DARWIN_ENTRY(darwin_quarantine_flags)

void darwin_quarantine_identifier(char *identifier, size_t size) {
    strlcpy(identifier, program_identifier[0] != '\0' ? program_identifier : darwin_proc_name(darwin_guest.path), size);
}
DARWIN_ENTRY(darwin_quarantine_identifier)

void darwin_quarantine_created(int fd) {
    uint32_t flags = darwin_self->quarantine;
    if (flags == 0) {
        return;
    }
    char identifier[DARWIN_QUARANTINE_IDENTIFIER_SIZE], label[DARWIN_QUARANTINE_IDENTIFIER_SIZE * 4 + 96];
    darwin_label_writer writer = {.buffer = label, .capacity = sizeof(label)};
    struct timespec now;
    HOST_CALL(clock_gettime(CLOCK_REALTIME, &now));
    HOST_CALL(snprintf(identifier, sizeof(identifier), "%04x;%08llx;", flags, (unsigned long long)now.tv_sec));
    darwin_label_add_string(&writer, identifier);
    darwin_quarantine_identifier(identifier, sizeof(identifier));
    darwin_label_encode(&writer, identifier, strlen(identifier));
    // The event is a random UUID.
    uint16_t event[8];
    HOST_CALL(getentropy(event, sizeof(event)));
    HOST_CALL(snprintf(identifier, sizeof(identifier), ";%04X%04X-%04X-4%03X-%04X-%04X%04X%04X", event[0], event[1],
                       event[2], event[3] & 0xfff, (event[4] & 0x3fff) | 0x8000, event[5], event[6], event[7]));
    darwin_label_add_string(&writer, identifier);
    HOST_CALL(shim_fsetxattr(fd, "com.apple.quarantine", label, writer.length, 0, XATTR_CREATE));
}
