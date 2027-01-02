// The transactions of launchd: a job whose definition has EnableTransactions is idle without any, and launchd then ends
// it at once. The count is in the registry, where the host looks at it.
#include "runner/services/transactions.h"

#include "runner/runtime.h"
#include "runner/services/xpc_connection.h"
#include "runner/shim.h"
#include "shared/allocation.h"

#include <objc/runtime.h>
#include <os/object.h>
#include <stdlib.h>
#include <string.h>

extern bool xpc_dictionary_expects_reply(xpc_object_t dictionary);

typedef struct {
    char *name;
    // The child that fork(2) made has the objects, but no transactions of its own.
    const darwin_slot *owner;
} transaction;

static const char transaction_key;

static void transaction_begin(void) {
    ++darwin_self->transactions;
}
DARWIN_SHIM_AS(xpc_transaction_begin, transaction_begin)
DARWIN_SHIM_AS(_vproc_transaction_begin, transaction_begin)

static void transaction_end(void) {
    uint32_t count = darwin_self->transactions;
    while (count && !atomic_compare_exchange_weak(&darwin_self->transactions, &count, count - 1)) {}
}
DARWIN_SHIM_AS(xpc_transaction_end, transaction_end)
DARWIN_SHIM_AS(_vproc_transaction_end, transaction_end)

static void *shim_vproc_transaction_begin(void *process) {
    (void)process;
    transaction_begin();
    return nullptr;
}
DARWIN_SHIM(vproc_transaction_begin)

static void shim_vproc_transaction_end(void *process, void *handle) {
    (void)process;
    (void)handle;
    transaction_end();
}
DARWIN_SHIM(vproc_transaction_end)

static size_t shim__vproc_transaction_count(void) {
    return darwin_self->transactions;
}
DARWIN_SHIM(_vproc_transaction_count)

static void transaction_free(void *data) {
    transaction *ended = data;
    if (ended->owner == darwin_self) {
        transaction_end();
    }
    process_free(ended->name);
    process_free(ended);
}

static id shim_os_transaction_create(const char *name) {
    transaction *created = process_malloc(sizeof(*created));
    *created = (transaction){process_strdup(name ?: ""), darwin_self};
    transaction_begin();
    return darwin_attachment_create(created, transaction_free);
}
DARWIN_SHIM(os_transaction_create)

static const char *shim_os_transaction_get_description(id object) {
    return ((const transaction *)darwin_attachment_data(object))->name;
}
DARWIN_SHIM(os_transaction_get_description)

static char *shim_os_transaction_copy_description(id object) {
    return guest_strdup(shim_os_transaction_get_description(object));
}
DARWIN_SHIM(os_transaction_copy_description)

static void shim_os_transaction_needs_more_time(id object) {
    (void)object;
}
DARWIN_SHIM(os_transaction_needs_more_time)

// MARK: - Requests

void darwin_transaction_attach(xpc_object_t request) {
    if (darwin_self->service && xpc_get_type(request) == XPC_TYPE_DICTIONARY && xpc_dictionary_expects_reply(request)) {
        id object = shim_os_transaction_create("xpc");
        objc_setAssociatedObject((id)request, &transaction_key, object, OBJC_ASSOCIATION_RETAIN);
        os_release(object);
    }
}

static xpc_object_t shim_xpc_dictionary_create_reply(xpc_object_t request) {
    xpc_object_t reply = xpc_dictionary_create_reply(request);
    id object = reply ? objc_getAssociatedObject((id)request, &transaction_key) : nil;
    if (object) {
        objc_setAssociatedObject((id)reply, &transaction_key, object, OBJC_ASSOCIATION_RETAIN);
        objc_setAssociatedObject((id)request, &transaction_key, nil, OBJC_ASSOCIATION_RETAIN);
    }
    return reply;
}
DARWIN_SHIM(xpc_dictionary_create_reply)
