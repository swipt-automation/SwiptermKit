#include "worker/control.h"
#include "worker/shim.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

// The generators of Darwin's libc, whose state a forked child inherits.

enum : uint64_t {
    RAND48_MULTIPLIER = 0x5DEECE66D,
    RAND48_ADDEND = 0xB,
    RAND48_MASK = (1ull << 48) - 1,
    RAND48_INITIAL = 0x1234ABCD330E,
};

enum { RANDOM_TYPES = 5, RANDOM_DEFAULT = 3 };

static const struct {
    size_t size;
    size_t degree;
    size_t separation;
} generators[RANDOM_TYPES] = {{8, 0, 0}, {32, 7, 3}, {64, 15, 1}, {128, 31, 3}, {256, 63, 1}};

static random_state *state(void) {
    return &worker_control->libc.random;
}

static uint32_t park_miller(uint32_t seed) {
    int64_t value = seed ? (int32_t)seed : 123459876;
    int64_t result = 16807 * (value % 127773) - 2836 * (value / 127773);
    return (uint32_t)(result < 0 ? result + 0x7FFFFFFF : result);
}

static int next_rand(uint64_t *context) {
    int64_t value = *context ? (int64_t)*context : 123459876;
    int64_t result = 16807 * (value % 127773) - 2836 * (value / 127773);
    *context = (uint64_t)(result < 0 ? result + 0x7FFFFFFF : result);
    return (int)(*context % ((uint64_t)RAND_MAX + 1));
}

static int shim_rand(void) {
    return next_rand(&state()->rand);
}
WORKER_SHIM(rand)

static void shim_srand(unsigned seed) {
    state()->rand = seed;
}
WORKER_SHIM(srand)

static void shim_sranddev(void) {
    arc4random_buf(&state()->rand, sizeof(unsigned));
}
WORKER_SHIM(sranddev)

static int shim_rand_r(unsigned *context) {
    uint64_t value = *context;
    int result = next_rand(&value);
    *context = (unsigned)value;
    return result;
}
WORKER_SHIM(rand_r)

static long shim_random(void) {
    typeof(state()->random) *random = &state()->random;
    if (!random->type) {
        return random->state[0] = park_miller(random->state[0]) & 0x7FFFFFFF;
    }
    size_t degree = generators[random->type].degree;
    uint32_t value = random->state[random->front] += random->state[random->rear];
    random->front = (random->front + 1) % degree;
    random->rear = (random->rear + 1) % degree;
    return value >> 1;
}
WORKER_SHIM(random)

static void restart(void) {
    typeof(state()->random) *random = &state()->random;
    random->front = generators[random->type].separation;
    random->rear = 0;
}

static void shim_srandom(unsigned seed) {
    typeof(state()->random) *random = &state()->random;
    size_t degree = generators[random->type].degree;
    random->state[0] = seed;
    for (size_t index = 1; index < degree; ++index) {
        random->state[index] = park_miller(random->state[index - 1]);
    }
    restart();
    for (size_t count = degree ? 10 * degree : 50; count; --count) {
        shim_random();
    }
}
WORKER_SHIM(srandom)

static void shim_srandomdev(void) {
    typeof(state()->random) *random = &state()->random;
    size_t degree = generators[random->type].degree;
    arc4random_buf(random->state, (degree ?: 1) * sizeof(uint32_t));
    restart();
}
WORKER_SHIM(srandomdev)

// The word in front of the values describes the generator to setstate(3).
static char *save_description(void) {
    typeof(state()->random) *random = &state()->random;
    random->state[-1] = (uint32_t)(random->type ? RANDOM_TYPES * random->rear + (size_t)random->type : 0);
    return (char *)&random->state[-1];
}

static char *shim_initstate(unsigned seed, char *buffer, size_t size) {
    char *previous = save_description();
    if (size < generators[0].size) {
        return nullptr;
    }
    typeof(state()->random) *random = &state()->random;
    random->type = 0;
    while (random->type + 1 < RANDOM_TYPES && size >= generators[random->type + 1].size) {
        ++random->type;
    }
    random->state = (uint32_t *)buffer + 1;
    shim_srandom(seed);
    save_description();
    return previous;
}
WORKER_SHIM(initstate)

static char *shim_setstate(const char *buffer) {
    uint32_t description = *(const uint32_t *)buffer;
    char *previous = save_description();
    typeof(state()->random) *random = &state()->random;
    random->type = (int)(description % RANDOM_TYPES);
    random->state = (uint32_t *)buffer + 1;
    if (random->type) {
        size_t degree = generators[random->type].degree;
        random->rear = description / RANDOM_TYPES;
        random->front = (random->rear + generators[random->type].separation) % degree;
    }
    return previous;
}
WORKER_SHIM(setstate)

static uint64_t join(const uint16_t words[3]) {
    return words[0] | (uint64_t)words[1] << 16 | (uint64_t)words[2] << 32;
}

static void split(uint64_t value, uint16_t words[3]) {
    words[0] = (uint16_t)value;
    words[1] = (uint16_t)(value >> 16);
    words[2] = (uint16_t)(value >> 32);
}

static uint64_t next_rand48(uint64_t value) {
    return (value * state()->rand48.multiplier + state()->rand48.addend) & RAND48_MASK;
}

static uint64_t next_shared(void) {
    return state()->rand48.value = next_rand48(state()->rand48.value);
}

static uint64_t next_words(uint16_t words[3]) {
    uint64_t value = next_rand48(join(words));
    split(value, words);
    return value;
}

static double shim_drand48(void) {
    return __builtin_ldexp((double)next_shared(), -48);
}
WORKER_SHIM(drand48)

static double shim_erand48(uint16_t words[3]) {
    return __builtin_ldexp((double)next_words(words), -48);
}
WORKER_SHIM(erand48)

static long shim_lrand48(void) {
    return (long)(next_shared() >> 17);
}
WORKER_SHIM(lrand48)

static long shim_nrand48(uint16_t words[3]) {
    return (long)(next_words(words) >> 17);
}
WORKER_SHIM(nrand48)

static long shim_mrand48(void) {
    return (int32_t)(next_shared() >> 16);
}
WORKER_SHIM(mrand48)

static long shim_jrand48(uint16_t words[3]) {
    return (int32_t)(next_words(words) >> 16);
}
WORKER_SHIM(jrand48)

static void set_rand48(uint64_t value) {
    state()->rand48.value = value;
    state()->rand48.multiplier = RAND48_MULTIPLIER;
    state()->rand48.addend = RAND48_ADDEND;
}

static void shim_srand48(long seed) {
    set_rand48((uint64_t)(uint32_t)seed << 16 | 0x330E);
}
WORKER_SHIM(srand48)

static uint16_t *shim_seed48(uint16_t words[3]) {
    split(state()->rand48.value, state()->rand48.previous);
    set_rand48(join(words));
    return state()->rand48.previous;
}
WORKER_SHIM(seed48)

static void shim_lcong48(uint16_t parameters[7]) {
    state()->rand48.value = join(parameters);
    state()->rand48.multiplier = join(parameters + 3);
    state()->rand48.addend = parameters[6];
}
WORKER_SHIM(lcong48)

void random_reset(void) {
    state()->rand = 1;
    state()->random.type = RANDOM_DEFAULT;
    state()->random.state = state()->random.table + 1;
    shim_srandom(1);
    set_rand48(RAND48_INITIAL);
}
