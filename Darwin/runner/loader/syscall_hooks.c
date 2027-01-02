#include "runner/loader/syscall_hooks.h"

#include "runner/filesystem/host_calls.h"
#include "shared/common.h"
#include "shared/gate.h"
#include "shared/host_calls.h"
#include "shared/log.h"
#include "shared/mach_vm_compat.h"

#include <dlfcn.h>
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

static_assert(offsetof(darwin_gate, inside) == GATE_INSIDE && sizeof(((darwin_gate *)nullptr)->inside) == 1);
static_assert(offsetof(darwin_gate, serves) == GATE_SERVES && sizeof(((darwin_gate *)nullptr)->serves) == 1);
static_assert(offsetof(darwin_gate, host_bypass) == GATE_HOST_BYPASS &&
              sizeof(((darwin_gate *)nullptr)->host_bypass) == sizeof(uint32_t));
static_assert(sizeof(darwin_syscall_slot) == SYSCALL_SLOT_SIZE);
static_assert(offsetof(darwin_syscall_slot, handler) == SYSCALL_SLOT_HANDLER);
static_assert(offsetof(darwin_syscall_slot, trampoline) == SYSCALL_SLOT_TRAMPOLINE);
static_assert(offsetof(darwin_syscall_slot, target) == SYSCALL_SLOT_TARGET);
static_assert(offsetof(darwin_syscall_slot, syscall_num) == SYSCALL_SLOT_NUMBER);
static_assert(offsetof(darwin_syscall_slot, cancelable) == SYSCALL_SLOT_CANCELABLE);
static_assert(DARWIN_SYSCALL_TRAMPOLINE_SLOTS * DARWIN_SYSCALL_TRAMPOLINE_STRIDE <= DARWIN_PAGE_SIZE);

enum : size_t {
    PATCH_BYTES = 16,
    PATCH_WORDS = PATCH_BYTES / sizeof(uint32_t),
    TRAMPOLINE_WORDS = DARWIN_SYSCALL_TRAMPOLINE_STRIDE / sizeof(uint32_t),
    MAX_HOOK_PAGES = 64,
};

extern const uint32_t darwin_syscall_hook_stubs[DARWIN_SYSCALL_HOOK_SLOTS][4];
extern uint32_t darwin_syscall_trampolines[DARWIN_PAGE_SIZE / sizeof(uint32_t)];
extern kern_return_t darwin_raw_mach_vm_protect(vm_map_t target, mach_vm_address_t address, mach_vm_size_t size,
                                                boolean_t set_maximum, vm_prot_t protection);

_Atomic bool darwin_syscall_hooks_active;
darwin_syscall_slot darwin_syscall_slots[DARWIN_SYSCALL_HOOK_SLOTS];

static size_t hook_slot_count;
static size_t trampoline_count;
static bool targets_discovered;
static _Atomic bool installed;
static pthread_mutex_t install_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    uintptr_t page;
    uintptr_t alias;
} pinned_page;

static uintptr_t strip_code_ptr(const void *ptr) {
    if (!ptr) {
        return 0;
    }
#if __has_feature(ptrauth_calls)
    return (uintptr_t)ptrauth_strip((void *)ptr, ptrauth_key_asia);
#else
    return (uintptr_t)ptr;
#endif
}

static uintptr_t sign_code_ptr(uintptr_t address) {
#if __has_feature(ptrauth_calls)
    return address ? (uintptr_t)ptrauth_sign_unauthenticated((void *)address, ptrauth_key_asia, 0) : 0;
#else
    return address;
#endif
}

static uintptr_t page_base(uintptr_t address) {
    return address & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1);
}

static bool is_non_kernel_wrapper(const char *name) {
    return strcmp(name, "sandbox_extension_issue_file") == 0 ||
           strcmp(name, "sandbox_extension_issue_file_to_process") == 0 ||
           strcmp(name, "sandbox_extension_issue_file_to_process_by_pid") == 0;
}

static int64_t sign_extend(uint32_t value, unsigned bits) {
    uint32_t shift = 32U - bits;
    return (int64_t)((int32_t)(value << shift) >> shift);
}

