#pragma once

#ifndef DARWIN_WORKER
#include "runner/loader/macho.h"
#endif
#include "shared/ipc.h"

// Returns the ID of the reply, or errno if none comes.
uint64_t darwin_control_request(ipc_packet *request);

#ifndef DARWIN_WORKER
int darwin_control_prepare_mapping(const darwin_image *image, int source_fd, darwin_mapping *out, char **error_message);
void darwin_control_sign_close(void);
void darwin_control_forked(void);
#endif
