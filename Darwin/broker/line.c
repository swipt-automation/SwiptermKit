#include "broker/line.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <sys/ttydefaults.h>

enum { INPUT_LIMIT = 16384 };

enum {
    INPUT_CHARACTER = 0xff,
    INPUT_QUOTED = 1 << 8,
    INPUT_END = 1 << 9,
    INPUT_EOF = 1 << 10,
};

static bool matches(const line_discipline *line, int index, uint8_t character) {
    return line->termios.c_cc[index] == character && character != _POSIX_VDISABLE;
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

static void push_output(line_discipline *line, const uint8_t *bytes, size_t size) {
    if (!line->discarding) {
        output_push(&line->output, bytes, size);
    }
}

void line_output(line_discipline *line, const uint8_t *bytes, size_t size) {
    tcflag_t flags = line->termios.c_oflag;
    if (!(flags & OPOST)) {
        push_output(line, bytes, size);
        return;
    }
    for (size_t index = 0; index < size;) {
        size_t end = index;
        while (end < size && bytes[end] >= ' ' && bytes[end] != 0x7f) {
            line->column += (bytes[end] & 0xc0) != 0x80;
            ++end;
        }
        if (end > index) {
            push_output(line, bytes + index, end - index);
            index = end;
            continue;
        }
        uint8_t character = bytes[index++];
        switch (character) {
        case '\n':
            if (flags & ONLCR) {
                push_output(line, (const uint8_t *)"\r", 1);
            }
            line->column = 0;
            break;
        case '\r':
            if (flags & OCRNL) {
                character = '\n';
            } else if ((flags & ONOCR) && line->column == 0) {
                continue;
            }
            line->column = 0;
            break;
        case '\t': {
            size_t width = 8 - line->column % 8;
            line->column += width;
            if ((flags & OXTABS) && !(line->termios.c_lflag & EXTPROC)) {
                push_output(line, (const uint8_t *)"        ", width);
                continue;
            }
            break;
        }
        case '\b':
            line->column -= line->column > 0;
            break;
        case CEOT:
            if (flags & ONOEOT) {
                continue;
            }
            break;
        }
        push_output(line, &character, 1);
    }
}

static bool shows_control(const line_discipline *line, uint16_t item) {
    uint8_t character = item & INPUT_CHARACTER;
    bool plain = !(item & INPUT_QUOTED) && (character == '\t' || character == '\n');
    return (line->termios.c_lflag & ECHOCTL) && ((character < ' ' && !plain) || character == 0x7f);
}

static void echo(line_discipline *line, uint16_t item) {
    tcflag_t flags = line->termios.c_lflag;
    uint8_t character = item & INPUT_CHARACTER;
    line->discarding = false;
    if ((!(flags & ECHO) && !((flags & ECHONL) && character == '\n' && !(item & INPUT_QUOTED))) || (flags & EXTPROC)) {
        return;
    }
    if (shows_control(line, item)) {
        const uint8_t text[] = {'^', character ^ 0x40};
        line_output(line, text, sizeof(text));
    } else {
        line_output(line, &character, 1);
    }
}

static size_t line_width(const line_discipline *line) {
    size_t column = line->line_column;
    for (size_t index = line->input.committed; index < line->input.tail; ++index) {
        uint16_t item = line->input.items[index];
        uint8_t character = item & INPUT_CHARACTER;
        if (shows_control(line, item)) {
            column += 2;
        } else if (character == '\t') {
            column += 8 - column % 8;
        } else {
            column += character >= ' ' && character != 0x7f &&
                      (!(line->termios.c_iflag & IUTF8) || (character & 0xc0) != 0x80);
        }
    }
    return column - line->line_column;
}

static void erase(line_discipline *line, size_t tail) {
    size_t count = line->input.tail - tail;
    size_t width = line_width(line);
    line->input.tail = tail;
    if (!(line->termios.c_lflag & ECHO) || (line->termios.c_lflag & EXTPROC) || !count) {
        return;
    }
    line->discarding = false;
    if (line->termios.c_lflag & ECHOE) {
        for (count = width - line_width(line); count > 0; --count) {
            line_output(line, (const uint8_t *)"\b \b", 3);
        }
    } else {
        for (; count > 0; --count) {
            echo(line, line->termios.c_cc[VERASE]);
        }
    }
}

static size_t previous_character(const line_discipline *line, size_t tail) {
    const input_queue *queue = &line->input;
    while (tail > queue->committed) {
        --tail;
        if (!(line->termios.c_iflag & IUTF8) || (queue->items[tail] & 0xc0) != 0x80) {
            break;
        }
    }
    return tail;
}

static size_t previous_word(const line_discipline *line) {
    const input_queue *queue = &line->input;
    bool alternative = line->termios.c_lflag & ALTWERASE;
    bool letters = false;
    size_t erased = 0;
    size_t tail = queue->tail;
    for (; tail > queue->committed; --tail) {
        uint16_t item = queue->items[tail - 1] & (INPUT_CHARACTER | INPUT_QUOTED);
        uint8_t character = item & INPUT_CHARACTER;
        bool blank = item == ' ' || item == '\t';
        bool letter = !isascii(character) || isalnum(character) || character == '_';
        // The last character of the word goes whatever it is.
        if (erased && (blank || (alternative && erased > 1 && letter != letters))) {
            break;
        }
        if (!blank || erased) {
            letters = letter;
            ++erased;
        }
    }
    return tail;
}

static void reprint(line_discipline *line) {
    const input_queue *queue = &line->input;
    if (line->termios.c_cc[VREPRINT] != _POSIX_VDISABLE) {
        echo(line, line->termios.c_cc[VREPRINT]);
    }
    line_output(line, (const uint8_t *)"\n", 1);
    for (size_t index = queue->head; index < queue->tail; ++index) {
        if (index == queue->committed) {
            line->line_column = line->column;
        }
        echo(line, queue->items[index]);
    }
}

static bool edit(line_discipline *line, uint8_t character, line_effects *effects) {
    input_queue *queue = &line->input;
    tcflag_t flags = line->termios.c_lflag;
    if (matches(line, VERASE, character)) {
        erase(line, previous_character(line, queue->tail));
        return true;
    }
    if (matches(line, VKILL, character)) {
        if (flags & ECHOKE) {
            erase(line, queue->committed);
        } else {
            queue->tail = queue->committed;
            echo(line, character);
            if (flags & ECHOK) {
                echo(line, '\n');
            }
        }
        return true;
    }
    if (!(flags & IEXTEN)) {
        return false;
    }
    if (matches(line, VWERASE, character)) {
        erase(line, previous_word(line));
        return true;
    }
    if (matches(line, VREPRINT, character)) {
        reprint(line);
        return true;
    }
    if (matches(line, VSTATUS, character)) {
        if (flags & ISIG) {
            sigaddset(&effects->signals, SIGINFO);
        }
        return true;
    }
    return false;
}

void line_set_stopped(line_discipline *line, bool stopped) {
    if (line->stopped != stopped) {
        line->stopped = stopped;
        line->notices = stopped ? line->notices | TIOCPKT_STOP : TIOCPKT_START;
    }
}

void line_flush(line_discipline *line, bool input, bool output) {
    if (input) {
        line->input.head = line->input.committed = line->input.tail = 0;
        line->literal = false;
        line->termios.c_lflag &= ~(tcflag_t)PENDIN;
    }
    if (output) {
        line->output.head = line->output.tail = 0;
        line->stopped = line->discarding = false;
    }
    line->notices |= (input ? TIOCPKT_FLUSHREAD : 0) | (output ? TIOCPKT_FLUSHWRITE : 0);
}

static bool interrupt(line_discipline *line, uint8_t character, line_effects *effects) {
    int signal;
    if (matches(line, VINTR, character)) {
        signal = SIGINT;
    } else if (matches(line, VQUIT, character)) {
        signal = SIGQUIT;
    } else if (matches(line, VSUSP, character)) {
        signal = SIGTSTP;
    } else {
        return false;
    }
    if (!(line->termios.c_lflag & NOFLSH)) {
        bool output = signal != SIGTSTP;
        line_flush(line, true, output);
        effects->flush_slaves |= output;
    }
    echo(line, character);
    sigaddset(&effects->signals, signal);
    return true;
}

static void input(line_discipline *line, uint8_t character, bool quoted, line_effects *effects) {
    tcflag_t flags = line->termios.c_lflag;
    tcflag_t input_flags = line->termios.c_iflag;
    input_queue *queue = &line->input;
    bool canonical = flags & ICANON;
    // Then the other side of the master takes care of the special characters.
    bool external = flags & EXTPROC;
    tcflag_t controls = external ? 0 : flags;
    tcflag_t mapping = external ? 0 : input_flags;
    if (line->literal && !external) {
        line->literal = false;
        quoted = true;
    }
    uint16_t item = quoted ? INPUT_QUOTED : 0;
    if (!quoted) {
        if (controls & IEXTEN) {
            if (matches(line, VLNEXT, character)) {
                if (flags & ECHO) {
                    if (flags & ECHOE) {
                        line_output(line, (const uint8_t *)"^\b", 2);
                    } else {
                        echo(line, character);
                    }
                }
                line->literal = true;
                goto restart;
            }
            if (matches(line, VDISCARD, character)) {
                if (line->discarding) {
                    line->discarding = false;
                    return;
                }
                line_flush(line, false, true);
                effects->flush_slaves = true;
                echo(line, character);
                if (queue->tail > queue->head) {
                    reprint(line);
                }
                line->discarding = true;
                return;
            }
        }
        if ((controls & ISIG) && interrupt(line, character, effects)) {
            goto restart;
        }
        if (mapping & IXON) {
            bool start = matches(line, VSTART, character);
            if (matches(line, VSTOP, character) && !(start && line->stopped)) {
                line_set_stopped(line, true);
                return;
            }
            if (start) {
                line_set_stopped(line, false);
                line->discarding = false;
                return;
            }
        }
        if (character == '\r') {
            if (mapping & IGNCR) {
                return;
            }
            if (mapping & ICRNL) {
                character = '\n';
            }
        } else if (character == '\n' && (mapping & INLCR)) {
            character = '\r';
        }
        if (canonical) {
            if (!external && edit(line, character, effects)) {
                goto restart;
            }
            if (matches(line, VEOF, character)) {
                item = INPUT_END | INPUT_EOF;
            } else if (character == '\n' || matches(line, VEOL, character) ||
                       ((flags & IEXTEN) && matches(line, VEOL2, character))) {
                item = INPUT_END;
            }
        }
    }
    if (canonical && !(item & INPUT_END) && queue->tail - queue->head >= INPUT_LIMIT) {
        if (input_flags & IMAXBEL) {
            line_output(line, (const uint8_t *)"\a", 1);
        }
        goto restart;
    }
    if (queue->tail == queue->committed) {
        line->line_column = line->column;
    }
    if (character == 0xff && !quoted && (input_flags & (PARMRK | ISTRIP)) == PARMRK &&
        (input_flags & (IGNBRK | IGNPAR)) != (IGNBRK | IGNPAR)) {
        push_input(queue, INPUT_QUOTED | character);
    }
    push_input(queue, item | character);
    size_t column = line->column;
    echo(line, item | character);
    if ((item & INPUT_EOF) && (flags & ECHO) && line->column > column) {
        line_output(line, (const uint8_t *)"\b\b", MIN(line->column - column, (size_t)2));
    }
    if (item & INPUT_END) {
        queue->committed = queue->tail;
    }
restart:
    if (line->stopped && ((input_flags & IXANY) || line->termios.c_cc[VSTART] == line->termios.c_cc[VSTOP])) {
        line_set_stopped(line, false);
    }
    if (!line->stopped) {
        line->discarding = false;
    }
}

void line_input(line_discipline *line, const uint8_t *bytes, size_t size, line_effects *effects) {
    line_settle(line, effects);
    for (size_t index = 0; index < size; ++index) {
        input(line, line->termios.c_iflag & ISTRIP ? bytes[index] & 0x7f : bytes[index], false, effects);
    }
}

void line_set_termios(line_discipline *line, const struct termios *termios, bool flush) {
    if (flush) {
        line_flush(line, true, false);
    } else if ((termios->c_lflag ^ line->termios.c_lflag) & ICANON) {
        if (termios->c_lflag & ICANON) {
            line->termios.c_lflag |= PENDIN;
        } else {
            line->termios.c_lflag &= ~(tcflag_t)PENDIN;
            line->input.committed = line->input.head;
        }
    }
    tcflag_t pending = line->termios.c_lflag & PENDIN;
    line->termios = *termios;
    line->termios.c_lflag |= pending;
    if (!(termios->c_iflag & IXON)) {
        line_set_stopped(line, false);
    }
}

bool line_pending(const line_discipline *line) {
    return (line->termios.c_lflag & PENDIN) && line->input.tail > line->input.committed;
}

void line_settle(line_discipline *line, line_effects *effects) {
    bool pending = line_pending(line);
    line->termios.c_lflag &= ~(tcflag_t)PENDIN;
    if (!pending) {
        return;
    }
    input_queue *queue = &line->input;
    size_t count = queue->tail - queue->committed;
    uint16_t *items = malloc(count * sizeof(*items));
    memcpy(items, queue->items + queue->committed, count * sizeof(*items));
    queue->tail = queue->committed;
    for (size_t index = 0; index < count; ++index) {
        input(line, items[index] & INPUT_CHARACTER, items[index] & INPUT_QUOTED, effects);
    }
    free(items);
}

size_t line_available(const line_discipline *line) {
    const input_queue *queue = &line->input;
    if (line->termios.c_lflag & ICANON) {
        return queue->committed - queue->head;
    }
    size_t size = queue->tail - queue->head;
    return line->termios.c_cc[VTIME] == 0 && size < line->termios.c_cc[VMIN] ? 0 : size;
}

bool line_has_room(const line_discipline *line) {
    const input_queue *queue = &line->input;
    return queue->tail - queue->head < INPUT_LIMIT ||
           ((line->termios.c_lflag & ICANON) && queue->committed == queue->head);
}

ssize_t line_read(line_discipline *line, uint8_t *bytes, size_t size, line_effects *effects) {
    input_queue *queue = &line->input;
    tcflag_t flags = line->termios.c_lflag;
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
        if (!(item & INPUT_QUOTED) && (flags & (IEXTEN | ISIG)) == (IEXTEN | ISIG) &&
            matches(line, VDSUSP, character)) {
            sigaddset(&effects->signals, SIGTSTP);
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
