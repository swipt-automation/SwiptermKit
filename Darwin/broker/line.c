#include "broker/state.h"

#include <stdlib.h>
#include <string.h>
#include <sys/ttydefaults.h>

enum { INPUT_LIMIT = 16384 };

static bool matches(const pty *pty, int index, uint8_t character) {
    return pty->termios.c_cc[index] == character && character != _POSIX_VDISABLE;
}

static void push_input(input_queue *queue, uint16_t item) {
    if (queue->tail == queue->capacity) {
        if (queue->head > queue->capacity / 2) {
            memmove(queue->items, queue->items + queue->head, (queue->tail - queue->head) * sizeof(*queue->items));
            queue->tail -= queue->head;
            queue->committed -= queue->head;
            queue->head = 0;
        } else {
            queue->capacity = queue->capacity ? queue->capacity * 2 : 256;
            queue->items = realloc(queue->items, queue->capacity * sizeof(*queue->items));
        }
    }
    queue->items[queue->tail++] = item;
}

void output_push(output_queue *queue, const uint8_t *bytes, size_t size) {
    if (size > queue->capacity - queue->tail) {
        size_t used = queue->tail - queue->head;
        if (queue->head) {
            memmove(queue->bytes, queue->bytes + queue->head, used);
            queue->head = 0;
            queue->tail = used;
        }
        if (size > queue->capacity - used) {
            queue->capacity = (used + size) * 2;
            queue->bytes = realloc(queue->bytes, queue->capacity);
        }
    }
    memcpy(queue->bytes + queue->tail, bytes, size);
    queue->tail += size;
}

void line_output(pty *pty, const uint8_t *bytes, size_t size) {
    tcflag_t flags = pty->termios.c_oflag;
    if (pty->discarding) {
        return;
    }
    if (!(flags & OPOST)) {
        output_push(&pty->output, bytes, size);
        return;
    }
    for (size_t index = 0; index < size;) {
        size_t end = index;
        while (end < size && bytes[end] >= ' ' && bytes[end] != 0x7f) {
            pty->column += (bytes[end] & 0xc0) != 0x80;
            ++end;
        }
        if (end > index) {
            output_push(&pty->output, bytes + index, end - index);
            index = end;
            continue;
        }
        uint8_t character = bytes[index++];
        if (character == '\r' && (flags & OCRNL)) {
            character = '\n';
        }
        switch (character) {
        case '\n':
            if (flags & ONLCR) {
                output_push(&pty->output, (const uint8_t *)"\r", 1);
            }
            if (flags & (ONLCR | ONLRET)) {
                pty->column = 0;
            }
            break;
        case '\r':
            if ((flags & ONOCR) && pty->column == 0) {
                continue;
            }
            pty->column = 0;
            break;
        case '\t': {
            size_t width = 8 - pty->column % 8;
            pty->column += width;
            if (flags & OXTABS) {
                output_push(&pty->output, (const uint8_t *)"        ", width);
                continue;
            }
            break;
        }
        case '\b':
            pty->column -= pty->column > 0;
            break;
        case CEOT:
            if (flags & ONOEOT) {
                continue;
            }
            break;
        }
        output_push(&pty->output, &character, 1);
    }
}

static bool shows_control(const pty *pty, uint8_t character) {
    return (pty->termios.c_lflag & ECHOCTL) &&
           ((character < ' ' && character != '\t' && character != '\n') || character == 0x7f);
}

static void echo(pty *pty, uint8_t character) {
    tcflag_t flags = pty->termios.c_lflag;
    if ((!(flags & ECHO) && !((flags & ECHONL) && character == '\n')) || (flags & EXTPROC)) {
        return;
    }
    if (shows_control(pty, character)) {
        const uint8_t text[] = {'^', character ^ 0x40};
        line_output(pty, text, sizeof(text));
    } else {
        line_output(pty, &character, 1);
    }
}

static size_t line_width(const pty *pty) {
    size_t column = pty->line_column;
    for (size_t index = pty->input.committed; index < pty->input.tail; ++index) {
        uint8_t character = pty->input.items[index] & INPUT_CHARACTER;
        if (character == '\t') {
            column += 8 - column % 8;
        } else if (shows_control(pty, character)) {
            column += 2;
        } else {
            column += character >= ' ' && (character & 0xc0) != 0x80;
        }
    }
    return column - pty->line_column;
}

