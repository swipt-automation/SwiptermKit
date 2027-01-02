#pragma once

#include "runner/loader/macho.h"

int darwin_control_prepare_mapping(const darwin_image *image, int source_fd, darwin_mapping *out, char **error_message);
void darwin_control_sign_close(void);
void darwin_control_forked(void);
