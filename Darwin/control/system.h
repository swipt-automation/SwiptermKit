#pragma once

#include "shared/common.h"

int darwin_system_mount(darwin_container *container, char **error_message);
const char *darwin_system_version_plist(bool compat);