static void erase(pty *pty, size_t tail, uint8_t character) {
    if (tail == pty->input.tail) {
        return;
    }
    size_t width = line_width(pty);
    pty->input.tail = tail;
    if (!(pty->termios.c_lflag & ECHOE)) {
        echo(pty, character);
    } else if (pty->termios.c_lflag & ECHO) {
        for (size_t count = width - line_width(pty); count > 0; --count) {
            line_output(pty, (const uint8_t *)"\b \b", 3);
        }
    }
}

static size_t previous_character(const pty *pty, size_t tail) {
    const input_queue *queue = &pty->input;
    while (tail > queue->committed) {
        --tail;
        if (!(pty->termios.c_iflag & IUTF8) || (queue->items[tail] & 0xc0) != 0x80) {
            break;
        }
    }
    return tail;
}

static bool edit(darwin_broker *broker, pty *pty, uint8_t character) {
    input_queue *queue = &pty->input;
    tcflag_t flags = pty->termios.c_lflag;
    if (matches(pty, VERASE, character)) {
        erase(pty, previous_character(pty, queue->tail), character);
        return true;
    }
    if (matches(pty, VKILL, character)) {
        if ((flags & ECHOKE) && (flags & ECHOE)) {
            erase(pty, queue->committed, character);
        } else {
            queue->tail = queue->committed;
            echo(pty, character);
            if (flags & ECHOK) {
                echo(pty, '\n');
            }
        }
        return true;
    }
    if ((flags & IEXTEN) && matches(pty, VWERASE, character)) {
        size_t tail = queue->tail;
        bool word = false;
        while (tail > queue->committed) {
            uint8_t last = queue->items[tail - 1] & INPUT_CHARACTER;
            bool blank = last == ' ' || last == '\t';
            if (blank && word) {
                break;
            }
            word |= !blank;
            --tail;
        }
        erase(pty, tail, character);
        return true;
    }
    if ((flags & IEXTEN) && matches(pty, VREPRINT, character)) {
        echo(pty, character);
        echo(pty, '\n');
        pty->line_column = pty->column;
        for (size_t index = queue->committed; index < queue->tail; ++index) {
            echo(pty, queue->items[index] & INPUT_CHARACTER);
        }
        return true;
    }
    if ((flags & (IEXTEN | ISIG)) == (IEXTEN | ISIG) && matches(pty, VSTATUS, character)) {
        group_signal(broker, pty->foreground, SIGINFO, 0);
        return true;
    }
    return false;
}

static bool interrupt(darwin_broker *broker, pty *pty, uint8_t character) {
    int signal;
    if (matches(pty, VINTR, character)) {
        signal = SIGINT;
    } else if (matches(pty, VQUIT, character)) {
        signal = SIGQUIT;
    } else if (matches(pty, VSUSP, character)) {
        signal = SIGTSTP;
    } else {
        return false;
    }
    if (!(pty->termios.c_lflag & NOFLSH)) {
        pty_flush(pty, true, signal != SIGTSTP);
    }
    echo(pty, character);
    if (pty->foreground) {
        group_signal(broker, pty->foreground, signal, 0);
    }
    return true;
}