// Matches libsystem_kernel's BSD syscall stub template: movz x16, #N; svc #0x80; b.lo +...; ...; bl _cerror[_nocancel].
static bool parse_bsd_stub(uintptr_t addr, uintptr_t cerror_addr, uintptr_t cerror_nocancel_addr,
                           uint32_t *syscall_num_out, bool *cancelable_out) {
    const uint32_t *insns = (const uint32_t *)addr;
    if ((insns[0] & 0xffe0001fU) != 0xd2800010U || insns[1] != 0xd4001001U || (insns[2] & 0xff00001fU) != 0x54000003U) {
        return false;
    }
    uint32_t num = (insns[0] >> 5) & 0xffffU;
    for (size_t i = 3; i < 9; ++i) {
        uint32_t w = insns[i];
        if ((w & 0xfc000000U) != 0x94000000U) {
            continue;
        }
        int64_t offset = sign_extend(w & 0x03ffffffU, 26) * 4;
        uintptr_t target = addr + i * sizeof(uint32_t) + (uintptr_t)offset;
        if (target == cerror_addr) {
            *syscall_num_out = num;
            *cancelable_out = true;
            return true;
        }
        if (target == cerror_nocancel_addr) {
            *syscall_num_out = num;
            *cancelable_out = false;
            return true;
        }
        return false;
    }
    return false;
}

static bool emit_word(uint32_t *out, size_t *pos, uint32_t word) {
    if (*pos >= TRAMPOLINE_WORDS) {
        return false;
    }
    out[(*pos)++] = word;
    return true;
}

static bool emit_jump_x16(uint32_t *out, size_t *pos, uintptr_t target) {
    return emit_word(out, pos, 0x58000050U) && // ldr x16, #8
           emit_word(out, pos, 0xd61f0200U) && // br x16
           emit_word(out, pos, (uint32_t)target) && emit_word(out, pos, (uint32_t)(target >> 32));
}

static bool emit_load_reg(uint32_t *out, size_t *pos, uint32_t rd, uintptr_t value) {
    return emit_word(out, pos, 0x58000040U | rd) && // ldr Xd, #8
           emit_word(out, pos, 0x14000003U) &&      // b #12
           emit_word(out, pos, (uint32_t)value) && emit_word(out, pos, (uint32_t)(value >> 32));
}

