#pragma once

#include "shared/registry.h"

void darwin_cred_init(void);
void darwin_cred_set(const darwin_cred *cred);
int shim_setgroups(int count, const gid_t *groups);
bool darwin_slot_cred(const darwin_slot *slot, pid_t pid, darwin_cred *cred);
bool darwin_pid_cred(pid_t pid, darwin_cred *cred);
const darwin_slot *darwin_peer_slot(pid_t pid, darwin_cred *cred);
