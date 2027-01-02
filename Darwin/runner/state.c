#include "runner/state.h"

#include "shared/allocation.h"
#include "shared/gate.h"

darwin_thread_state *darwin_state_current(void) {
    darwin_gate *gate = darwin_gate_current() ?: gate_create();
    if (!gate->state) {
        gate->state = process_calloc(1, sizeof(darwin_thread_state));
    }
    return gate->state;
}
DARWIN_ENTRY(darwin_state_current)
