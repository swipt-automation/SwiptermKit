#pragma once

#include <stddef.h>

// From <sys/random.h>, which the iOS SDK lacks.
extern int getentropy(void *buffer, size_t size);
