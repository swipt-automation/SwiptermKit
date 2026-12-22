#include "control/crash.h"

// mach_exception_raise_identity_protected (mach_exc.defs). A spawned task inherits
// its parent's exception ports, but its crash reporting preference starts enabled.
static void receive_crash(mach_port_t port, pid_t owner) {
    struct {
        mach_msg_base_t message;
        mach_msg_port_descriptor_t token;
        NDR_record_t ndr;
        uint64_t thread;
        exception_type_t exception;
        mach_msg_type_number_t count;
        int64_t code[2];
        mach_msg_trailer_t trailer;
    } request;

    mach_msg_header_t *header = &request.message.header;
    if (mach_msg(header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(request), port, 0, MACH_PORT_NULL)) {
        return;
    }
    if (header->msgh_id != 2408 || header->msgh_size != offsetof(typeof(request), trailer) ||
        !(header->msgh_bits & MACH_MSGH_BITS_COMPLEX) || request.message.body.msgh_descriptor_count != 1 ||
        MACH_MSGH_BITS_REMOTE(header->msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE ||
        request.token.type != MACH_MSG_PORT_DESCRIPTOR || request.exception != EXC_CRASH) {
        mach_msg_destroy(header);
        return;
    }
    kern_return_t result = KERN_FAILURE;
    mach_port_t name;
    if (task_identity_token_get_task_port(request.token.name, TASK_FLAVOR_NAME, &name) == KERN_SUCCESS) {
        int pid;
        if (pid_for_task(name, &pid) == KERN_SUCCESS && pid == owner) {
            result = KERN_SUCCESS;
        }
        mach_port_deallocate(mach_task_self(), name);
    }
    mig_reply_error_t reply = {
        .Head = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                 .msgh_size = sizeof(reply),
                 .msgh_remote_port = header->msgh_remote_port,
                 .msgh_id = header->msgh_id + 100},
        .NDR = NDR_record,
        .RetCode = result,
    };
    header->msgh_remote_port = MACH_PORT_NULL;
    mach_msg_destroy(header);
    if (mach_msg_send(&reply.Head) != MACH_MSG_SUCCESS) {
        mach_msg_destroy(&reply.Head);
    }
}

dispatch_source_t darwin_crash_receiver(pid_t owner, mach_port_t *port) {
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    mach_port_t receiver;
    if (mach_port_construct(mach_task_self(), &options, 0, &receiver) != KERN_SUCCESS) {
        return nullptr;
    }
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, receiver, 0, nullptr);
    dispatch_source_set_event_handler(source, ^{ receive_crash(receiver, owner); });
    dispatch_source_set_cancel_handler(source, ^{ mach_port_destruct(mach_task_self(), receiver, -1, 0); });
    dispatch_activate(source);
    *port = receiver;
    return source;
}
