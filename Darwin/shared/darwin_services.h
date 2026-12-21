#pragma once

char *darwin_notify_name(darwin_container *container, const char *name);

#if !DARWIN_RUNNER
struct utmpx;
int darwin_utmpx_boot(darwin_container *container);
int darwin_utmpx_write(darwin_container *container, struct utmpx *record);
int darwin_login_start(darwin_container *container, const swipterm_darwin_spawn_options *options, pid_t pid);
int darwin_services_start(darwin_container *container);
void darwin_services_stop(darwin_container *container);
#else
int darwin_command_lookup(darwin_container *container, const char *path, bool *found);
[[noreturn]] void darwin_command_proxy(void);
#endif
