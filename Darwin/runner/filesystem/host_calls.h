#define DARWIN_HOST_CALLS 1024

#ifndef __ASSEMBLER__
#pragma once

// Lets a host library and all that it loads reach the files of images, which the kernel does not have. Has to precede
// dlopen, which must not follow an error.
int darwin_host_calls_prepare(const char *library, char **error_message);
#endif
