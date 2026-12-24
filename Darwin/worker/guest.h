#pragma once

// Included ahead of the sources whose variables and allocations belong to the program that a worker runs. A forked
// child gets a copy of them.

#include "worker/arena.h"
#include "worker/heap.h"
#include "worker/libc.h"
#include "worker/names.h"
#include "worker/stdio.h"
#include "worker/threads.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define malloc guest_malloc
#define calloc guest_calloc
#define realloc guest_realloc
#define reallocf guest_reallocf
#define free guest_free
#undef strdup
#define strdup guest_strdup
#undef strndup
#define strndup guest_strndup
#define asprintf guest_asprintf
#define vasprintf guest_vasprintf

#define mmap arena_mmap
#define munmap arena_munmap

#define pthread_key_create guest_key_create
#define pthread_key_delete guest_key_delete
#define pthread_getspecific guest_getspecific
#define pthread_setspecific guest_setspecific

#define fdopen stdio_open
#define fclose stdio_close
#define fdopendir guest_fdopendir
#define closedir guest_closedir
#define readdir guest_readdir

#pragma clang section bss = "__GUEST,__bss" data = "__GUEST,__data"
