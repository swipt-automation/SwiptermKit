#include "runner/process/threads.h"

#include "runner/process/handlers.h"
#include "runner/process/process.h"
#include "runner/shim.h"
#include "shared/gate.h"
#ifdef DARWIN_WORKER
#include "worker/glue.h"
#include "worker/jit.h"
#include "worker/shim.h"
#include "worker/stdio.h"
#include "worker/threads.h"
#endif

#include <pthread.h>

static pthread_key_t gate_key;

static void store(darwin_gate *gate) {
    pthread_setspecific(gate_key, gate);
}

static bool cancel(void) {
    int state;
    pthread_testcancel();
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &state);
    pthread_setcancelstate(state, nullptr);
    return state == PTHREAD_CANCEL_DISABLE;
}

static void thread_exits(void *gate) {
#ifdef DARWIN_WORKER
    guest_thread *thread = ((darwin_gate *)gate)->record;
    if (thread) {
        // Destructors of the program need it.
        store(gate);
        thread_ended(thread);
        pthread_setspecific(gate_key, nullptr);
    }
#endif
    darwin_gate_destroy(gate);
}

#ifdef DARWIN_WORKER
static void follow_up(void) {
    stdio_reopened();
    jit_watch_pressure();
}
#endif

int darwin_threads_init(void) {
    static const darwin_gate_hooks hooks = {
        .store = store,
        .cancel = cancel,
        .system_call = darwin_system_call_make,
#ifdef DARWIN_WORKER
        .follow_up = follow_up,
        .arrive = glue_signal,
#else
        .arrive = darwin_signal_arrives,
#endif
    };

    int error = pthread_key_create(&gate_key, thread_exits);
    if (!error) {
        darwin_gate_init(gate_key, &hooks);
        error = darwin_faults_start();
    }
    return error;
}

static int shim_pthread_setcancelstate(int state, int *old) {
    int error = pthread_setcancelstate(state, old);
    darwin_gate *gate = darwin_gate_current();
    if (!error && gate) {
        gate->cancel_disabled = state == PTHREAD_CANCEL_DISABLE;
        // darwin_gate_cancel stores `canceled` before it looks, so that either thread sees what the other did.
        atomic_thread_fence(memory_order_seq_cst);
    }
    return error;
}
DARWIN_SHIM(pthread_setcancelstate)

static int shim_pthread_cancel(pthread_t thread) {
#ifdef DARWIN_WORKER
    thread = thread_native(thread);
#endif
    mach_port_t port = pthread_mach_thread_np(thread);
    darwin_gate_cancel(port, DARWIN_CANCEL_BEGINS);
    int error = pthread_cancel(thread);
    darwin_gate_cancel(port, error ? DARWIN_CANCEL_FAILED : DARWIN_CANCEL_SUCCEEDED);
    return error;
}
DARWIN_SHIM(pthread_cancel)
