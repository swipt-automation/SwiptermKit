#include "cpu_flat.h"
#include "cpu_internal.h"

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>

enum : uint64_t {
    FLAT_CPACR_FPEN = 3ULL << 20,
    FLAT_CNTKCTL_COUNTERS = 3ULL,
    // RES1 | MSCEn | UCI | SPAN | nTWE | nTWI | UCT | DZE | I | SA0 | C | M
    FLAT_SCTLR = 0x30D00800ULL | (1ULL << 33) | (1ULL << 26) | (1ULL << 23) | (1ULL << 18) | (1ULL << 16) |
                 (1ULL << 15) | (1ULL << 14) | (1ULL << 12) | (1ULL << 4) | (1ULL << 2) | (1ULL << 0),
    FLAT_FSC_TRANSLATION = 0x07,
};

extern const char cpu_fast_end[];
extern const uint32_t cpu_fast_base_offset;

static vmm_machine_t *flat_machine;
static pthread_once_t flat_once = PTHREAD_ONCE_INIT;

static void flat_machine_create(void) {
    flat_machine = calloc(1, sizeof(*flat_machine));
}

vcpu_t *cpu_flat_create(void) {
    pthread_once(&flat_once, flat_machine_create);
    vcpu_t *cpu = NULL;
    if (posix_memalign((void **)&cpu, 64, sizeof(*cpu)) != 0) {
        abort();
    }
    vcpu_init(cpu, flat_machine, 0);
    cpu->user_only = true;
    cpu->el = 0;
    cpu->spsel = 0;
    cpu->daif = 0;
    cpu->sctlr_el1 = FLAT_SCTLR;
    cpu->cpacr_el1 = FLAT_CPACR_FPEN;
    cpu->cntkctl_el1 = FLAT_CNTKCTL_COUNTERS;
    mmu_update_asid_salt(cpu);
    return cpu;
}

void cpu_flat_destroy(vcpu_t *cpu) {
    vcpu_destroy(cpu);
    free(cpu);
}

void cpu_flat_run(vcpu_t *cpu) {
    uint64_t value;
    __asm__ volatile("mrs %0, fpcr" : "=r"(value));
    cpu->fpcr = (uint32_t)value & CPU_FPCR_MASK;
    cpu->fpsr = cpu_hw_read_fpsr() & CPU_FPSR_MASK;
    cpu->fp_host_active = true;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(value));
    cpu->tpidr_el0 = value;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(value));
    cpu->tpidrro_el0 = value;
    cpu->exit.kind = VCPU_EXIT_NONE;
    cpu->excl_valid = false;
    cpu->excl_hva = 0;
    vcpu_run(cpu);
    cpu_hw_write_fpcr(cpu->fpcr & CPU_FPCR_MASK);
    cpu_hw_write_fpsr(cpu->fpsr & CPU_FPSR_MASK);
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(cpu->tpidr_el0));
}

void cpu_flat_invalidate(uint64_t start, uint64_t size) {
    if (flat_machine == NULL || size == 0) {
        return;
    }
    cpu_pa_range_t range = {
        .start = start & ~(uint64_t)VMM_PAGE_MASK,
        .end = (start + size + VMM_PAGE_MASK) & ~(uint64_t)VMM_PAGE_MASK,
    };
    cpu_pool_retire_ranges(flat_machine->cpu_pool, &range, 1);
}

static uint64_t flat_ir_pc(const ir_insn_t *ir) {
    const ir_page_t *pg = (const ir_page_t *)((uintptr_t)ir & ~(uintptr_t)(POOL_SLOT_BYTES - 1U));
    return pg->hva_page + (uint64_t)(ir - pg->insns) * 4U;
}

uint64_t cpu_flat_fault_pc(const vcpu_t *cpu, uintptr_t pc, const uint64_t x[29]) {
    if (pc >= (uintptr_t)cpu_fast_run && pc < (uintptr_t)cpu_fast_end) {
        return x[19] == (uintptr_t)cpu ? flat_ir_pc((const ir_insn_t *)x[20]) : 0;
    }
    return cpu->flat_ir != NULL ? flat_ir_pc(cpu->flat_ir) : 0;
}

uintptr_t cpu_fast_base(void) {
    return (uintptr_t)cpu_fast_run + cpu_fast_base_offset;
}

// MARK: - Identity memory

mmu_translation_t mmu_translate(vcpu_t *cpu, uint64_t va, mmu_access_t access, uint8_t el, uint32_t stages) {
    (void)cpu;
    (void)access;
    (void)el;
    (void)stages;
    return (mmu_translation_t){.pa = va, .ipa = va, .hva = (uintptr_t)va, .ok = true};
}

bool mmu_translate_and_fill(vcpu_t *cpu, uint64_t va, mmu_access_t access, uint8_t el, mmu_translation_t *out,
                            bool *is_device_out) {
    *out = mmu_translate(cpu, va, access, el, 0);
    if (is_device_out != NULL) {
        *is_device_out = false;
    }
    return true;
}

