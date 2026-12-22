#include "runner/process/process.h"

#include <sys/sysctl.h>

// macOS programs are compiled for the M1, so compilers emit instructions that chips before the A13 do not have.

typedef union {
    __uint128_t value;
    uint8_t bytes[16];
    uint32_t words[4];
} vector;

static uint64_t register_get(const _STRUCT_ARM_THREAD_STATE64 *state, unsigned index) {
    switch (index) {
    case 29:
        return state->__fp;
    case 30:
        return state->__lr;
    case 31:
        return 0;
    default:
        return state->__x[index];
    }
}

static void register_set(_STRUCT_ARM_THREAD_STATE64 *state, unsigned index, uint64_t value) {
    switch (index) {
    case 29:
        state->__fp = value;
        break;
    case 30:
        state->__lr = value;
        break;
    case 31:
        break;
    default:
        state->__x[index] = value;
    }
}

static uint64_t load_acquire(uintptr_t address, unsigned size) {
    switch (size) {
    case 0:
        return __atomic_load_n((const uint8_t *)address, __ATOMIC_ACQUIRE);
    case 1:
        return __atomic_load_n((const uint16_t *)address, __ATOMIC_ACQUIRE);
    case 2:
        return __atomic_load_n((const uint32_t *)address, __ATOMIC_ACQUIRE);
    default:
        return __atomic_load_n((const uint64_t *)address, __ATOMIC_ACQUIRE);
    }
}

static void store_release(uintptr_t address, unsigned size, uint64_t value) {
    switch (size) {
    case 0:
        __atomic_store_n((uint8_t *)address, (uint8_t)value, __ATOMIC_RELEASE);
        break;
    case 1:
        __atomic_store_n((uint16_t *)address, (uint16_t)value, __ATOMIC_RELEASE);
        break;
    case 2:
        __atomic_store_n((uint32_t *)address, (uint32_t)value, __ATOMIC_RELEASE);
        break;
    default:
        __atomic_store_n((uint64_t *)address, value, __ATOMIC_RELEASE);
    }
}

// LDAPR, LDAPUR, LDAPURS and STLUR.
static bool emulate_ordered(_STRUCT_ARM_THREAD_STATE64 *state, uint32_t op) {
    enum { STORE, LOAD, LOAD_SIGNED_64, LOAD_SIGNED_32 };

    unsigned size = op >> 30;
    unsigned kind = LOAD;
    int64_t offset = 0;
    if ((op & 0x3f200c00) == 0x19000000) {
        kind = op >> 22 & 3;
        offset = (int32_t)(op << 11) >> 23;
        if (kind >= LOAD_SIGNED_64 && size + (kind == LOAD_SIGNED_32) > 2) {
            return false;
        }
    } else if ((op & 0x3ffffc00) != 0x38bfc000) {
        return false;
    }
    unsigned base = op >> 5 & 31;
    unsigned target = op & 31;
    uintptr_t address = (base == 31 ? state->__sp : register_get(state, base)) + (uintptr_t)offset;
    if (kind == STORE) {
        store_release(address, size, register_get(state, target));
        return true;
    }
    uint64_t value = load_acquire(address, size);
    if (kind != LOAD) {
        unsigned shift = 64 - (8u << size);
        value = (uint64_t)((int64_t)(value << shift) >> shift);
    }
    register_set(state, target, kind == LOAD_SIGNED_32 ? (uint32_t)value : value);
    return true;
}

// EOR3 and BCAX.
static bool emulate_logical(_STRUCT_ARM_NEON_STATE64 *state, uint32_t op) {
    if ((op & 0xffc08000) != 0xce000000) {
        return false;
    }
    __uint128_t a = state->__v[op >> 10 & 31];
    __uint128_t m = state->__v[op >> 16 & 31];
    bool clear = (op & 1 << 21) != 0;
    state->__v[op & 31] = state->__v[op >> 5 & 31] ^ (clear ? m & ~a : m ^ a);
    return true;
}

// SDOT and UDOT, by vector and by element.
static bool emulate_dot(_STRUCT_ARM_NEON_STATE64 *state, uint32_t op) {
    bool by_element = (op & 0x9fc0f400) == 0x0f80e000;
    if (!by_element && (op & 0x9fe0fc00) != 0x0e809400) {
        return false;
    }
    bool is_unsigned = (op & 1 << 29) != 0;
    unsigned lanes = (op & 1 << 30) != 0 ? 4 : 2;
    vector n = {.value = state->__v[op >> 5 & 31]};
    vector m = {.value = state->__v[op >> 16 & 31]};
    vector sum = {.value = state->__v[op & 31]};
    vector result = {};
    for (unsigned lane = 0; lane < lanes; ++lane) {
        unsigned element = by_element ? (op >> 10 & 2) | (op >> 21 & 1) : lane;
        uint32_t total = sum.words[lane];
        for (unsigned i = 0; i < 4; ++i) {
            uint8_t left = n.bytes[lane * 4 + i];
            uint8_t right = m.bytes[element * 4 + i];
            total += is_unsigned ? (uint32_t)left * right : (uint32_t)((int8_t)left * (int8_t)right);
        }
        result.words[lane] = total;
    }
    state->__v[op & 31] = result.value;
    return true;
}

bool darwin_instructions_missing(void) {
    static const char *const features[] = {
        "hw.optional.arm.FEAT_LRCPC",
        "hw.optional.arm.FEAT_LRCPC2",
        "hw.optional.arm.FEAT_SHA3",
        "hw.optional.arm.FEAT_DotProd",
    };
    for (size_t i = 0; i < sizeof(features) / sizeof(*features); ++i) {
        int present = 0;
        size_t size = sizeof(present);
        if (sysctlbyname(features[i], &present, &size, nullptr, 0) != 0 || present == 0) {
            return true;
        }
    }
    return false;
}

bool darwin_instruction_emulate(ucontext_t *context) {
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
    _STRUCT_ARM_NEON_STATE64 *neon = &context->uc_mcontext->__ns;
    uint32_t op = *(const uint32_t *)state->__pc;
    if (!emulate_ordered(state, op) && !emulate_logical(neon, op) && !emulate_dot(neon, op)) {
        return false;
    }
    state->__pc += 4;
    return true;
}
