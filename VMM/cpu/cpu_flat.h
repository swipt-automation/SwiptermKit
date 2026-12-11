#ifndef VMM_CPU_CPU_FLAT_H
#define VMM_CPU_CPU_FLAT_H

#include "cpu.h"

// The flat core runs user-mode A64 code of the calling process in place: guest addresses are host addresses and
// memory accesses go straight to them, so a guest access that faults raises the host signal in the core.

// Provided by the embedder: whether the 4 KiB page at `va_page` holds code the core may run. Execution leaving such
// pages stops the core with a synchronous exit whose `far` is the target.
bool cpu_flat_code(uint64_t va_page);

vcpu_t *cpu_flat_create(void);
void cpu_flat_destroy(vcpu_t *cpu);
// Runs from `cpu->pc` until an exit or `stop_requested`. FPCR, FPSR, TPIDR_EL0 and TPIDRRO_EL0 are the thread's own.
void cpu_flat_run(vcpu_t *cpu);
// Drops what the core decoded from [start, start + size) before code there changes or goes away.
void cpu_flat_invalidate(uint64_t start, uint64_t size);

// The guest address of the instruction that a fault at host `pc` with general registers `x` happened in, or 0 when the
// fault is not on guest memory of a running core.
uint64_t cpu_flat_fault_pc(const vcpu_t *cpu, uintptr_t pc, const uint64_t x[29]);

#endif
