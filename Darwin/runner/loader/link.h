#pragma once

#include "runner/loader/image.h"

bool darwin_link_init(char **apple);
int darwin_link_images(size_t first, char **error_message);
void darwin_initialize(darwin_image *image);
void darwin_initialize_program(void);
#ifdef DARWIN_WORKER
void *darwin_link_program_vars(void);
#endif
void darwin_notify_removed(darwin_image *image);