static void input(darwin_broker *broker, pty *pty, uint8_t character) {
    tcflag_t flags = pty->termios.c_lflag;
    tcflag_t input_flags = pty->termios.c_iflag;
    input_queue *queue = &pty->input;
    bool canonical = flags & ICANON;
    uint16_t item = 0;
    if (input_flags & ISTRIP) {
        character &= 0x7f;
    }
    if (pty->literal) {
        pty->literal = false;
        item = INPUT_QUOTED;
    } else {
        if (flags & IEXTEN) {
            if (matches(pty, VLNEXT, character)) {
                if (flags & ECHO) {
                    if (flags & ECHOE) {
                        line_output(pty, (const uint8_t *)"^\b", 2);
                    } else {
                        echo(pty, character);
                    }
                }
                pty->literal = true;
                return;
            }
            if (matches(pty, VDISCARD, character)) {
                bool discarding = !pty->discarding;
                pty_flush(pty, false, true);
                echo(pty, character);
                pty->discarding = discarding;
                return;
            }
        }
        if ((flags & ISIG) && interrupt(broker, pty, character)) {
            goto restart;
        }
        if (input_flags & IXON) {
            bool start = matches(pty, VSTART, character);
            if (matches(pty, VSTOP, character) && !(start && pty->stopped)) {
                pty->stopped = true;
                return;
            }
            if (start) {
                pty->stopped = pty->discarding = false;
                return;
            }
        }
        if (character == '\r') {
            if (input_flags & IGNCR) {
                return;
            }
            if (input_flags & ICRNL) {
                character = '\n';
            }
        } else if (character == '\n' && (input_flags & INLCR)) {
            character = '\r';
        }
        if (canonical) {
            if (edit(broker, pty, character)) {
                goto restart;
            }
            if (matches(pty, VEOF, character)) {
                item = INPUT_END | INPUT_EOF;
            } else if (character == '\n' || matches(pty, VEOL, character) || matches(pty, VEOL2, character)) {
                item = INPUT_END;
            }
        }
    }
    if (canonical && !(item & INPUT_END) && queue->tail - queue->head >= INPUT_LIMIT) {
        if (input_flags & IMAXBEL) {
            line_output(pty, (const uint8_t *)"\a", 1);
        }
        goto restart;
    }
    if (queue->tail == queue->committed) {
        pty->line_column = pty->column;
    }
    push_input(queue, item | character);
    echo(pty, character);
    if ((item & INPUT_EOF) && (flags & ECHO)) {
        line_output(pty, (const uint8_t *)"\b\b", shows_control(pty, character) ? 2 : 0);
    }
    if (item & INPUT_END) {
        queue->committed = queue->tail;
    }
restart:
    if (pty->stopped && ((input_flags & IXANY) || pty->termios.c_cc[VSTART] == pty->termios.c_cc[VSTOP])) {
        pty->stopped = false;
    }
    if (!pty->stopped) {
        pty->discarding = false;
    }
}

void line_input(darwin_broker *broker, pty *pty, const uint8_t *bytes, size_t size) {
    for (size_t index = 0; index < size; ++index) {
        input(broker, pty, bytes[index]);
    }
}

void line_set_canonical(darwin_broker *broker, pty *pty, bool canonical) {
    if (!canonical) {
        return;
    }
    input_queue pending = pty->input;
    pty->input = (input_queue){};
    for (size_t index = pending.head; index < pending.tail; ++index) {
        pty->literal = pending.items[index] & INPUT_QUOTED;
        input(broker, pty, pending.items[index] & INPUT_CHARACTER);
    }
    free(pending.items);
}

size_t line_available(const pty *pty) {
    const input_queue *queue = &pty->input;
    if (pty->termios.c_lflag & ICANON) {
        return queue->committed - queue->head;
    }
    size_t size = queue->tail - queue->head;
    return pty->termios.c_cc[VTIME] == 0 && size < pty->termios.c_cc[VMIN] ? 0 : size;
}

bool line_has_room(const pty *pty) {
    const input_queue *queue = &pty->input;
    return queue->tail - queue->head < INPUT_LIMIT ||
           ((pty->termios.c_lflag & ICANON) && queue->committed == queue->head);
}

ssize_t line_read(darwin_broker *broker, pty *pty, uint8_t *bytes, size_t size) {
    input_queue *queue = &pty->input;
    tcflag_t flags = pty->termios.c_lflag;
    bool canonical = flags & ICANON;
    size_t end = canonical ? queue->committed : queue->tail;
    size_t count = 0;
    bool suspended = false;
    while (queue->head < end && count < size) {
        uint16_t item = queue->items[queue->head++];
        uint8_t character = item & INPUT_CHARACTER;
        if (canonical && (item & INPUT_EOF)) {
            break;
        }
        if (!(item & INPUT_QUOTED) && (flags & (IEXTEN | ISIG)) == (IEXTEN | ISIG) && matches(pty, VDSUSP, character)) {
            group_signal(broker, pty->foreground, SIGTSTP, 0);
            suspended = true;
            break;
        }
        bytes[count++] = character;
        if (canonical && (item & INPUT_END)) {
            break;
        }
    }
    if (queue->committed < queue->head) {
        queue->committed = queue->head;
    }
    return suspended && !count ? -1 : (ssize_t)count;
}
