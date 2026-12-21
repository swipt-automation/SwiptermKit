#pragma once

const darwin_identity *darwin_identity_current(void);
const char *darwin_identity_system_version(bool compat);

bool darwin_cred_member(const darwin_cred *cred, gid_t gid);
bool darwin_cred_permits(const darwin_cred *cred, const darwin_attr *attr, int mode, bool effective);
bool darwin_cred_can_signal(const darwin_cred *sender, const darwin_cred *target);
void darwin_cred_exec(darwin_cred *cred, const darwin_attr *attr);
void darwin_cred_init(void);
const darwin_cred *darwin_cred_current(void);
void darwin_cred_set(const darwin_cred *cred);
bool darwin_slot_cred(const darwin_slot *slot, pid_t pid, darwin_cred *cred);
bool darwin_pid_cred(pid_t pid, darwin_cred *cred);

void darwin_users_init(darwin_container *container);
void darwin_users_free(darwin_container *container);
bool darwin_users_login(darwin_container *container, const char *name, darwin_cred *cred);
int darwin_users_add(const char *data_path, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                     const char *home, const char *shell, const char *password, bool administrator);
bool darwin_users_name(darwin_container *container, uid_t uid, char *name, size_t size);
bool darwin_users_home(darwin_container *container, uid_t uid, char home[DARWIN_PATH_MAX], char shell[DARWIN_PATH_MAX]);
size_t darwin_confstr_user(int name, char *buffer, size_t size);
