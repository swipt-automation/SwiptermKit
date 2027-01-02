#pragma once

#include <stdarg.h>
#include <stddef.h>

#define DARWIN_ALLOCATOR(prefix)                                                                                       \
    void *prefix##_malloc(size_t size);                                                                                \
    void *prefix##_calloc(size_t count, size_t size);                                                                  \
    void *prefix##_realloc(void *pointer, size_t size);                                                                \
    void *prefix##_reallocf(void *pointer, size_t size);                                                               \
    void prefix##_free(void *pointer);                                                                                 \
    char *prefix##_strdup(const char *string);                                                                         \
    char *prefix##_strndup(const char *string, size_t size);                                                           \
    int prefix##_asprintf(char **out, const char *format, ...) __attribute__((format(printf, 2, 3)));                  \
    int prefix##_vasprintf(char **out, const char *format, va_list arguments) __attribute__((format(printf, 2, 0)));

// What the runtime keeps for its program.
DARWIN_ALLOCATOR(runtime)
// What the runtime keeps for its process, which can run several programs one after another.
DARWIN_ALLOCATOR(process)
// What the program or the system passes to free(3). This can run code of the program, so no lock of the runtime may be
// held.
DARWIN_ALLOCATOR(guest)

// Defines the rest of an allocator in terms of its malloc, realloc and free.
#define DARWIN_ALLOCATOR_COMMON(prefix)                                                                                \
    void *prefix##_reallocf(void *pointer, size_t size) {                                                              \
        void *result = prefix##_realloc(pointer, size);                                                                \
        if (!result) {                                                                                                 \
            prefix##_free(pointer);                                                                                    \
        }                                                                                                              \
        return result;                                                                                                 \
    }                                                                                                                  \
    char *prefix##_strndup(const char *string, size_t size) {                                                          \
        size_t length = strnlen(string, size);                                                                         \
        char *copy = prefix##_malloc(length + 1);                                                                      \
        if (copy) {                                                                                                    \
            memcpy(copy, string, length);                                                                              \
            copy[length] = '\0';                                                                                       \
        }                                                                                                              \
        return copy;                                                                                                   \
    }                                                                                                                  \
    char *prefix##_strdup(const char *string) {                                                                        \
        return prefix##_strndup(string, SIZE_MAX);                                                                     \
    }                                                                                                                  \
    int prefix##_vasprintf(char **out, const char *format, va_list arguments) {                                        \
        va_list again;                                                                                                 \
        va_copy(again, arguments);                                                                                     \
        int length = vsnprintf(nullptr, 0, format, arguments);                                                         \
        *out = length < 0 ? nullptr : prefix##_malloc((size_t)length + 1);                                             \
        if (*out) {                                                                                                    \
            vsnprintf(*out, (size_t)length + 1, format, again);                                                        \
        }                                                                                                              \
        va_end(again);                                                                                                 \
        return *out ? length : -1;                                                                                     \
    }                                                                                                                  \
    int prefix##_asprintf(char **out, const char *format, ...) {                                                       \
        va_list arguments;                                                                                             \
        va_start(arguments, format);                                                                                   \
        int length = prefix##_vasprintf(out, format, arguments);                                                       \
        va_end(arguments);                                                                                             \
        return length;                                                                                                 \
    }

// Defines an allocator that is the one of the C library.
#define DARWIN_ALLOCATOR_SYSTEM(prefix)                                                                                \
    void *prefix##_malloc(size_t size) {                                                                               \
        return malloc(size);                                                                                           \
    }                                                                                                                  \
    void *prefix##_calloc(size_t count, size_t size) {                                                                 \
        return calloc(count, size);                                                                                    \
    }                                                                                                                  \
    void *prefix##_realloc(void *pointer, size_t size) {                                                               \
        return realloc(pointer, size);                                                                                 \
    }                                                                                                                  \
    void prefix##_free(void *pointer) {                                                                                \
        free(pointer);                                                                                                 \
    }                                                                                                                  \
    DARWIN_ALLOCATOR_COMMON(prefix)

// Defines an allocator that has a heap of its own.
#define DARWIN_ALLOCATOR_HEAP(prefix, heap)                                                                            \
    void *prefix##_malloc(size_t size) {                                                                               \
        return heap_malloc(heap, size);                                                                                \
    }                                                                                                                  \
    void *prefix##_calloc(size_t count, size_t size) {                                                                 \
        return heap_calloc(heap, count, size);                                                                         \
    }                                                                                                                  \
    void *prefix##_realloc(void *pointer, size_t size) {                                                               \
        return heap_realloc(heap, pointer, size);                                                                      \
    }                                                                                                                  \
    void prefix##_free(void *pointer) {                                                                                \
        if (!heap_free(heap, pointer)) {                                                                               \
            __builtin_trap();                                                                                          \
        }                                                                                                              \
    }                                                                                                                  \
    DARWIN_ALLOCATOR_COMMON(prefix)
