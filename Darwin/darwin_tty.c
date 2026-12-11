#include "darwin_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <readpassphrase.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define TTYDEFCHARS
#include <sys/ttydefaults.h>

#define TIOCGSID _IOR('t', 99, int)

enum : size_t {
    // Input the line discipline holds before writers block, as TTYHOG in XNU.
    TTY_HOG = 1024,
    TTY_OUTPUT_HOG = 65536,
};

enum : int {
    TTY_QUOTE = 0x100,
    TTY_MAJOR = 16,
};

typedef struct {
    uint16_t *data;
    size_t start;
    size_t end;
    size_t capacity;
} tty_queue;

struct darwin_tty {
    darwin_container *container;
    _Atomic uint32_t refs;
    unsigned index;
    char name[16];
    struct timespec created;
    // The user the terminal belongs to: who opened the pseudo-terminal or whose session it controls.
    _Atomic uid_t owner;
    pthread_mutex_t lock;
    // Host writers wait here for input space.
    pthread_cond_t space;
    darwin_waitqueue queue;
    int notify[2];
    // Guarded by `lock`.
    struct termios termios;
    struct winsize winsize;
    tty_queue input;
    tty_queue line;
    tty_queue output;
    bool literal_next;
    bool output_stopped;
    bool retyping;
    size_t column;
    size_t echo_column;
    size_t echo_count;
    uint32_t opens;
    bool opened;
    bool hungup;
    // Guarded by the container lock.
    pid_t session;
    pid_t pgrp;
    // Guarded by the registry lock.
    struct darwin_tty *next;
};

typedef struct darwin_tty darwin_tty;

static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static darwin_tty *registry;

// MARK: - Queues

static size_t queue_count(const tty_queue *queue) {
    return queue->end - queue->start;
}

static void queue_push(tty_queue *queue, int c) {
    if (queue->end == queue->capacity) {
        if (queue->start > 0) {
            memmove(queue->data, queue->data + queue->start, queue_count(queue) * sizeof(uint16_t));
            queue->end -= queue->start;
            queue->start = 0;
        } else {
            queue->capacity = queue->capacity == 0 ? 256 : queue->capacity * 2;
            queue->data = realloc(queue->data, queue->capacity * sizeof(uint16_t));
        }
    }
    queue->data[queue->end++] = (uint16_t)c;
}

static int queue_shift(tty_queue *queue) {
    if (queue->start == queue->end) {
        return -1;
    }
    int c = queue->data[queue->start++];
    if (queue->start == queue->end) {
        queue->start = queue->end = 0;
    }
    return c;
}

static int queue_pop(tty_queue *queue) {
    if (queue->start == queue->end) {
        return -1;
    }
    int c = queue->data[--queue->end];
    if (queue->start == queue->end) {
        queue->start = queue->end = 0;
    }
    return c;
}

static void queue_clear(tty_queue *queue) {
    queue->start = queue->end = 0;
}

// MARK: - Lifetime

static darwin_tty *tty_retain(darwin_tty *tty) {
    atomic_fetch_add_explicit(&tty->refs, 1, memory_order_relaxed);
    return tty;
}

