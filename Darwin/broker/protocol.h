#pragma once

#include "broker/message.h"
#include "include/darwin_pty.h"

typedef enum : int32_t {
    BROKER_REPLY = 0x64620000,
    BROKER_ASSIGN,
    BROKER_EVENT,

    BROKER_WORKER_HELLO,
    BROKER_WORKER_PREPARE_PAGES,
    BROKER_WORKER_IDLE,
    BROKER_WORKER_FAIL,

    BROKER_BEGIN,
    BROKER_READY,
    BROKER_FAIL,
    BROKER_FORK,
    BROKER_SPAWN,
    BROKER_EXEC_PREPARE,
    BROKER_EXEC_COMMIT,
    BROKER_EXECUTED,
    BROKER_EXIT,
    BROKER_CANCEL,
    BROKER_WAIT,
    BROKER_CHILD_USAGE,
    BROKER_KILL,
    BROKER_SET_GROUP,
    BROKER_SET_SESSION,
    BROKER_PROCESS_INFO,
    BROKER_PROCESS_OF_WORKER,
    BROKER_SIGNAL_STATE,
    BROKER_STOPPED,
    BROKER_SET_TIMER,
    BROKER_WATCH_PROC,
    BROKER_UNWATCH_PROC,
    BROKER_FS_ATTACH,
    BROKER_SIGN_PREPARE,
    BROKER_JIT_AVAILABLE,
    BROKER_USE_JIT,
    BROKER_PREFERS_JIT,

    BROKER_PTY_OPEN_MASTER,
    BROKER_PTY_OPEN_SLAVE,
    BROKER_PTY_IDENTIFY,
    BROKER_PTY_FIND_MASTER,
    BROKER_PTY_READ,
    BROKER_PTY_CONTROL,
    BROKER_PTY_CHECK_TOSTOP,
    BROKER_PTY_AVAILABLE,
    BROKER_PTY_REARM_MARKER,
    BROKER_PTY_MODE,
} broker_kind;

// Comes with the rights and files of darwin_fs_attachment.
typedef struct {
    uint64_t shm_size;
    uint64_t ring_size;
} broker_fs_attachment;

typedef struct {
    darwin_assignment_kind kind;
    pid_t process;
    pid_t parent;
    pid_t group;
    pid_t session;
    uint32_t pty;
} broker_assign;

typedef struct {
    int32_t status;
    bool clean;
} broker_exit;

typedef struct {
    darwin_signal_state signals;
    darwin_jit_traits jit;
} broker_executed;

typedef struct {
    pid_t process;
    int32_t value;
} broker_process_value;

typedef struct {
    pid_t process;
    int32_t status;
    struct rusage usage;
} broker_wait_result;

typedef struct {
    uint64_t sequence;
    int32_t signal;
} broker_stopped;

typedef struct {
    uint64_t value;
    uint64_t interval;
} broker_timer;

typedef struct {
    uint64_t id;
    pid_t process;
    uint32_t flags;
} broker_watch;

// Comes with a port for the source unless that is a file of an image volume.
typedef struct {
    int64_t offset;
    uint64_t size;
    uint64_t vmsize;
    uint64_t dev;
    uint64_t ino;
} broker_sign_prepare;

typedef struct {
    uint64_t image_id;
    uint64_t slot_base;
    uint64_t slot_size;
} broker_sign_reply;

typedef struct {
    bool has_termios;
    bool has_window;
    struct termios termios;
    struct winsize window;
} broker_pty_open_master;

typedef struct {
    uint32_t pty;
    bool no_controlling;
    bool privileged;
} broker_pty_open_slave;

typedef struct {
    uint64_t device;
    uint64_t inode;
} broker_pty_identify;

typedef struct {
    darwin_pty_endpoint endpoint;
    uint32_t size;
    bool nonblocking;
    bool blocked;
} broker_pty_read;

typedef struct {
    darwin_pty_endpoint endpoint;
    bool blocked;
    darwin_pty_control control;
} broker_pty_control;

typedef struct {
    uint32_t pty;
    uint32_t mode;
    bool set;
} broker_pty_mode;

typedef struct {
    // The queue became empty.
    uint32_t clear_marker;
    uint32_t reserved;
} broker_pty_read_reply;

int fileport_makeport(int fd, mach_port_t *port);
int fileport_makefd(mach_port_t port);