bool mmu_translate_exec(vcpu_t *cpu, uint64_t va_page, uint8_t el, mmu_translation_t *out, bool *cacheable_out) {
    (void)cpu;
    (void)el;
    if (!cpu_flat_code(va_page)) {
        *out = (mmu_translation_t){.fault_fsc = FLAT_FSC_TRANSLATION};
        return false;
    }
    *out = (mmu_translation_t){.pa = va_page, .ipa = va_page, .hva = (uintptr_t)va_page, .ok = true};
    *cacheable_out = true;
    return true;
}

bool mmu_resolve_va_pa(vcpu_t *cpu, uint64_t va_page, uint64_t *pa_out) {
    (void)cpu;
    *pa_out = va_page;
    return true;
}

bool mmu_read_slow_n(vcpu_t *cpu, uint64_t va, uint32_t size, void *out) {
    (void)cpu;
    memcpy(out, (const void *)(uintptr_t)va, size);
    return true;
}

bool mmu_read_pair_64_slow(vcpu_t *cpu, uint64_t va, uint64_t *out1, uint64_t *out2) {
    (void)cpu;
    memcpy(out1, (const void *)(uintptr_t)va, 8);
    memcpy(out2, (const void *)(uintptr_t)(va + 8U), 8);
    return true;
}

bool mmu_write_slow_n(vcpu_t *cpu, uint64_t va, uint32_t size, const void *in) {
    (void)cpu;
    memcpy((void *)(uintptr_t)va, in, size);
    return true;
}

bool mmu_write_pair_64_slow(vcpu_t *cpu, uint64_t va, uint64_t val1, uint64_t val2) {
    (void)cpu;
    memcpy((void *)(uintptr_t)va, &val1, 8);
    memcpy((void *)(uintptr_t)(va + 8U), &val2, 8);
    return true;
}

void mmu_update_asid_salt(vcpu_t *cpu) {
    cpu->tlb_asid_salt = MMU_SALT_GRANULE_16K;
    cpu_ras_rekey(cpu);
}

void mmu_tlbi_all(vcpu_t *cpu) {
    (void)cpu;
}

void mmu_tlbi(vcpu_t *cpu, vmm_tlbi_t op, bool inner_shareable) {
    (void)cpu;
    (void)op;
    (void)inner_shareable;
}

bool mmu_poll_shootdown(vcpu_t *cpu) {
    if (atomic_load_explicit(&cpu->shootdown, memory_order_relaxed) != 0) {
        atomic_store_explicit(&cpu->shootdown, 0, memory_order_seq_cst);
    }
    return false;
}

bool mmu_icache_sync(vcpu_t *cpu) {
    cpu->icache_shootdown_pending = false;
    if (cpu->ivau_epoch == 0) {
        return false;
    }
    cpu_qs_park(cpu);
    cpu_qs_wait(cpu_pool(cpu), cpu, cpu->ivau_epoch);
    cpu->ivau_epoch = 0;
    cpu_qs_unpark(cpu);
    return true;
}

void vcpu_raise_abort(vcpu_t *cpu, uint64_t va, const mmu_translation_t *tr, bool is_write, uint64_t elr,
                      bool fetch) {
    uint32_t fsc = tr != NULL ? tr->fault_fsc : FLAT_FSC_TRANSLATION;
    uint32_t esr = ((fetch ? 0x20U : 0x24U) << 26) | (1U << 25) | (is_write ? 1U << 6 : 0U) | fsc;
    vcpu_raise_exception(cpu, esr, va, elr);
}

// MARK: - Machine

uint64_t vmm_mmio_read(vcpu_t *cpu, uint64_t gpa, uint32_t size) {
    (void)cpu;
    (void)gpa;
    (void)size;
    abort();
}

void vmm_mmio_write(vcpu_t *cpu, uint64_t gpa, uint32_t size, uint64_t val) {
    (void)cpu;
    (void)gpa;
    (void)size;
    (void)val;
    abort();
}

uint64_t vmm_timer_ticks(void) {
    uint64_t ticks;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}

uint64_t vmm_timer_cntvct(const vmm_machine_t *vm) {
    (void)vm;
    return vmm_timer_ticks();
}

void vmm_timer_write(vcpu_t *cpu, uint64_t *reg, uint64_t value) {
    (void)cpu;
    *reg = value;
}

bool vmm_preboot_trap(vcpu_t *cpu) {
    (void)cpu;
    return false;
}

void vmm_handle_psci(vcpu_t *cpu) {
    (void)cpu;
}

void vmm_vcpu_wfi(vcpu_t *cpu) {
    (void)cpu;
    sched_yield();
}

void vmm_vcpu_wfe(vcpu_t *cpu) {
    (void)cpu;
    __asm__ volatile("yield");
}

void vmm_vcpu_sev(vmm_machine_t *vm) {
    (void)vm;
    __asm__ volatile("sev");
}

void vmm_vcpu_wfe_notify_write(vmm_machine_t *vm, uintptr_t hva) {
    (void)vm;
    (void)hva;
}
