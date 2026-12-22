#pragma once

void darwin_set_error(char **error_message, const char *format, ...) __attribute__((format(printf, 2, 3)));
void darwin_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
