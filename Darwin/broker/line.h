#pragma once

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <termios.h>

typedef struct {
    uint16_t *items;
    size_t head;
    // End of the complete lines
    size_t committed;
    size_t tail;
    size_t capacity;
} input_queue;

typedef struct {
    uint8_t *bytes;
    size_t head;
    size_t tail;
    size_t capacity;
} output_queue;

typedef struct {
    struct termios termios;
    bool stopped;
    bool literal;
    bool discarding;
    uint8_t notices;
    size_t column;
    size_t line_column;
    input_queue input;
    output_queue output;
} line_discipline;

typedef struct {
    sigset_t signals;
    bool flush_slaves;
} line_effects;

void line_input(line_discipline *line, const uint8_t *bytes, size_t size, line_effects *effects);
void line_output(line_discipline *line, const uint8_t *bytes, size_t size);
void line_set_termios(line_discipline *line, const struct termios *termios, bool flush);
void line_set_stopped(line_discipline *line, bool stopped);
void line_flush(line_discipline *line, bool input, bool output);
bool line_pending(const line_discipline *line);
void line_settle(line_discipline *line, line_effects *effects);
size_t line_available(const line_discipline *line);
bool line_has_room(const line_discipline *line);
// Returns -1 when the input only suspended the foreground group.
ssize_t line_read(line_discipline *line, uint8_t *bytes, size_t size, line_effects *effects);
void output_push(output_queue *queue, const uint8_t *bytes, size_t size);