static bool build_trampoline(uintptr_t target, uint32_t out[TRAMPOLINE_WORDS]) {
    const uint32_t *orig = (const uint32_t *)target;
    size_t pos = 0;
    for (size_t i = 0; i < PATCH_WORDS; ++i) {
        uintptr_t pc = target + i * sizeof(uint32_t);
        uint32_t w = orig[i];
        if ((w & 0x9f000000U) == 0x90000000U) {
            // ADRP Xd, imm
            uint32_t rd = w & 31U;
            uint32_t imm21 = (((w >> 5) & 0x7ffffU) << 2) | ((w >> 29) & 3U);
            uintptr_t page = (pc & ~(uintptr_t)0xfff) + (uintptr_t)(sign_extend(imm21, 21) << 12);
            if (!emit_load_reg(out, &pos, rd, page)) {
                return false;
            }
        } else if ((w & 0x9f000000U) == 0x10000000U) {
            // ADR Xd, imm
            uint32_t rd = w & 31U;
            uint32_t imm21 = (((w >> 5) & 0x7ffffU) << 2) | ((w >> 29) & 3U);
            uintptr_t dest = pc + (uintptr_t)sign_extend(imm21, 21);
            if (!emit_load_reg(out, &pos, rd, dest)) {
                return false;
            }
        } else if ((w & 0xfc000000U) == 0x14000000U) {
            // B target
            uintptr_t dest = pc + (uintptr_t)(sign_extend(w & 0x03ffffffU, 26) * 4);
            if ((dest >= target && dest < target + PATCH_BYTES) || !emit_jump_x16(out, &pos, dest)) {
                return false;
            }
        } else if ((w & 0xfc000000U) == 0x94000000U) {
            // BL target
            uintptr_t dest = pc + (uintptr_t)(sign_extend(w & 0x03ffffffU, 26) * 4);
            if ((dest >= target && dest < target + PATCH_BYTES) || !emit_word(out, &pos, 0x100000beU) || // adr x30, #20
                !emit_jump_x16(out, &pos, dest)) {
                return false;
            }
        } else if ((w & 0x7e000000U) == 0x34000000U) {
            // CBZ / CBNZ Rt, target
            uintptr_t dest = pc + (uintptr_t)(sign_extend((w >> 5) & 0x7ffffU, 19) * 4);
            uint32_t inv = ((w ^ 0x01000000U) & ~0x00ffffe0U) | (5U << 5);
            if ((dest >= target && dest < target + PATCH_BYTES) || !emit_word(out, &pos, inv) ||
                !emit_jump_x16(out, &pos, dest)) {
                return false;
            }
        } else if ((w & 0x7e000000U) == 0x36000000U) {
            // TBZ / TBNZ Rt, #bit, target
            uintptr_t dest = pc + (uintptr_t)(sign_extend((w >> 5) & 0x3fffU, 14) * 4);
            uint32_t inv = ((w ^ 0x01000000U) & ~0x0007ffe0U) | (5U << 5);
            if ((dest >= target && dest < target + PATCH_BYTES) || !emit_word(out, &pos, inv) ||
                !emit_jump_x16(out, &pos, dest)) {
                return false;
            }
        } else if ((w & 0xff000010U) == 0x54000000U) {
            // B.cond target
            uintptr_t dest = pc + (uintptr_t)(sign_extend((w >> 5) & 0x7ffffU, 19) * 4);
            uint32_t inv = ((w ^ 1U) & ~0x00ffffe0U) | (5U << 5);
            if ((dest >= target && dest < target + PATCH_BYTES) || !emit_word(out, &pos, inv) ||
                !emit_jump_x16(out, &pos, dest)) {
                return false;
            }
        } else if ((w & 0x3f000000U) == 0x18000000U) {
            // LDR Wt / Xt / LDRSW Xt / PRFM (literal)
            uint32_t opc = (w >> 30) & 3U;
            if (opc == 3U) {
                if (!emit_word(out, &pos, 0xd503201fU)) { // nop
                    return false;
                }
            } else {
                uintptr_t dest = pc + (uintptr_t)(sign_extend((w >> 5) & 0x7ffffU, 19) * 4);
                uint32_t rt = w & 31U;
                uint32_t load = (opc == 0U ? 0xb9400200U : opc == 1U ? 0xf9400200U : 0xb9800200U) | rt;
                if (!emit_word(out, &pos, 0x58000070U) ||                                // ldr x16, #12
                    !emit_word(out, &pos, load) || !emit_word(out, &pos, 0x14000003U) || // b #12
                    !emit_word(out, &pos, (uint32_t)dest) || !emit_word(out, &pos, (uint32_t)(dest >> 32))) {
                    return false;
                }
            }
        } else if ((w & 0x3f000000U) == 0x1c000000U) {
            return false;
        } else if (!emit_word(out, &pos, w)) {
            return false;
        }
    }
    if (!emit_jump_x16(out, &pos, target + PATCH_BYTES)) {
        return false;
    }
    while (pos < TRAMPOLINE_WORDS) {
        out[pos++] = 0xd503201fU; // nop
    }
    return true;
}

typedef struct {
    uintptr_t target;
    uintptr_t handler;
    uint32_t syscall_num;
    bool cancelable;
    bool is_wrapper;
} discovered_target;

static ssize_t find_discovered(const discovered_target *list, size_t count, uintptr_t target) {
    for (size_t i = 0; i < count; ++i) {
        if (list[i].target == target) {
            return (ssize_t)i;
        }
    }
    return -1;
}

