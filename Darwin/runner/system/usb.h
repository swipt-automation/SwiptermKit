#pragma once

#include "shared/common.h"

#include <sys/stat.h>

// Readies the serial port that `info` may describe for the process to open it. Returns false with the error in errno
// when it cannot. `connection` has to be given to darwin_serial_opened once the terminal is open.
bool darwin_serial_open(const struct stat *info, int *connection);
void darwin_serial_opened(int connection);

bool darwin_serial_port(uint32_t terminal);
// Performs a request on a serial port. `perform` is for those that the terminal itself handles.
int darwin_serial_ioctl(uint32_t terminal, unsigned long request, void *argument,
                        int (^perform)(unsigned long request, void *argument));
// Sends a break that lasts as long as macOS makes it.
int darwin_serial_send_break(uint32_t terminal);
