#pragma once

// Included ahead of the sources whose variables belong to the program that a worker runs. A forked
// child gets a copy of them.

#include "worker/arena.h"
#include "worker/libc.h"
#include "worker/names.h"
#include "worker/stdio.h"
#include "worker/threads.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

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
