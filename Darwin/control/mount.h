#pragma once

#include "shared/mounts.h"

int darwin_mount_add(darwin_container *container, const char *host_path, const char *guest_path,
                     const darwin_mount_options *options);
dev_t darwin_mount_allocate_device(darwin_container *container);
int darwin_unmount_device(darwin_container *container, dev_t device, uid_t uid, bool force, pid_t *busy);
int darwin_mounts_publish(darwin_container *container);
int darwin_mount_check_use(darwin_container *container, const darwin_mount *mount, pid_t *busy);
int darwin_namespace_provide(darwin_container *container, const char *guest, const void *content, size_t size,
                             mode_t mode);
