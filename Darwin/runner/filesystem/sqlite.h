#pragma once

#include "shared/common.h"

// Lets databases that host code opens use the files of the container, once SQLite of the host is in use.
bool darwin_sqlite_install(void);
// Whether `host` is the name of a database in the container that SQLite of the host has.
bool darwin_sqlite_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]);
