#include "runner/process/process.h"
#include "runner/process/procinfo.h"
#include "runner/shim.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

int shim___proc_info(int call, int pid, int flavor, uint64_t argument, void *buffer, int size);

static int shim_proc_listpids(uint32_t type, uint32_t argument, void *buffer, int size) {
    int result = shim___proc_info(XNU_PROC_INFO_CALL_LISTPIDS, (int)type, (int)argument, 0, buffer, size);
    return result == -1 ? 0 : result;
}
DARWIN_SHIM(proc_listpids)

static int shim_proc_listallpids(void *buffer, int size) {
    return shim_proc_listpids(XNU_PROC_ALL_PIDS, 0, buffer, size) / (int)sizeof(int);
}
DARWIN_SHIM(proc_listallpids)

static int shim_proc_listpgrppids(pid_t pgid, void *buffer, int size) {
    return shim_proc_listpids(XNU_PROC_PGRP_ONLY, (uint32_t)pgid, buffer, size) / (int)sizeof(int);
}
DARWIN_SHIM(proc_listpgrppids)

static int shim_proc_listchildpids(pid_t ppid, void *buffer, int size) {
    return shim_proc_listpids(XNU_PROC_PPID_ONLY, (uint32_t)ppid, buffer, size) / (int)sizeof(int);
}
DARWIN_SHIM(proc_listchildpids)

static int shim_proc_pidinfo(int pid, int flavor, uint64_t argument, void *buffer, int size) {
    int result = shim___proc_info(XNU_PROC_INFO_CALL_PIDINFO, pid, flavor, argument, buffer, size);
    return result == -1 ? 0 : result;
}
DARWIN_SHIM(proc_pidinfo)

static int shim_proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size) {
    int result = shim___proc_info(XNU_PROC_INFO_CALL_PIDFDINFO, pid, flavor, (uint64_t)fd, buffer, size);
    return result == -1 ? 0 : result;
}
DARWIN_SHIM(proc_pidfdinfo)

static int shim_proc_pidfileportinfo(int pid, uint32_t fileport, int flavor, void *buffer, int size) {
    int result = shim___proc_info(XNU_PROC_INFO_CALL_PIDFILEPORTINFO, pid, flavor, fileport, buffer, size);
    return result == -1 ? 0 : result;
}
DARWIN_SHIM(proc_pidfileportinfo)

static int shim_proc_pid_rusage(int pid, int flavor, void **buffer) {
    return shim___proc_info(XNU_PROC_INFO_CALL_PIDRUSAGE, pid, flavor, 0, buffer, 0);
}
DARWIN_SHIM(proc_pid_rusage)

static int shim_proc_name(int pid, void *buffer, uint32_t size) {
    struct xnu_proc_bsdinfo info;
    if (size < sizeof(info.pbi_name)) {
        errno = ENOMEM;
        return 0;
    }
    if (shim_proc_pidinfo(pid, XNU_PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == 0) {
        return 0;
    }
    bool named = info.pbi_name[0] != '\0';
    memcpy(buffer, named ? info.pbi_name : info.pbi_comm, named ? sizeof(info.pbi_name) : sizeof(info.pbi_comm));
    return (int)strlen(buffer);
}
DARWIN_SHIM(proc_name)

static bool path_size_valid(uint32_t size) {
    if (size >= MAXPATHLEN && size <= 4 * MAXPATHLEN) {
        return true;
    }
    errno = size < MAXPATHLEN ? ENOMEM : EOVERFLOW;
    return false;
}

static int shim_proc_pidpath(int pid, void *buffer, uint32_t size) {
    if (!path_size_valid(size) ||
        shim___proc_info(XNU_PROC_INFO_CALL_PIDINFO, pid, XNU_PROC_PIDPATHINFO, 0, buffer, (int)size) == -1) {
        return 0;
    }
    return (int)strlen(buffer);
}
DARWIN_SHIM(proc_pidpath)

static int shim_proc_pidpath_audittoken(const audit_token_t *token, void *buffer, uint32_t size) {
    if (!path_size_valid(size)) {
        return 0;
    }
    const audit_token_t copy = *token;
    pid_t pid = darwin_token_member(&copy);
    if (!pid) {
        errno = ESRCH;
        return 0;
    }
    return shim_proc_pidpath(pid, buffer, size);
}
DARWIN_SHIM(proc_pidpath_audittoken)

static int shim_proc_regionfilename(int pid, uint64_t address, void *buffer, uint32_t size) {
    struct {
        uint64_t address;
        uint64_t length;
        char path[MAXPATHLEN];
    } region;

    if (size < MAXPATHLEN) {
        errno = ENOMEM;
        return 0;
    }
    if (shim_proc_pidinfo(pid, XNU_PROC_PIDREGIONPATH, address, &region, sizeof(region)) == 0) {
        return 0;
    }
    return (int)strlcpy(buffer, region.path, size);
}
DARWIN_SHIM(proc_regionfilename)

static int shim_proc_get_cpumon_params(pid_t pid, int *percentage, int *interval) {
    int part = 0, seconds = 0;
    int result = darwin_process_cpu_monitor(pid, &part, &seconds);
    *percentage = part;
    *interval = seconds;
    return result;
}
DARWIN_SHIM(proc_get_cpumon_params)

static int shim_proc_get_dirty(pid_t pid, uint32_t *flags) {
    if (!flags) {
        return EINVAL;
    }
    uint32_t state;
    int error = darwin_process_dirty(pid, &state);
    if (!error) {
        *flags = state;
    }
    return error;
}
DARWIN_SHIM(proc_get_dirty)