static void discover_targets_locked(void) {
    if (targets_discovered) {
        return;
    }
    darwin_host_calls_init();
    uintptr_t cerror_addr = strip_code_ptr(dlsym(RTLD_DEFAULT, "cerror"));
    uintptr_t cerror_nocancel_addr = strip_code_ptr(dlsym(RTLD_DEFAULT, "cerror_nocancel"));
    discovered_target found[DARWIN_SYSCALL_HOOK_SLOTS];
    size_t found_count = 0;

    for (size_t i = 0; i < DARWIN_HOST_CALL_COUNT; ++i) {
        const char *name = darwin_host_call_names[i];
        if (is_non_kernel_wrapper(name)) {
            uintptr_t addr = strip_code_ptr(dlsym(RTLD_DEFAULT, name));
            if (!addr) {
                continue;
            }
            ssize_t existing = find_discovered(found, found_count, addr);
            if (existing >= 0) {
                if (!found[existing].handler) {
                    found[existing].handler = (uintptr_t)darwin_host_call_handler(name);
                }
                continue;
            }
            if (found_count >= DARWIN_SYSCALL_HOOK_SLOTS) {
                continue;
            }
            found[found_count++] = (discovered_target){
                .target = addr,
                .handler = (uintptr_t)darwin_host_call_handler(name),
                .is_wrapper = true,
            };
            continue;
        }
        if (!cerror_addr || !cerror_nocancel_addr) {
            continue;
        }
        for (size_t v = 0; v < DARWIN_HOST_CALL_VARIANTS; ++v) {
            char sym[128];
            snprintf(sym, sizeof(sym), darwin_host_call_variants[v], name);
            uintptr_t addr = strip_code_ptr(dlsym(RTLD_DEFAULT, sym));
            if (!addr) {
                continue;
            }
            uint32_t syscall_num = 0;
            bool cancelable = false;
            if (!parse_bsd_stub(addr, cerror_addr, cerror_nocancel_addr, &syscall_num, &cancelable)) {
                continue;
            }
            ssize_t existing = find_discovered(found, found_count, addr);
            if (existing >= 0) {
                if (!found[existing].handler) {
                    found[existing].handler = (uintptr_t)darwin_host_call_handler(sym);
                }
                continue;
            }
            if (found_count >= DARWIN_SYSCALL_HOOK_SLOTS) {
                continue;
            }
            found[found_count++] = (discovered_target){
                .target = addr,
                .handler = (uintptr_t)darwin_host_call_handler(sym),
                .syscall_num = syscall_num,
                .cancelable = cancelable,
            };
        }
    }

    hook_slot_count = 0;
    trampoline_count = 0;
    for (size_t i = 0; i < found_count; ++i) {
        if (!found[i].handler) {
            continue;
        }
        uintptr_t trampoline = 0;
        if (found[i].is_wrapper) {
            if (trampoline_count >= DARWIN_SYSCALL_TRAMPOLINE_SLOTS) {
                continue;
            }
            uint32_t probe[TRAMPOLINE_WORDS];
            if (!build_trampoline(found[i].target, probe)) {
                continue;
            }
            trampoline = sign_code_ptr((uintptr_t)&darwin_syscall_trampolines[trampoline_count * TRAMPOLINE_WORDS]);
            ++trampoline_count;
        }
        darwin_syscall_slots[hook_slot_count++] = (darwin_syscall_slot){
            .handler = found[i].handler,
            .trampoline = trampoline,
            .target = found[i].target,
            .syscall_num = found[i].syscall_num,
            .cancelable = found[i].cancelable ? 1U : 0U,
        };
    }
    targets_discovered = true;
}

static bool add_unique_page(uintptr_t *pages, size_t capacity, size_t *count, uintptr_t page) {
    for (size_t i = 0; i < *count; ++i) {
        if (pages[i] == page) {
            return true;
        }
    }
    if (*count >= capacity) {
        return false;
    }
    pages[(*count)++] = page;
    return true;
}

static int collect_pages_locked(uintptr_t *pages, size_t capacity, size_t *count_out) {
    discover_targets_locked();
    size_t count = 0;
    if (trampoline_count > 0) {
        if (!add_unique_page(pages, capacity, &count, page_base((uintptr_t)darwin_syscall_trampolines))) {
            return ENOSPC;
        }
    }
    for (size_t i = 0; i < hook_slot_count; ++i) {
        uintptr_t first = page_base(darwin_syscall_slots[i].target);
        uintptr_t last = page_base(darwin_syscall_slots[i].target + PATCH_BYTES - 1);
        if (!add_unique_page(pages, capacity, &count, first) ||
            (last != first && !add_unique_page(pages, capacity, &count, last))) {
            return ENOSPC;
        }
    }
    // Sort ascending so page order is deterministic.
    for (size_t i = 1; i < count; ++i) {
        uintptr_t value = pages[i];
        size_t j = i;
        while (j > 0 && pages[j - 1] > value) {
            pages[j] = pages[j - 1];
            --j;
        }
        pages[j] = value;
    }
    *count_out = count;
    return 0;
}

int darwin_syscall_hooks_collect_pages(uintptr_t *pages, size_t capacity, size_t *count_out) {
    if (!pages || !count_out) {
        return EINVAL;
    }
    pthread_mutex_lock(&install_lock);
    int error = collect_pages_locked(pages, capacity, count_out);
    pthread_mutex_unlock(&install_lock);
    return error;
}

static void encode_patch(size_t slot_index, uint32_t words[PATCH_WORDS]) {
    uintptr_t stub = (uintptr_t)&darwin_syscall_hook_stubs[slot_index][0];
    words[0] = 0x58000050U; // ldr x16, #8
    words[1] = 0xd61f0200U; // br x16
    words[2] = (uint32_t)stub;
    words[3] = (uint32_t)(stub >> 32);
}