static void tty_release(darwin_tty *tty) {
    if (atomic_fetch_sub_explicit(&tty->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    pthread_mutex_destroy(&tty->lock);
    pthread_cond_destroy(&tty->space);
    pthread_mutex_destroy(&tty->queue.lock);
    close(tty->notify[0]);
    close(tty->notify[1]);
    free(tty->input.data);
    free(tty->line.data);
    free(tty->output.data);
    free(tty);
}

static bool tty_ended_locked(const darwin_tty *tty) {
    return tty->hungup || (tty->opened && tty->opens == 0);
}

static void tty_notify(darwin_tty *tty) {
    char byte = 0;
    (void)write(tty->notify[1], &byte, 1);
    darwin_waitqueue_wake(&tty->queue);
}

static bool input_full_locked(const darwin_tty *tty) {
    size_t pending = queue_count(&tty->input) + queue_count(&tty->line);
    return pending >= TTY_HOG - 2 && (queue_count(&tty->input) > 0 || (tty->termios.c_lflag & ICANON) == 0);
}

// MARK: - Output

static bool char_continues(int c) {
    return (c & 0xC0) == 0x80;
}

static void output_locked(darwin_tty *tty, int c) {
    const struct termios *t = &tty->termios;
    bool flushing = (t->c_lflag & FLUSHO) != 0;
    if ((t->c_oflag & OPOST) == 0) {
        if (!flushing) {
            queue_push(&tty->output, c & 0xFF);
        }
        return;
    }
    c &= 0xFF;
    if (c == '\t' && (t->c_oflag & OXTABS) != 0) {
        size_t spaces = 8 - (tty->column & 7);
        for (size_t index = 0; index < spaces && !flushing; ++index) {
            queue_push(&tty->output, ' ');
        }
        tty->column += spaces;
        return;
    }
    if (c == CEOT && (t->c_oflag & ONOEOT) != 0) {
        return;
    }
    if (c == '\n' && (t->c_oflag & ONLCR) != 0) {
        if (!flushing) {
            queue_push(&tty->output, '\r');
        }
    } else if (c == '\r' && (t->c_oflag & OCRNL) != 0) {
        c = '\n';
    } else if (c == '\r' && (t->c_oflag & ONOCR) != 0 && tty->column == 0) {
        return;
    }
    if (!flushing) {
        queue_push(&tty->output, c);
    }
    switch (c) {
    case '\b':
        if (tty->column > 0) {
            tty->column--;
        }
        break;
    case '\n':
        if ((t->c_oflag & (ONLCR | ONLRET)) != 0) {
            tty->column = 0;
        }
        break;
    case '\r':
        tty->column = 0;
        break;
    case '\t':
        tty->column = (tty->column + 8) & ~(size_t)7;
        break;
    default:
        if (c >= ' ' && c != 0x7F && !((t->c_iflag & IUTF8) != 0 && char_continues(c))) {
            tty->column++;
        }
        break;
    }
}

static void echo_locked(darwin_tty *tty, int c) {
    if (!tty->retyping) {
        tty->termios.c_lflag &= ~(tcflag_t)FLUSHO;
    }
    tcflag_t lflag = tty->termios.c_lflag;
    if ((lflag & ECHO) == 0 && (c != '\n' || (lflag & ECHONL) == 0)) {
        return;
    }
    int plain = c & 0xFF;
    if ((lflag & ECHOCTL) != 0 && ((plain <= 037 && c != '\t' && c != '\n') || plain == 0177)) {
        output_locked(tty, '^');
        c = plain == 0177 ? '?' : plain + 'A' - 1;
    }
    output_locked(tty, c);
}

static void retype_locked(darwin_tty *tty) {
    cc_t reprint = tty->termios.c_cc[VREPRINT];
    if (reprint != _POSIX_VDISABLE) {
        echo_locked(tty, reprint);
    }
    output_locked(tty, '\n');
    for (size_t index = tty->input.start; index < tty->input.end; ++index) {
        echo_locked(tty, tty->input.data[index]);
    }
    for (size_t index = tty->line.start; index < tty->line.end; ++index) {
        echo_locked(tty, tty->line.data[index]);
    }
    tty->echo_count = queue_count(&tty->line);
    tty->echo_column = 0;
}

static void rubout_locked(darwin_tty *tty, int count) {
    while (count-- > 0) {
        output_locked(tty, '\b');
        output_locked(tty, ' ');
        output_locked(tty, '\b');
    }
}

static void rub_locked(darwin_tty *tty, int c) {
    struct termios *t = &tty->termios;
    if ((t->c_lflag & ECHO) == 0) {
        return;
    }
    t->c_lflag &= ~(tcflag_t)FLUSHO;
    if ((t->c_lflag & ECHOE) != 0) {
        if (tty->echo_count == 0) {
            retype_locked(tty);
            return;
        }
        if (c == ('\t' | TTY_QUOTE) || c == ('\n' | TTY_QUOTE)) {
            rubout_locked(tty, 2);
        } else {
            c &= 0xFF;
            if (c == '\t') {
                if (tty->echo_count < queue_count(&tty->line)) {
                    retype_locked(tty);
                    return;
                }
                size_t saved = tty->column;
                tty->retyping = true;
                t->c_lflag |= FLUSHO;
                tty->column = tty->echo_column;
                for (size_t index = tty->line.start; index < tty->line.end; ++index) {
                    echo_locked(tty, tty->line.data[index]);
                }
                t->c_lflag &= ~(tcflag_t)FLUSHO;
                tty->retyping = false;
                size_t back = saved - tty->column;
                tty->column = saved;
                for (size_t index = 0; index < back && index < 8; ++index) {
                    output_locked(tty, '\b');
                }
            } else if (c < ' ' || c == 0x7F) {
                if ((t->c_lflag & ECHOCTL) != 0) {
                    rubout_locked(tty, 2);
                }
            } else if (!((t->c_iflag & IUTF8) != 0 && char_continues(c))) {
                rubout_locked(tty, 1);
            }
        }
    } else {
        echo_locked(tty, t->c_cc[VERASE]);
    }
    tty->echo_count--;
}

// MARK: - Input

static bool cc_equal(cc_t value, int c) {
    return value != _POSIX_VDISABLE && c == value;
}

static bool line_break(const struct termios *t, int c) {
    return c == '\n' || cc_equal(t->c_cc[VEOF], c) || cc_equal(t->c_cc[VEOL], c) ||
           (cc_equal(t->c_cc[VEOL2], c) && (t->c_lflag & IEXTEN) != 0);
}

static void flush_locked(darwin_tty *tty, int which) {
    if ((which & FREAD) != 0) {
        queue_clear(&tty->input);
        queue_clear(&tty->line);
        tty->literal_next = false;
        tty->echo_count = 0;
        pthread_cond_broadcast(&tty->space);
    }
    if ((which & FWRITE) != 0) {
        queue_clear(&tty->output);
    }
}

static bool word_char(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static void erase_word_locked(darwin_tty *tty) {
    int c;
    while ((c = queue_pop(&tty->line)) == ' ' || c == '\t') {
        rub_locked(tty, c);
    }
    if (c < 0) {
        return;
    }
    rub_locked(tty, c);
    c = queue_pop(&tty->line);
    if (c < 0) {
        return;
    }
    if (c == ' ' || c == '\t') {
        queue_push(&tty->line, c);
        return;
    }
    bool alternate = (tty->termios.c_lflag & ALTWERASE) != 0;
    bool kind = word_char(c);
    do {
        rub_locked(tty, c);
        c = queue_pop(&tty->line);
        if (c < 0) {
            return;
        }
    } while (c != ' ' && c != '\t' && (!alternate || word_char(c) == kind));
    queue_push(&tty->line, c);
}

// Processes one byte typed on the terminal, collecting signals for the foreground group in `signals`.
static void input_locked(darwin_tty *tty, int c, uint64_t *signals) {
    struct termios *t = &tty->termios;
    tcflag_t iflag = t->c_iflag;
    tcflag_t lflag = t->c_lflag;
    const cc_t *cc = t->c_cc;
    if ((iflag & ISTRIP) != 0) {
        c &= 0x7F;
    }
    if (tty->literal_next) {
        tty->literal_next = false;
        c |= TTY_QUOTE;
    } else if ((lflag & IEXTEN) != 0) {
        if (cc_equal(cc[VLNEXT], c)) {
            if ((lflag & ECHO) != 0) {
                if ((lflag & ECHOE) != 0) {
                    output_locked(tty, '^');
                    output_locked(tty, '\b');
                } else {
                    echo_locked(tty, c);
                }
            }
            tty->literal_next = true;
            goto endcase;
        }
        if (cc_equal(cc[VDISCARD], c)) {
            if ((lflag & FLUSHO) != 0) {
                t->c_lflag &= ~(tcflag_t)FLUSHO;
            } else {
                flush_locked(tty, FWRITE);
                echo_locked(tty, c);
                if (queue_count(&tty->input) + queue_count(&tty->line) > 0) {
                    retype_locked(tty);
                }
                t->c_lflag |= FLUSHO;
            }
            return;
        }
    }
    if ((lflag & ISIG) != 0) {
        if (cc_equal(cc[VINTR], c) || cc_equal(cc[VQUIT], c)) {
            if ((lflag & NOFLSH) == 0) {
                flush_locked(tty, FREAD | FWRITE);
            }
            echo_locked(tty, c);
            *signals |= 1ULL << (cc_equal(cc[VINTR], c) ? SIGINT : SIGQUIT);
            goto endcase;
        }
        if (cc_equal(cc[VSUSP], c)) {
            if ((lflag & NOFLSH) == 0) {
                flush_locked(tty, FREAD);
            }
            echo_locked(tty, c);
            *signals |= 1ULL << SIGTSTP;
            goto endcase;
        }
    }
    if ((iflag & IXON) != 0) {
        if (cc_equal(cc[VSTOP], c)) {
            if (!tty->output_stopped) {
                tty->output_stopped = true;
                return;
            }
            if (!cc_equal(cc[VSTART], c)) {
                return;
            }
            goto endcase;
        }
        if (cc_equal(cc[VSTART], c)) {
            goto restart;
        }
    }
    if (c == '\r') {
        if ((iflag & IGNCR) != 0) {
            return;
        }
        if ((iflag & ICRNL) != 0) {
            c = '\n';
        }
    } else if (c == '\n' && (iflag & INLCR) != 0) {
        c = '\r';
    }
    if ((lflag & ICANON) != 0) {
        if (cc_equal(cc[VERASE], c)) {
            if (queue_count(&tty->line) > 0) {
                if ((iflag & IUTF8) != 0) {
                    int erased;
                    do {
                        erased = queue_pop(&tty->line);
                        rub_locked(tty, erased);
                    } while (queue_count(&tty->line) > 0 && char_continues(erased));
                } else {
                    rub_locked(tty, queue_pop(&tty->line));
                }
            }
            goto endcase;
        }
        if (cc_equal(cc[VKILL], c)) {
            if ((lflag & ECHOKE) != 0 && queue_count(&tty->line) == tty->echo_count && (lflag & ECHOPRT) == 0) {
                while (queue_count(&tty->line) > 0) {
                    rub_locked(tty, queue_pop(&tty->line));
                }
            } else {
                echo_locked(tty, c);
                if ((lflag & (ECHOK | ECHOKE)) != 0) {
                    echo_locked(tty, '\n');
                }
                queue_clear(&tty->line);
                tty->echo_count = 0;
            }
            goto endcase;
        }
        if ((lflag & IEXTEN) != 0) {
            if (cc_equal(cc[VWERASE], c)) {
                erase_word_locked(tty);
                goto endcase;
            }
            if (cc_equal(cc[VREPRINT], c)) {
                retype_locked(tty);
                goto endcase;
            }
            if (cc_equal(cc[VSTATUS], c)) {
                if ((lflag & ISIG) != 0) {
                    *signals |= 1ULL << SIGINFO;
                }
                goto endcase;
            }
        }
    }
    if (queue_count(&tty->input) + queue_count(&tty->line) >= MAX_INPUT) {
        if ((iflag & IMAXBEL) != 0 && queue_count(&tty->output) < TTY_OUTPUT_HOG) {
            output_locked(tty, CTRL('g'));
        }
        goto endcase;
    }
    if ((lflag & ICANON) == 0) {
        queue_push(&tty->input, c);
        echo_locked(tty, c);
        goto endcase;
    }
    queue_push(&tty->line, c);
    if (line_break(t, c)) {
        tty->echo_count = 0;
        while (queue_count(&tty->line) > 0) {
            queue_push(&tty->input, queue_shift(&tty->line));
        }
    } else if (tty->echo_count++ == 0) {
        tty->echo_column = tty->column;
    }
    size_t column = tty->column;
    echo_locked(tty, c);
    if (cc_equal(cc[VEOF], c) && (lflag & ECHO) != 0) {
        size_t back = tty->column - column < 2 ? tty->column - column : 2;
        while (back-- > 0) {
            output_locked(tty, '\b');
        }
    }
endcase:
    if (tty->output_stopped && (iflag & IXANY) == 0 && cc[VSTART] != cc[VSTOP]) {
        return;
    }
restart:
    t->c_lflag &= ~(tcflag_t)FLUSHO;
    tty->output_stopped = false;
}

// MARK: - Sessions

static darwin_tty *controlling_locked(darwin_process *process) {
    darwin_process *leader = darwin_process_find_locked(process->container, process->sid);
    return leader == nullptr ? nullptr : leader->tty;
}

bool darwin_pgrp_orphaned_locked(darwin_container *container, pid_t pgid) {
    for (darwin_process *member = container->processes; member != nullptr; member = member->next) {
        if (member->pgid != pgid || member->state != DARWIN_PROCESS_RUNNING || member->ppid == 0) {
            continue;
        }
        darwin_process *parent = darwin_process_find_locked(container, member->ppid);
        if (parent != nullptr && parent->pgid != pgid && parent->sid == member->sid) {
            return false;
        }
    }
    return true;
}

static void post_signals(darwin_tty *tty, uint64_t signals) {
    if (signals == 0) {
        return;
    }
    darwin_container *container = tty->container;
    pthread_mutex_lock(&container->lock);
    if (tty->pgrp != 0) {
        for (int signal = 1; signal < NSIG; ++signal) {
            if ((signals & (1ULL << signal)) != 0) {
                darwin_signal_group_locked(container, tty->pgrp, signal);
            }
        }
    }
    pthread_mutex_unlock(&container->lock);
}

// Stops a background process of the terminal's session that touches it with `signal` (SIGTTIN or SIGTTOU) until it
// is moved to the foreground. Returns 0 to proceed or an errno value.
static int job_control(darwin_tty *tty, int signal) {
    darwin_thread *thread = darwin_thread_current();
    if (thread == nullptr) {
        return 0;
    }
    darwin_process *process = thread->process;
    darwin_container *container = tty->container;
    for (;;) {
        pthread_mutex_lock(&container->lock);
        if (tty->session == 0 || process->sid != tty->session || process->pgid == tty->pgrp) {
            pthread_mutex_unlock(&container->lock);
            return 0;
        }
        if (process->signals.actions[signal].sa_handler == SIG_IGN || sigismember(&thread->mask, signal)) {
            pthread_mutex_unlock(&container->lock);
            return signal == SIGTTIN ? EIO : 0;
        }
        if (darwin_pgrp_orphaned_locked(container, process->pgid)) {
            pthread_mutex_unlock(&container->lock);
            return EIO;
        }
        darwin_signal_group_locked(container, process->pgid, signal);
        pthread_mutex_unlock(&container->lock);
        if (darwin_signals_settle(true)) {
            return EINTR;
        }
    }
}

static bool group_stopped_locked(darwin_container *container, pid_t pgid) {
    for (darwin_process *member = container->processes; member != nullptr; member = member->next) {
        if (member->pgid == pgid && member->state == DARWIN_PROCESS_RUNNING && member->stopped) {
            return true;
        }
    }
    return false;
}

static void hang_up_orphan_locked(darwin_container *container, pid_t pgid, bool was_linked) {
    if (!was_linked || !darwin_pgrp_orphaned_locked(container, pgid) || !group_stopped_locked(container, pgid)) {
        return;
    }
    darwin_signal_group_locked(container, pgid, SIGHUP);
    darwin_signal_group_locked(container, pgid, SIGCONT);
}

void darwin_session_exit_locked(darwin_process *process) {
    darwin_container *container = process->container;
    darwin_tty *tty = process->tty;
    if (tty != nullptr) {
        process->tty = nullptr;
        if (tty->pgrp != 0) {
            darwin_signal_group_locked(container, tty->pgrp, SIGHUP);
        }
        tty->session = 0;
        tty->pgrp = 0;
        darwin_waitqueue_wake(&tty->queue);
        tty_release(tty);
    }
    darwin_process *parent = process->ppid == 0 ? nullptr : darwin_process_find_locked(container, process->ppid);
    hang_up_orphan_locked(container, process->pgid,
                          parent != nullptr && parent->pgid != process->pgid && parent->sid == process->sid);
    for (darwin_process *child = container->processes; child != nullptr; child = child->next) {
        if (child->ppid == process->pid && child->state == DARWIN_PROCESS_RUNNING) {
            hang_up_orphan_locked(container, child->pgid,
                                  child->pgid != process->pgid && child->sid == process->sid);
        }
    }
}

const char *darwin_tty_name(struct darwin_tty *tty) {
    return tty->name;
}

pid_t darwin_tty_foreground_locked(struct darwin_tty *tty) {
    return tty->pgrp;
}

dev_t darwin_tty_device(struct darwin_tty *tty) {
    return makedev(TTY_MAJOR, tty->index);
}

// MARK: - Device file

static const darwin_file_ops tty_ops;

static darwin_file *tty_file_create(darwin_tty *tty, int flags) {
    tty_retain(tty);
    pthread_mutex_lock(&tty->lock);
    tty->opens++;
    tty->opened = true;
    pthread_mutex_unlock(&tty->lock);
    return darwin_file_create_object(&tty_ops, tty, flags & ~(O_CLOEXEC | O_NOCTTY | O_CREAT | O_TRUNC | O_EXCL),
                                     tty->name);
}

static size_t readable_locked(const darwin_tty *tty) {
    size_t count = queue_count(&tty->input);
    if ((tty->termios.c_lflag & ICANON) == 0 && count < tty->termios.c_cc[VMIN] && tty->termios.c_cc[VTIME] == 0) {
        return 0;
    }
    return count;
}

typedef struct {
    darwin_thread *thread;
    darwin_tty *tty;
    size_t seen;
    uint64_t deadline;
} input_wait;

static bool input_wait_released(void *argument) {
    input_wait *wait = argument;
    darwin_tty *tty = wait->tty;
    darwin_waiter waiter = {.thread = wait->thread};
    darwin_waitqueue_add(&tty->queue, &waiter);
    struct pollfd wake = {.fd = wait->thread->wake[0], .events = POLLIN};
    bool done = true;
    for (;;) {
        if (darwin_signal_interrupts(wait->thread)) {
            done = false;
            break;
        }
        pthread_mutex_lock(&tty->lock);
        bool changed = queue_count(&tty->input) != wait->seen || tty->hungup || (tty->termios.c_lflag & ICANON) != 0;
        pthread_mutex_unlock(&tty->lock);
        uint64_t now = darwin_monotonic_ns();
        if (changed || now >= wait->deadline) {
            break;
        }
        (void)poll(&wake, 1, (int)((wait->deadline - now + 999999) / 1000000));
        char drain[64];
        while (read(wake.fd, drain, sizeof(drain)) > 0) {
        }
    }
    darwin_waitqueue_remove(&tty->queue, &waiter);
    return done;
}

// Waits until the input differs from `seen` bytes or `deadline` passes. Returns 0 or EINTR.
static int wait_input(darwin_tty *tty, size_t seen, uint64_t deadline) {
    darwin_thread *thread = darwin_thread_current();
    input_wait wait = {.thread = thread, .tty = tty, .seen = seen, .deadline = deadline};
    if (darwin_block(input_wait_released, &wait, sizeof(wait))) {
        return 0;
    }
    return darwin_signals_settle(true) ? EINTR : 0;
}

static ssize_t tty_read(darwin_file *file, void *buffer, size_t size) {
    darwin_tty *tty = file->object;
    int error = job_control(tty, SIGTTIN);
    if (error != 0) {
        errno = error;
        return -1;
    }
    bool blocking = darwin_thread_current() != nullptr;
    uint64_t deadline = 0;
    bool expired = false;
    uint8_t *bytes = buffer;
    for (;;) {
        pthread_mutex_lock(&tty->lock);
        const struct termios *t = &tty->termios;
        if (tty->hungup) {
            pthread_mutex_unlock(&tty->lock);
            return 0;
        }
        size_t count = queue_count(&tty->input);
        bool canonical = (t->c_lflag & ICANON) != 0;
        if (!canonical && !expired) {
            size_t minimum = t->c_cc[VMIN];
            uint64_t interval = (uint64_t)t->c_cc[VTIME] * 100000000;
            if (count == 0 && minimum == 0 && interval == 0) {
                pthread_mutex_unlock(&tty->lock);
                return 0;
            }
            bool ready = minimum == 0 ? count > 0 : count >= minimum;
            if (!ready && interval != 0 && (minimum == 0 || count > 0)) {
                pthread_mutex_unlock(&tty->lock);
                if (!blocking) {
                    errno = EAGAIN;
                    return -1;
                }
                uint64_t now = darwin_monotonic_ns();
                if (minimum > 0 || deadline == 0) {
                    deadline = now + interval;
                }
                error = wait_input(tty, count, deadline);
                if (error != 0) {
                    errno = error;
                    return -1;
                }
                expired = darwin_monotonic_ns() >= deadline;
                continue;
            }
            if (!ready) {
                pthread_mutex_unlock(&tty->lock);
                errno = EAGAIN;
                return -1;
            }
        }
        if (count == 0) {
            pthread_mutex_unlock(&tty->lock);
            if (expired) {
                return 0;
            }
            errno = EAGAIN;
            return -1;
        }
        size_t done = 0;
        while (done < size) {
            int c = queue_shift(&tty->input);
            if (c < 0) {
                break;
            }
            if (canonical && cc_equal(t->c_cc[VEOF], c)) {
                break;
            }
            bytes[done++] = (uint8_t)c;
            if (canonical && line_break(t, c)) {
                break;
            }
        }
        pthread_cond_broadcast(&tty->space);
        pthread_mutex_unlock(&tty->lock);
        darwin_waitqueue_wake(&tty->queue);
        return (ssize_t)done;
    }
}

static ssize_t tty_write(darwin_file *file, const void *buffer, size_t size) {
    darwin_tty *tty = file->object;
    pthread_mutex_lock(&tty->lock);
    bool tostop = (tty->termios.c_lflag & TOSTOP) != 0;
    pthread_mutex_unlock(&tty->lock);
    if (tostop) {
        int error = job_control(tty, SIGTTOU);
        if (error != 0) {
            errno = error;
            return -1;
        }
    }
    pthread_mutex_lock(&tty->lock);
    if (tty->hungup) {
        pthread_mutex_unlock(&tty->lock);
        errno = EIO;
        return -1;
    }
    size_t queued = queue_count(&tty->output);
    if (queued >= TTY_OUTPUT_HOG) {
        pthread_mutex_unlock(&tty->lock);
        errno = EAGAIN;
        return -1;
    }
    size_t count = size < TTY_OUTPUT_HOG - queued ? size : TTY_OUTPUT_HOG - queued;
    const uint8_t *bytes = buffer;
    for (size_t index = 0; index < count; ++index) {
        output_locked(tty, bytes[index]);
    }
    tty->echo_count = 0;
    bool notify = queued == 0 && queue_count(&tty->output) > 0 && !tty->output_stopped;
    pthread_mutex_unlock(&tty->lock);
    if (notify) {
        tty_notify(tty);
    }
    return (ssize_t)count;
}

static short tty_poll(darwin_file *file, short events) {
    darwin_tty *tty = file->object;
    short ready = 0;
    pthread_mutex_lock(&tty->lock);
    if (tty->hungup) {
        ready = (short)(POLLHUP | (events & (POLLIN | POLLRDNORM)));
    } else {
        if (readable_locked(tty) > 0) {
            ready |= events & (POLLIN | POLLRDNORM);
        }
        if (queue_count(&tty->output) < TTY_OUTPUT_HOG) {
            ready |= events & (POLLOUT | POLLWRNORM);
        }
    }
    pthread_mutex_unlock(&tty->lock);
    return ready;
}

static darwin_waitqueue *tty_waitqueue(darwin_file *file) {
    return &((darwin_tty *)file->object)->queue;
}

static void set_attributes_locked(darwin_tty *tty, const struct termios *attributes, uint64_t *signals) {
    bool was_canonical = (tty->termios.c_lflag & ICANON) != 0;
    tcflag_t flushing = tty->termios.c_lflag & FLUSHO;
    tty->termios = *attributes;
    tty->termios.c_lflag = (attributes->c_lflag & ~(tcflag_t)(FLUSHO | PENDIN)) | flushing;
    bool canonical = (tty->termios.c_lflag & ICANON) != 0;
    if (was_canonical && !canonical) {
        while (queue_count(&tty->line) > 0) {
            queue_push(&tty->input, queue_shift(&tty->line));
        }
        tty->echo_count = 0;
    } else if (!was_canonical && canonical && queue_count(&tty->input) > 0) {
        tty_queue pending = tty->input;
        tty->input = (tty_queue){};
        for (size_t index = pending.start; index < pending.end; ++index) {
            input_locked(tty, pending.data[index] & 0xFF, signals);
        }
        free(pending.data);
    }
    pthread_cond_broadcast(&tty->space);
}

static int tty_ioctl(darwin_file *file, unsigned long request, void *argument) {
    darwin_tty *tty = file->object;
    darwin_container *container = tty->container;
    darwin_thread *thread = darwin_thread_current();
    darwin_process *process = thread == nullptr ? nullptr : thread->process;
    switch (request) {
    case TIOCFLUSH:
    case TIOCSTOP:
    case TIOCSTART:
    case TIOCSETA:
    case TIOCSETAW:
    case TIOCSETAF:
    case TIOCSETD:
    case TIOCSPGRP:
    case TIOCSTI:
    case TIOCSWINSZ: {
        int error = job_control(tty, SIGTTOU);
        if (error != 0) {
            errno = error;
            return -1;
        }
        break;
    }
    default:
        break;
    }
    int error = 0;
    uint64_t signals = 0;
    bool notify = false;
    switch (request) {
    case TIOCGETA:
        pthread_mutex_lock(&tty->lock);
        *(struct termios *)argument = tty->termios;
        pthread_mutex_unlock(&tty->lock);
        return 0;
    case TIOCSETA:
    case TIOCSETAW:
    case TIOCSETAF:
        pthread_mutex_lock(&tty->lock);
        if (request == TIOCSETAF) {
            flush_locked(tty, FREAD);
        }
        set_attributes_locked(tty, argument, &signals);
        notify = queue_count(&tty->output) > 0;
        pthread_mutex_unlock(&tty->lock);
        break;
    case TIOCGWINSZ:
        pthread_mutex_lock(&tty->lock);
        *(struct winsize *)argument = tty->winsize;
        pthread_mutex_unlock(&tty->lock);
        return 0;
    case TIOCSWINSZ: {
        pthread_mutex_lock(&tty->lock);
        bool changed = memcmp(&tty->winsize, argument, sizeof(struct winsize)) != 0;
        tty->winsize = *(const struct winsize *)argument;
        pthread_mutex_unlock(&tty->lock);
        if (changed) {
            signals |= 1ULL << SIGWINCH;
        }
        break;
    }
    case TIOCGPGRP:
    case TIOCGSID:
    case TIOCSPGRP:
    case TIOCSCTTY:
    case TIOCNOTTY:
        if (process == nullptr) {
            errno = ENOTTY;
            return -1;
        }
        pthread_mutex_lock(&container->lock);
        if (request == TIOCSCTTY) {
            if (process->pid != process->sid || process->tty != nullptr || tty->session != 0) {
                error = process->tty == tty ? 0 : EPERM;
            } else {
                process->tty = tty_retain(tty);
                tty->session = process->sid;
                tty->pgrp = process->pgid;
            }
        } else if (tty->session == 0 || tty->session != process->sid) {
            error = ENOTTY;
        } else if (request == TIOCGPGRP) {
            *(int *)argument = tty->pgrp;
        } else if (request == TIOCGSID) {
            *(int *)argument = tty->session;
        } else if (request == TIOCSPGRP) {
            pid_t pgrp = *(const int *)argument;
            error = EPERM;
            for (darwin_process *member = container->processes; member != nullptr; member = member->next) {
                if (member->pgid == pgrp && member->sid == process->sid && member->state == DARWIN_PROCESS_RUNNING) {
                    error = 0;
                    break;
                }
            }
            if (error == 0) {
                tty->pgrp = pgrp;
            }
        } else if (process->pid == process->sid) {
            if (tty->pgrp != 0) {
                darwin_signal_group_locked(container, tty->pgrp, SIGHUP);
                darwin_signal_group_locked(container, tty->pgrp, SIGCONT);
            }
            process->tty = nullptr;
            tty->session = 0;
            tty->pgrp = 0;
            tty_release(tty);
        }
        pthread_mutex_unlock(&container->lock);
        break;
    case FIONREAD:
        pthread_mutex_lock(&tty->lock);
        *(int *)argument = (int)readable_locked(tty);
        pthread_mutex_unlock(&tty->lock);
        return 0;
    case TIOCOUTQ:
        pthread_mutex_lock(&tty->lock);
        *(int *)argument = (int)queue_count(&tty->output);
        pthread_mutex_unlock(&tty->lock);
        return 0;
    case TIOCSTI:
        if ((file->flags & O_ACCMODE) == O_WRONLY) {
            error = EPERM;
            break;
        }
        if (process != nullptr) {
            pthread_mutex_lock(&container->lock);
            bool controlling = tty->session != 0 && tty->session == process->sid;
            pthread_mutex_unlock(&container->lock);
            if (!controlling) {
                error = EACCES;
                break;
            }
        }
        pthread_mutex_lock(&tty->lock);
        input_locked(tty, *(const unsigned char *)argument, &signals);
        notify = queue_count(&tty->output) > 0;
        pthread_mutex_unlock(&tty->lock);
        break;
    case TIOCFLUSH: {
        int which = *(const int *)argument & (FREAD | FWRITE);
        pthread_mutex_lock(&tty->lock);
        flush_locked(tty, which == 0 ? FREAD | FWRITE : which);
        pthread_mutex_unlock(&tty->lock);
        break;
    }
    case TIOCSTOP:
    case TIOCSTART:
        pthread_mutex_lock(&tty->lock);
        tty->output_stopped = request == TIOCSTOP;
        notify = !tty->output_stopped && queue_count(&tty->output) > 0;
        pthread_mutex_unlock(&tty->lock);
        break;
    case TIOCGETD:
        *(int *)argument = TTYDISC;
        return 0;
    case TIOCSETD:
    case TIOCDRAIN:
    case TIOCEXCL:
    case TIOCNXCL:
    case TIOCSBRK:
    case TIOCCBRK:
    case TIOCSDTR:
    case TIOCCDTR:
        return 0;
    default:
        errno = ENOTTY;
        return -1;
    }
    darwin_waitqueue_wake(&tty->queue);
    if (notify) {
        tty_notify(tty);
    }
    post_signals(tty, signals);
    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}

static int tty_stat(darwin_file *file, struct stat *info) {
    darwin_tty *tty = file->object;
    *info = (struct stat){
        .st_mode = S_IFCHR | 0620,
        .st_nlink = 1,
        .st_uid = atomic_load_explicit(&tty->owner, memory_order_relaxed),
        .st_gid = 4,
        .st_rdev = makedev(TTY_MAJOR, tty->index),
        .st_ino = (ino_t)tty->index + 1,
        .st_atimespec = tty->created,
        .st_mtimespec = tty->created,
        .st_ctimespec = tty->created,
        .st_birthtimespec = tty->created,
        .st_blksize = 65536,
    };
    return 0;
}

static void tty_file_release(darwin_file *file) {
    darwin_tty *tty = file->object;
    pthread_mutex_lock(&tty->lock);
    tty->opens--;
    bool ended = tty->opens == 0;
    if (ended) {
        pthread_cond_broadcast(&tty->space);
    }
    pthread_mutex_unlock(&tty->lock);
    if (ended) {
        tty_notify(tty);
    }
    tty_release(tty);
}

static const darwin_file_ops tty_ops = {
    .read = tty_read,
    .write = tty_write,
    .poll = tty_poll,
    .waitqueue = tty_waitqueue,
    .ioctl = tty_ioctl,
    .stat = tty_stat,
    .release = tty_file_release,
};

int darwin_tty_install(darwin_process *process, struct darwin_tty *tty, int fd) {
    return darwin_fd_install(process, tty_file_create(tty, O_RDWR), fd, false) < 0 ? errno : 0;
}

int darwin_tty_make_controlling(darwin_process *process, struct darwin_tty *tty) {
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    int error = tty->session != 0 || process->tty != nullptr ? EPERM : 0;
    if (error == 0) {
        process->tty = tty_retain(tty);
        atomic_store_explicit(&tty->owner, darwin_process_cred(process)->ruid, memory_order_relaxed);
        tty->session = process->sid;
        tty->pgrp = process->pgid;
    }
    pthread_mutex_unlock(&container->lock);
    return error;
}

// MARK: - Pseudo-terminals

enum : int {
    PTY_MASTER_MAJOR = 15,
};

static darwin_tty *tty_create(darwin_container *container, unsigned short columns, unsigned short rows,
                              int *error_out);

static ssize_t master_read(darwin_file *file, void *buffer, size_t size) {
    ssize_t result = swipterm_darwin_terminal_read(file->object, buffer, size);
    if (result < 0) {
        errno = (int)-result;
        return -1;
    }
    return result;
}

static ssize_t master_write(darwin_file *file, const void *buffer, size_t size) {
    darwin_tty *tty = file->object;
    const uint8_t *bytes = buffer;
    uint64_t signals = 0;
    pthread_mutex_lock(&tty->lock);
    if (tty_ended_locked(tty)) {
        pthread_mutex_unlock(&tty->lock);
        errno = EIO;
        return -1;
    }
    size_t done = 0;
    while (done < size && !input_full_locked(tty)) {
        input_locked(tty, bytes[done++], &signals);
    }
    bool notify = queue_count(&tty->output) > 0 && !tty->output_stopped;
    pthread_mutex_unlock(&tty->lock);
    if (done == 0) {
        errno = EAGAIN;
        return -1;
    }
    darwin_waitqueue_wake(&tty->queue);
    if (notify) {
        tty_notify(tty);
    }
    post_signals(tty, signals);
    return (ssize_t)done;
}

static short master_poll(darwin_file *file, short events) {
    darwin_tty *tty = file->object;
    short ready = 0;
    pthread_mutex_lock(&tty->lock);
    if (!tty->output_stopped && queue_count(&tty->output) > 0) {
        ready |= events & (POLLIN | POLLRDNORM);
    }
    if (tty_ended_locked(tty)) {
        ready |= (short)(POLLHUP | (events & (POLLIN | POLLRDNORM)));
    } else if (!input_full_locked(tty)) {
        ready |= events & (POLLOUT | POLLWRNORM);
    }
    pthread_mutex_unlock(&tty->lock);
    return ready;
}

static int master_ioctl(darwin_file *file, unsigned long request, void *argument) {
    darwin_tty *tty = file->object;
    switch (request) {
    case TIOCPTYGRANT:
    case TIOCPTYUNLK:
        return 0;
    case TIOCPTYGNAME:
        strlcpy(argument, tty->name, 128);
        return 0;
    default:
        return tty_ioctl(file, request, argument);
    }
}

static int master_stat(darwin_file *file, struct stat *info) {
    darwin_tty *tty = file->object;
    tty_stat(file, info);
    info->st_mode = S_IFCHR | 0666;
    info->st_rdev = makedev(PTY_MASTER_MAJOR, tty->index);
    return 0;
}

static void master_release(darwin_file *file) {
    swipterm_darwin_terminal_release(file->object);
}

static const darwin_file_ops master_ops = {
    .read = master_read,
    .write = master_write,
    .poll = master_poll,
    .waitqueue = tty_waitqueue,
    .ioctl = master_ioctl,
    .stat = master_stat,
    .release = master_release,
};

// Returns the retained terminal of the container at /dev/ttysNNN.
static darwin_tty *tty_lookup(darwin_container *container, const char *path) {
    pthread_mutex_lock(&registry_lock);
    darwin_tty *found = nullptr;
    for (darwin_tty *tty = registry; tty != nullptr; tty = tty->next) {
        if (tty->container == container && strcmp(tty->name, path) == 0) {
            found = tty_retain(tty);
            break;
        }
    }
    pthread_mutex_unlock(&registry_lock);
    return found;
}

void darwin_tty_visit(darwin_container *container, void (*visit)(void *context, const char *path), void *context) {
    pthread_mutex_lock(&registry_lock);
    for (darwin_tty *tty = registry; tty != nullptr; tty = tty->next) {
        if (tty->container == container) {
            visit(context, tty->name);
        }
    }
    pthread_mutex_unlock(&registry_lock);
}

int darwin_tty_chown(darwin_process *process, const char *path, uid_t owner, gid_t group) {
    darwin_tty *tty = tty_lookup(process->container, path);
    if (tty == nullptr) {
        errno = EPERM;
        return -1;
    }
    const darwin_cred *cred = darwin_process_cred(process);
    uid_t current = atomic_load_explicit(&tty->owner, memory_order_relaxed);
    bool permitted = cred->uid == 0 || (cred->uid == current && (owner == (uid_t)-1 || owner == current) &&
                                        (group == (gid_t)-1 || darwin_cred_member(cred, group)));
    if (permitted && owner != (uid_t)-1) {
        atomic_store_explicit(&tty->owner, owner, memory_order_relaxed);
    }
    tty_release(tty);
    if (!permitted) {
        errno = EPERM;
        return -1;
    }
    return 0;
}

darwin_file *darwin_tty_open(darwin_process *process, const char *path, int flags) {
    darwin_container *container = process->container;
    darwin_tty *tty;
    if (strcmp(path, "/dev/ptmx") == 0) {
        int error;
        tty = tty_create(container, 0, 0, &error);
        if (tty == nullptr) {
            errno = error;
            return nullptr;
        }
        atomic_store_explicit(&tty->owner, darwin_process_cred(process)->ruid, memory_order_relaxed);
        return darwin_file_create_object(&master_ops, tty, flags & ~(O_CLOEXEC | O_NOCTTY | O_CREAT | O_TRUNC | O_EXCL),
                                         path);
    }
    if (strcmp(path, "/dev/tty") == 0) {
        pthread_mutex_lock(&container->lock);
        tty = controlling_locked(process);
        if (tty != nullptr) {
            tty_retain(tty);
        }
        pthread_mutex_unlock(&container->lock);
        if (tty == nullptr) {
            errno = ENXIO;
            return nullptr;
        }
    } else {
        tty = tty_lookup(container, path);
        if (tty == nullptr) {
            errno = ENOENT;
            return nullptr;
        }
        if ((flags & O_NOCTTY) == 0) {
            pthread_mutex_lock(&container->lock);
            if (process->pid == process->sid && process->tty == nullptr && tty->session == 0) {
                process->tty = tty_retain(tty);
                tty->session = process->sid;
                tty->pgrp = process->pgid;
            }
            pthread_mutex_unlock(&container->lock);
        }
    }
    darwin_file *file = tty_file_create(tty, flags);
    tty_release(tty);
    return file;
}

int darwin_tty_stat(darwin_container *container, const char *path, struct stat *info) {
    darwin_tty *tty = tty_lookup(container, path);
    if (tty == nullptr) {
        return ENOENT;
    }
    darwin_file file = {.object = tty};
    tty_stat(&file, info);
    tty_release(tty);
    return 0;
}

// MARK: - Shims

int shim_ioctl(int fd, unsigned long request, ...);

int shim_isatty(int fd) {
    struct termios attributes;
    return shim_ioctl(fd, TIOCGETA, &attributes) == 0 ? 1 : 0;
}
DARWIN_SHIM(isatty)

int shim_tcgetattr(int fd, struct termios *attributes) {
    return shim_ioctl(fd, TIOCGETA, attributes);
}
DARWIN_SHIM(tcgetattr)

int shim_tcsetattr(int fd, int action, const struct termios *attributes) {
    action &= ~TCSASOFT;
    unsigned long request = action == TCSANOW     ? TIOCSETA
                            : action == TCSADRAIN ? TIOCSETAW
                            : action == TCSAFLUSH ? TIOCSETAF
                                                  : 0;
    if (request == 0) {
        errno = EINVAL;
        return -1;
    }
    return shim_ioctl(fd, request, (void *)attributes);
}
DARWIN_SHIM(tcsetattr)

pid_t shim_tcgetpgrp(int fd) {
    int pgrp;
    return shim_ioctl(fd, TIOCGPGRP, &pgrp) < 0 ? -1 : pgrp;
}
DARWIN_SHIM(tcgetpgrp)

int shim_tcsetpgrp(int fd, pid_t pgrp) {
    int value = pgrp;
    return shim_ioctl(fd, TIOCSPGRP, &value);
}
DARWIN_SHIM(tcsetpgrp)

int shim_tcdrain(int fd) {
    return shim_ioctl(fd, TIOCDRAIN, nullptr);
}
DARWIN_SHIM(tcdrain)

int shim_tcflush(int fd, int which) {
    int flags = which == TCIFLUSH ? FREAD : which == TCOFLUSH ? FWRITE : which == TCIOFLUSH ? FREAD | FWRITE : 0;
    if (flags == 0) {
        errno = EINVAL;
        return -1;
    }
    return shim_ioctl(fd, TIOCFLUSH, &flags);
}
DARWIN_SHIM(tcflush)

int shim_ttyname_r(int fd, char *buffer, size_t size) {
    darwin_file *file = darwin_fd_borrow(darwin_process_current(), fd);
    if (file == nullptr) {
        return EBADF;
    }
    int error = file->ops != &tty_ops ? ENOTTY : strlcpy(buffer, file->path, size) >= size ? ERANGE : 0;
    darwin_file_put(file);
    return error;
}
DARWIN_SHIM(ttyname_r)

char *shim_ttyname(int fd) {
    darwin_file *file = darwin_fd_borrow(darwin_process_current(), fd);
    if (file == nullptr) {
        return nullptr;
    }
    char *name = file->ops == &tty_ops ? ((darwin_tty *)file->object)->name : nullptr;
    darwin_file_put(file);
    if (name == nullptr) {
        errno = ENOTTY;
    }
    return name;
}
DARWIN_SHIM(ttyname)

pid_t shim_tcgetsid(int fd) {
    int session;
    return shim_ioctl(fd, TIOCGSID, &session) < 0 ? -1 : session;
}
DARWIN_SHIM(tcgetsid)

ssize_t shim_write(int fd, const void *buffer, size_t size);

int shim_tcflow(int fd, int action) {
    switch (action) {
    case TCOOFF:
        return shim_ioctl(fd, TIOCSTOP, nullptr);
    case TCOON:
        return shim_ioctl(fd, TIOCSTART, nullptr);
    case TCIOFF:
    case TCION: {
        struct termios attributes;
        if (shim_tcgetattr(fd, &attributes) < 0) {
            return -1;
        }
        cc_t c = attributes.c_cc[action == TCIOFF ? VSTOP : VSTART];
        return c != _POSIX_VDISABLE && shim_write(fd, &c, 1) < 0 ? -1 : 0;
    }
    default:
        errno = EINVAL;
        return -1;
    }
}
DARWIN_SHIM(tcflow)

int shim_usleep(useconds_t microseconds);

int shim_tcsendbreak(int fd, int duration) {
    (void)duration;
    if (shim_ioctl(fd, TIOCSBRK, nullptr) < 0) {
        return -1;
    }
    shim_usleep(400000);
    return shim_ioctl(fd, TIOCCBRK, nullptr);
}
DARWIN_SHIM(tcsendbreak)

// MARK: - Pseudo-terminal shims

int shim_open(const char *path, int flags, ...);
int shim_close(int fd);
int shim_dup2(int fd, int other);
pid_t shim_setsid(void);
pid_t shim_fork(void);
[[noreturn]] void shim__exit(int status);

int shim_posix_openpt(int flags) {
    return shim_open("/dev/ptmx", flags);
}
DARWIN_SHIM(posix_openpt)

int shim_grantpt(int fd) {
    return shim_ioctl(fd, TIOCPTYGRANT);
}
DARWIN_SHIM(grantpt)

int shim_unlockpt(int fd) {
    return shim_ioctl(fd, TIOCPTYUNLK);
}
DARWIN_SHIM(unlockpt)

int shim_ptsname_r(int fd, char *buffer, size_t size) {
    char name[128];
    if (shim_ioctl(fd, TIOCPTYGNAME, name) < 0) {
        return -1;
    }
    if (strlcpy(buffer, name, size) >= size) {
        errno = ERANGE;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(ptsname_r)

char *shim_ptsname(int fd) {
    static _Thread_local char name[128];
    return shim_ioctl(fd, TIOCPTYGNAME, name) < 0 ? nullptr : name;
}
DARWIN_SHIM(ptsname)

int shim_openpty(int *master_out, int *slave_out, char *name, struct termios *attributes, struct winsize *size) {
    int master = shim_posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) {
        return -1;
    }
    char path[128];
    int slave = shim_ioctl(master, TIOCPTYGNAME, path) < 0 ? -1 : shim_open(path, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        shim_close(master);
        return -1;
    }
    *master_out = master;
    *slave_out = slave;
    if (name != nullptr) {
        strcpy(name, path);
    }
    if (attributes != nullptr) {
        shim_tcsetattr(slave, TCSAFLUSH, attributes);
    }
    if (size != nullptr) {
        shim_ioctl(slave, TIOCSWINSZ, size);
    }
    return 0;
}
DARWIN_SHIM(openpty)

int shim_login_tty(int fd) {
    shim_setsid();
    if (shim_ioctl(fd, TIOCSCTTY, nullptr) < 0) {
        return -1;
    }
    shim_dup2(fd, STDIN_FILENO);
    shim_dup2(fd, STDOUT_FILENO);
    shim_dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO) {
        shim_close(fd);
    }
    return 0;
}
DARWIN_SHIM(login_tty)

pid_t shim_forkpty(int *master_out, char *name, struct termios *attributes, struct winsize *size) {
    int master;
    int slave;
    if (shim_openpty(&master, &slave, name, attributes, size) < 0) {
        return -1;
    }
    pid_t pid = shim_fork();
    if (pid < 0) {
        shim_close(master);
        shim_close(slave);
        return -1;
    }
    if (pid == 0) {
        shim_close(master);
        shim_login_tty(slave);
        return 0;
    }
    *master_out = master;
    shim_close(slave);
    return pid;
}
DARWIN_SHIM(forkpty)

// MARK: - Session shims

int shim_sigaction(int signal, const struct sigaction *action, struct sigaction *old);
int shim_chdir(const char *path);

int shim_daemon(int keep_directory, int keep_descriptors) {
    struct sigaction ignore = {.sa_handler = SIG_IGN};
    struct sigaction previous;
    bool saved = shim_sigaction(SIGHUP, &ignore, &previous) == 0;
    pid_t pid = shim_fork();
    if (pid < 0) {
        return -1;
    }
    if (pid > 0) {
        shim__exit(0);
    }
    pid_t session = shim_setsid();
    int error = errno;
    if (saved) {
        shim_sigaction(SIGHUP, &previous, nullptr);
    }
    if (session < 0) {
        errno = error;
        return -1;
    }
    if (!keep_directory) {
        shim_chdir("/");
    }
    int fd;
    if (!keep_descriptors && (fd = shim_open("/dev/null", O_RDWR)) >= 0) {
        shim_dup2(fd, STDIN_FILENO);
        shim_dup2(fd, STDOUT_FILENO);
        shim_dup2(fd, STDERR_FILENO);
        if (fd > STDERR_FILENO) {
            shim_close(fd);
        }
    }
    return 0;
}
DARWIN_SHIM(daemon)

ssize_t shim_read(int fd, void *buffer, size_t size);
int shim_kill(pid_t pid, int signal);
pid_t shim_getpid(void);

static _Thread_local volatile sig_atomic_t passphrase_signals[NSIG];

static void passphrase_signal(int signal) {
    passphrase_signals[signal] = 1;
}

char *shim_readpassphrase(const char *prompt, char *buffer, size_t size, int flags) {
    static const int caught[] = {SIGALRM, SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM, SIGTSTP, SIGTTIN, SIGTTOU};
    enum : size_t { CAUGHT_COUNT = sizeof(caught) / sizeof(caught[0]) };
    if (size == 0) {
        errno = EINVAL;
        return nullptr;
    }
    for (;;) {
        for (int signal = 0; signal < NSIG; ++signal) {
            passphrase_signals[signal] = 0;
        }
        int input;
        int output;
        if ((flags & RPP_STDIN) != 0 || (input = output = shim_open("/dev/tty", O_RDWR)) < 0) {
            if ((flags & RPP_REQUIRE_TTY) != 0) {
                errno = ENOTTY;
                return nullptr;
            }
            input = STDIN_FILENO;
            output = STDERR_FILENO;
        }
        struct termios original;
        struct termios attributes;
        if (input != STDIN_FILENO && shim_tcgetattr(input, &original) == 0) {
            attributes = original;
            if ((flags & RPP_ECHO_ON) == 0) {
                attributes.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
            }
            attributes.c_cc[VSTATUS] = _POSIX_VDISABLE;
            shim_tcsetattr(input, TCSAFLUSH | TCSASOFT, &attributes);
        } else {
            original = (struct termios){.c_lflag = ECHO};
            attributes = original;
        }
        struct sigaction handler = {.sa_handler = passphrase_signal};
        struct sigaction saved[CAUGHT_COUNT];
        for (size_t index = 0; index < CAUGHT_COUNT; ++index) {
            shim_sigaction(caught[index], &handler, &saved[index]);
        }
        if ((flags & RPP_STDIN) == 0) {
            shim_write(output, prompt, strlen(prompt));
        }
        char *end = buffer + size - 1;
        char *cursor = buffer;
        ssize_t count;
        char c;
        while ((count = shim_read(input, &c, 1)) == 1 && c != '\n' && c != '\r') {
            if (cursor < end) {
                if ((flags & RPP_SEVENBIT) != 0) {
                    c &= 0x7f;
                }
                if (isalpha((unsigned char)c)) {
                    if ((flags & RPP_FORCELOWER) != 0) {
                        c = (char)tolower((unsigned char)c);
                    }
                    if ((flags & RPP_FORCEUPPER) != 0) {
                        c = (char)toupper((unsigned char)c);
                    }
                }
                *cursor++ = c;
            }
        }
        *cursor = '\0';
        int error = errno;
        if ((attributes.c_lflag & ECHO) == 0) {
            shim_write(output, "\n", 1);
        }
        if (memcmp(&attributes, &original, sizeof(attributes)) != 0) {
            sig_atomic_t stopped = passphrase_signals[SIGTTOU];
            while (shim_tcsetattr(input, TCSAFLUSH | TCSASOFT, &original) < 0 && errno == EINTR &&
                   !passphrase_signals[SIGTTOU]) {
            }
            passphrase_signals[SIGTTOU] = stopped;
        }
        for (size_t index = 0; index < CAUGHT_COUNT; ++index) {
            shim_sigaction(caught[index], &saved[index], nullptr);
        }
        if (input != STDIN_FILENO) {
            shim_close(input);
        }
        bool restart = false;
        for (int signal = 1; signal < NSIG; ++signal) {
            if (passphrase_signals[signal]) {
                shim_kill(shim_getpid(), signal);
                restart = restart || signal == SIGTSTP || signal == SIGTTIN || signal == SIGTTOU;
            }
        }
        if (!restart) {
            errno = error;
            return count < 0 ? nullptr : buffer;
        }
    }
}
DARWIN_SHIM(readpassphrase)

char *shim_getpass(const char *prompt) {
    static _Thread_local char buffer[_PASSWORD_LEN + 1];
    return shim_readpassphrase(prompt, buffer, sizeof(buffer), RPP_ECHO_OFF);
}
DARWIN_SHIM(getpass)

// MARK: - Public API

static darwin_tty *tty_create(darwin_container *container, unsigned short columns, unsigned short rows,
                              int *error_out) {
    darwin_tty *tty = calloc(1, sizeof(*tty));
    if (pipe(tty->notify) != 0) {
        *error_out = errno;
        free(tty);
        return nullptr;
    }
    for (int index = 0; index < 2; ++index) {
        fcntl(tty->notify[index], F_SETFL, O_NONBLOCK);
        fcntl(tty->notify[index], F_SETFD, FD_CLOEXEC);
    }
    tty->container = container;
    atomic_init(&tty->refs, 1);
    pthread_mutex_init(&tty->lock, nullptr);
    pthread_cond_init(&tty->space, nullptr);
    darwin_waitqueue_init(&tty->queue);
    clock_gettime(CLOCK_REALTIME, &tty->created);
    tty->termios = (struct termios){
        .c_iflag = TTYDEF_IFLAG | IUTF8,
        .c_oflag = TTYDEF_OFLAG,
        .c_cflag = TTYDEF_CFLAG,
        .c_lflag = TTYDEF_LFLAG,
        .c_ispeed = TTYDEF_SPEED,
        .c_ospeed = TTYDEF_SPEED,
    };
    memcpy(tty->termios.c_cc, ttydefchars, sizeof(ttydefchars));
    tty->winsize = (struct winsize){.ws_col = columns, .ws_row = rows};
    pthread_mutex_lock(&registry_lock);
    darwin_tty **link = &registry;
    while (*link != nullptr && (*link)->index == tty->index) {
        tty->index++;
        link = &(*link)->next;
    }
    tty->next = *link;
    *link = tty;
    pthread_mutex_unlock(&registry_lock);
    snprintf(tty->name, sizeof(tty->name), "/dev/ttys%03u", tty->index);
    *error_out = 0;
    return tty;
}

swipterm_darwin_terminal *swipterm_darwin_terminal_create(swipterm_darwin_container *container,
                                                          unsigned short columns, unsigned short rows,
                                                          int *error_out) {
    return (swipterm_darwin_terminal *)tty_create((darwin_container *)container, columns, rows, error_out);
}

int swipterm_darwin_terminal_notify_fd(swipterm_darwin_terminal *terminal) {
    return ((darwin_tty *)terminal)->notify[0];
}

ssize_t swipterm_darwin_terminal_read(swipterm_darwin_terminal *terminal, void *buffer, size_t length) {
    darwin_tty *tty = (darwin_tty *)terminal;
    uint8_t *bytes = buffer;
    pthread_mutex_lock(&tty->lock);
    size_t done = 0;
    if (!tty->output_stopped) {
        while (done < length && queue_count(&tty->output) > 0) {
            bytes[done++] = (uint8_t)queue_shift(&tty->output);
        }
    }
    bool ended = tty_ended_locked(tty);
    pthread_mutex_unlock(&tty->lock);
    if (done > 0) {
        darwin_waitqueue_wake(&tty->queue);
        return (ssize_t)done;
    }
    return ended ? 0 : -EAGAIN;
}

int swipterm_darwin_terminal_write(swipterm_darwin_terminal *terminal, const void *data, size_t length) {
    darwin_tty *tty = (darwin_tty *)terminal;
    const uint8_t *bytes = data;
    size_t done = 0;
    while (done < length) {
        uint64_t signals = 0;
        pthread_mutex_lock(&tty->lock);
        while (input_full_locked(tty) && !tty_ended_locked(tty)) {
            pthread_cond_wait(&tty->space, &tty->lock);
        }
        if (tty_ended_locked(tty)) {
            pthread_mutex_unlock(&tty->lock);
            return -EIO;
        }
        while (done < length && !input_full_locked(tty)) {
            input_locked(tty, bytes[done++], &signals);
        }
        bool notify = queue_count(&tty->output) > 0 && !tty->output_stopped;
        pthread_mutex_unlock(&tty->lock);
        darwin_waitqueue_wake(&tty->queue);
        if (notify) {
            tty_notify(tty);
        }
        post_signals(tty, signals);
    }
    return 0;
}

void swipterm_darwin_terminal_resize(swipterm_darwin_terminal *terminal, unsigned short columns,
                                     unsigned short rows) {
    darwin_tty *tty = (darwin_tty *)terminal;
    pthread_mutex_lock(&tty->lock);
    bool changed = tty->winsize.ws_col != columns || tty->winsize.ws_row != rows;
    tty->winsize.ws_col = columns;
    tty->winsize.ws_row = rows;
    pthread_mutex_unlock(&tty->lock);
    if (changed) {
        post_signals(tty, 1ULL << SIGWINCH);
    }
}

void swipterm_darwin_terminal_close(swipterm_darwin_terminal *terminal) {
    darwin_tty *tty = (darwin_tty *)terminal;
    pthread_mutex_lock(&tty->lock);
    bool already = tty->hungup;
    tty->hungup = true;
    flush_locked(tty, FREAD | FWRITE);
    pthread_mutex_unlock(&tty->lock);
    if (already) {
        return;
    }
    darwin_waitqueue_wake(&tty->queue);
    tty_notify(tty);
    darwin_container *container = tty->container;
    pthread_mutex_lock(&container->lock);
    darwin_process *leader = tty->session == 0 ? nullptr : darwin_process_find_locked(container, tty->session);
    if (leader != nullptr) {
        darwin_signal_post_locked(leader, nullptr, SIGHUP);
    }
    pthread_mutex_unlock(&container->lock);
}

void swipterm_darwin_terminal_release(swipterm_darwin_terminal *terminal) {
    darwin_tty *tty = (darwin_tty *)terminal;
    swipterm_darwin_terminal_close(terminal);
    pthread_mutex_lock(&registry_lock);
    for (darwin_tty **link = &registry; *link != nullptr; link = &(*link)->next) {
        if (*link == tty) {
            *link = tty->next;
            break;
        }
    }
    pthread_mutex_unlock(&registry_lock);
    tty_release(tty);
}
