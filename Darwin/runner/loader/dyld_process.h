#pragma once

#include "runner/loader/image.h"

void darwin_dyld_added(darwin_image *const *images, size_t count, bool initial);
void darwin_dyld_removed(darwin_image *const *images, size_t count);
void darwin_dyld_main(void);