static uintptr_t alias_for_page(const pinned_page *aliases, size_t count, uintptr_t page) {
    for (size_t i = 0; i < count; ++i) {
        if (aliases[i].page == page) {
            return aliases[i].alias;
        }
    }
    return 0;
}

static int install_prepared_locked(const uintptr_t *pages, size_t page_count,
                                   const uint32_t trampolines[DARWIN_SYSCALL_TRAMPOLINE_SLOTS][TRAMPOLINE_WORDS],
                                   char **error_message) {
    const mach_port_t task = mach_task_self();
    pinned_page mapped[MAX_HOOK_PAGES];
    size_t mapped_count = 0;
    for (size_t i = 0; i < page_count; ++i) {
        mach_vm_address_t alias = 0;
        vm_prot_t cur_prot = 0, max_prot = 0;
        kern_return_t kr = mach_vm_remap(task, &alias, DARWIN_PAGE_SIZE, 0, VM_FLAGS_ANYWHERE, task, pages[i], false,
                                         &cur_prot, &max_prot, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS) {
            darwin_set_error(error_message, "remap syscall hook page %#lx: %s", (unsigned long)pages[i],
                             mach_error_string(kr));
            for (size_t j = 0; j < mapped_count; ++j) {
                mach_vm_deallocate(task, mapped[j].alias, DARWIN_PAGE_SIZE);
            }
            return EACCES;
        }
        if (mprotect((void *)alias, DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE) != 0) {
            int error = errno;
            darwin_set_error(error_message, "protect syscall hook alias for %#lx: %s", (unsigned long)pages[i],
                             strerror(error));
            mach_vm_deallocate(task, alias, DARWIN_PAGE_SIZE);
            for (size_t j = 0; j < mapped_count; ++j) {
                mach_vm_deallocate(task, mapped[j].alias, DARWIN_PAGE_SIZE);
            }
            return error;
        }
        mlock((void *)alias, DARWIN_PAGE_SIZE);
        mapped[mapped_count++] = (pinned_page){.page = pages[i], .alias = (uintptr_t)alias};
    }

    if (trampoline_count > 0) {
        uintptr_t tramp_va = (uintptr_t)darwin_syscall_trampolines;
        uintptr_t tramp_alias = alias_for_page(mapped, mapped_count, page_base(tramp_va));
        size_t tramp_index = 0;
        for (size_t i = 0; i < hook_slot_count; ++i) {
            if (!darwin_syscall_slots[i].trampoline) {
                continue;
            }
            size_t offset = strip_code_ptr((const void *)darwin_syscall_slots[i].trampoline) - page_base(tramp_va);
            memcpy((void *)(tramp_alias + offset), trampolines[tramp_index++], DARWIN_SYSCALL_TRAMPOLINE_STRIDE);
        }
        sys_icache_invalidate((void *)tramp_va, trampoline_count * DARWIN_SYSCALL_TRAMPOLINE_STRIDE);
    }

    for (size_t i = 0; i < hook_slot_count; ++i) {
        uint32_t patch[PATCH_WORDS];
        encode_patch(i, patch);
        uintptr_t target = darwin_syscall_slots[i].target;
        for (size_t w = 0; w < PATCH_WORDS; ++w) {
            uintptr_t word_addr = target + w * sizeof(uint32_t);
            uintptr_t page = page_base(word_addr);
            uintptr_t alias = alias_for_page(mapped, mapped_count, page);
            *(volatile uint32_t *)(alias + (word_addr - page)) = patch[w];
        }
        sys_icache_invalidate((void *)target, PATCH_BYTES);
    }

    return 0;
}

static int install_in_process_locked(const uintptr_t *pages, size_t page_count,
                                     const uint32_t trampolines[DARWIN_SYSCALL_TRAMPOLINE_SLOTS][TRAMPOLINE_WORDS],
                                     char **error_message) {
    const mach_port_t task = mach_task_self();
    const uintptr_t tramp_page = trampoline_count > 0 ? page_base((uintptr_t)darwin_syscall_trampolines) : 0;

    if (trampoline_count > 0) {
        kern_return_t kr = darwin_raw_mach_vm_protect(task, tramp_page, DARWIN_PAGE_SIZE, false,
                                                      VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (kr != KERN_SUCCESS) {
            darwin_set_error(error_message, "make trampoline page %#lx writable: %s", (unsigned long)tramp_page,
                             mach_error_string(kr));
            return EACCES;
        }
        size_t tramp_index = 0;
        for (size_t i = 0; i < hook_slot_count; ++i) {
            if (!darwin_syscall_slots[i].trampoline) {
                continue;
            }
            volatile uint32_t *dst =
                (volatile uint32_t *)strip_code_ptr((const void *)darwin_syscall_slots[i].trampoline);
            for (size_t w = 0; w < TRAMPOLINE_WORDS; ++w) {
                dst[w] = trampolines[tramp_index][w];
            }
            ++tramp_index;
        }
        kr = darwin_raw_mach_vm_protect(task, tramp_page, DARWIN_PAGE_SIZE, false, VM_PROT_READ | VM_PROT_EXECUTE);
        if (kr != KERN_SUCCESS) {
            darwin_set_error(error_message, "restore trampoline page %#lx: %s", (unsigned long)tramp_page,
                             mach_error_string(kr));
            return EACCES;
        }
        sys_icache_invalidate((void *)tramp_page, trampoline_count * DARWIN_SYSCALL_TRAMPOLINE_STRIDE);
    }

    for (size_t p = 0; p < page_count; ++p) {
        uintptr_t page = pages[p];
        if (page == tramp_page) {
            continue;
        }
        kern_return_t kr = darwin_raw_mach_vm_protect(task, page, DARWIN_PAGE_SIZE, false,
                                                      VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (kr != KERN_SUCCESS) {
            darwin_set_error(error_message, "make syscall hook page %#lx writable: %s", (unsigned long)page,
                             mach_error_string(kr));
            return EACCES;
        }
        // Only direct volatile writes while the libsystem_kernel page is non-executable.
        for (size_t i = 0; i < hook_slot_count; ++i) {
            uintptr_t target = darwin_syscall_slots[i].target;
            if (target + PATCH_BYTES <= page || target >= page + DARWIN_PAGE_SIZE) {
                continue;
            }
            uint32_t patch[PATCH_WORDS];
            encode_patch(i, patch);
            for (size_t w = 0; w < PATCH_WORDS; ++w) {
                uintptr_t word_addr = target + w * sizeof(uint32_t);
                if (word_addr >= page && word_addr < page + DARWIN_PAGE_SIZE) {
                    *(volatile uint32_t *)word_addr = patch[w];
                }
            }
        }
        kr = darwin_raw_mach_vm_protect(task, page, DARWIN_PAGE_SIZE, false, VM_PROT_READ | VM_PROT_EXECUTE);
        if (kr != KERN_SUCCESS) {
            darwin_set_error(error_message, "restore syscall hook page %#lx: %s", (unsigned long)page,
                             mach_error_string(kr));
            return EACCES;
        }
        sys_icache_invalidate((void *)page, DARWIN_PAGE_SIZE);
    }
    return 0;
}

int darwin_syscall_hooks_install(bool pages_prepared, char **error_message) {
    if (atomic_load_explicit(&installed, memory_order_acquire)) {
        return 0;
    }
    pthread_mutex_lock(&install_lock);
    if (atomic_load_explicit(&installed, memory_order_acquire)) {
        pthread_mutex_unlock(&install_lock);
        return 0;
    }
    uintptr_t pages[MAX_HOOK_PAGES];
    size_t page_count = 0;
    int error = collect_pages_locked(pages, MAX_HOOK_PAGES, &page_count);
    if (!error && hook_slot_count > 0) {
        uint32_t trampolines[DARWIN_SYSCALL_TRAMPOLINE_SLOTS][TRAMPOLINE_WORDS];
        size_t tramp_index = 0;
        for (size_t i = 0; i < hook_slot_count; ++i) {
            if (darwin_syscall_slots[i].trampoline) {
                build_trampoline(darwin_syscall_slots[i].target, trampolines[tramp_index++]);
            }
        }
        error = pages_prepared ? install_prepared_locked(pages, page_count, trampolines, error_message)
                               : install_in_process_locked(pages, page_count, trampolines, error_message);
    }
    if (!error) {
        atomic_store_explicit(&installed, true, memory_order_release);
    }
    pthread_mutex_unlock(&install_lock);
    return error;
}

int darwin_syscall_hooks_ensure(char **error_message) {
    if (atomic_load_explicit(&installed, memory_order_acquire)) {
        return 0;
    }
    return darwin_syscall_hooks_install(false, error_message);
}

void darwin_syscall_hooks_set_active(bool active) {
    atomic_store_explicit(&darwin_syscall_hooks_active, active, memory_order_release);
}
