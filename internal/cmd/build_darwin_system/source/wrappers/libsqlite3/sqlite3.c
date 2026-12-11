// Databases by file name. The host library opens host paths, so names that are guest paths become host paths on the
// way in, and the names of open databases guest paths again on the way out.
#include <dlfcn.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "swipterm.h"

#define HOST(name)                                                                                                     \
    ({                                                                                                                 \
        static typeof(&name) function;                                                                                 \
        if (function == nullptr) {                                                                                     \
            function = (typeof(&name))dlsym(dlopen("@host/usr/lib/libsqlite3.dylib", RTLD_LAZY), #name);              \
        }                                                                                                              \
        function;                                                                                                      \
    })

// The host name of the database `name`: a path, or a file: URI whose path is one. In-memory and temporary databases
// have no file.
static const char *host_name(const char *name, char host[PATH_MAX + 16]) {
    if (name == nullptr || name[0] == '\0' || strcmp(name, ":memory:") == 0) {
        return name;
    }
    if (strncmp(name, "file:", 5) != 0) {
        return swipterm_path_to_host(name, host, true) ? host : name;
    }
    const char *path = name + 5;
    if (strncmp(path, "//", 2) == 0) {
        path = strchr(path + 2, '/');
        if (path == nullptr) {
            return name;
        }
    }
    size_t length = strcspn(path, "?#");
    if (length == 0 || strncmp(path, ":memory:", 8) == 0 || length >= PATH_MAX) {
        return name;
    }
    char guest[PATH_MAX];
    char translated[PATH_MAX];
    memcpy(guest, path, length);
    guest[length] = '\0';
    if (!swipterm_path_to_host(guest, translated, true) ||
        snprintf(host, PATH_MAX + 16, "file:%s%s", translated, path + length) >= PATH_MAX + 16) {
        return name;
    }
    return host;
}

SWIPTERM_EXPORT int sqlite3_open(const char *name, sqlite3 **database) {
    char host[PATH_MAX + 16];
    return HOST(sqlite3_open)(host_name(name, host), database);
}

SWIPTERM_EXPORT int sqlite3_open_v2(const char *name, sqlite3 **database, int flags, const char *vfs) {
    char host[PATH_MAX + 16];
    return HOST(sqlite3_open_v2)(host_name(name, host), database, flags, vfs);
}

// The UTF-16 name in native byte order, through UTF-8, which paths are.
SWIPTERM_EXPORT int sqlite3_open16(const void *name, sqlite3 **database) {
    char utf8[PATH_MAX * 3];
    size_t length = 0;
    const uint16_t *units = name;
    for (size_t index = 0; units != nullptr && units[index] != 0 && length + 4 < sizeof(utf8); ++index) {
        uint32_t code = units[index];
        if (code >= 0xD800 && code < 0xDC00 && units[index + 1] >= 0xDC00 && units[index + 1] < 0xE000) {
            code = 0x10000 + ((code - 0xD800) << 10) + (units[++index] - 0xDC00);
        }
        if (code < 0x80) {
            utf8[length++] = (char)code;
        } else if (code < 0x800) {
            utf8[length++] = (char)(0xC0 | code >> 6);
            utf8[length++] = (char)(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            utf8[length++] = (char)(0xE0 | code >> 12);
            utf8[length++] = (char)(0x80 | (code >> 6 & 0x3F));
            utf8[length++] = (char)(0x80 | (code & 0x3F));
        } else {
            utf8[length++] = (char)(0xF0 | code >> 18);
            utf8[length++] = (char)(0x80 | (code >> 12 & 0x3F));
            utf8[length++] = (char)(0x80 | (code >> 6 & 0x3F));
            utf8[length++] = (char)(0x80 | (code & 0x3F));
        }
    }
    utf8[length] = '\0';
    char host[PATH_MAX + 16];
    const char *translated = host_name(utf8, host);
    if (units == nullptr || translated == utf8) {
        return HOST(sqlite3_open16)(name, database);
    }
    uint16_t wide[PATH_MAX + 16];
    size_t count = 0;
    for (const unsigned char *cursor = (const unsigned char *)translated; *cursor != 0 && count + 2 < PATH_MAX + 16;) {
        uint32_t code = *cursor++;
        int extra = code >= 0xF0 ? 3 : code >= 0xE0 ? 2 : code >= 0xC0 ? 1 : 0;
        code &= extra == 3 ? 0x07 : extra == 2 ? 0x0F : extra == 1 ? 0x1F : 0x7F;
        for (; extra > 0 && (*cursor & 0xC0) == 0x80; --extra) {
            code = code << 6 | (*cursor++ & 0x3F);
        }
        if (code >= 0x10000) {
            code -= 0x10000;
            wide[count++] = (uint16_t)(0xD800 + (code >> 10));
            wide[count++] = (uint16_t)(0xDC00 + (code & 0x3FF));
        } else {
            wide[count++] = (uint16_t)code;
        }
    }
    wide[count] = 0;
    return HOST(sqlite3_open16)(wide, database);
}

// The guest names of database files that the library handed out, each for the host name it stands for, which live as
// long as the library. Functions that take a file name object get the host's back.
typedef struct database_name {
    sqlite3_filename host;
    char *guest;
    struct database_name *next;
} database_name;

static database_name *database_names;
static pthread_mutex_t database_lock = PTHREAD_MUTEX_INITIALIZER;

static sqlite3_filename guest_name(sqlite3_filename host) {
    if (host == nullptr || host[0] != '/') {
        return host;
    }
    char guest[PATH_MAX];
    swipterm_path_to_guest(host, guest);
    if (strcmp(guest, host) == 0) {
        return host;
    }
    pthread_mutex_lock(&database_lock);
    database_name *found = nullptr;
    for (database_name *entry = database_names; entry != nullptr && found == nullptr; entry = entry->next) {
        if (entry->host == host && strcmp(entry->guest, guest) == 0) {
            found = entry;
        }
    }
    if (found == nullptr) {
        found = malloc(sizeof(*found));
        *found = (database_name){.host = host, .guest = strdup(guest), .next = database_names};
        database_names = found;
    }
    pthread_mutex_unlock(&database_lock);
    return found->guest;
}

static sqlite3_filename host_object(sqlite3_filename name) {
    pthread_mutex_lock(&database_lock);
    for (database_name *entry = database_names; entry != nullptr; entry = entry->next) {
        if (entry->guest == name) {
            name = entry->host;
            break;
        }
    }
    pthread_mutex_unlock(&database_lock);
    return name;
}

SWIPTERM_EXPORT sqlite3_filename sqlite3_db_filename(sqlite3 *database, const char *schema) {
    return guest_name(HOST(sqlite3_db_filename)(database, schema));
}

SWIPTERM_EXPORT const char *sqlite3_filename_database(sqlite3_filename name) {
    return guest_name(HOST(sqlite3_filename_database)(host_object(name)));
}

SWIPTERM_EXPORT const char *sqlite3_filename_journal(sqlite3_filename name) {
    return guest_name(HOST(sqlite3_filename_journal)(host_object(name)));
}

SWIPTERM_EXPORT const char *sqlite3_filename_wal(sqlite3_filename name) {
    return guest_name(HOST(sqlite3_filename_wal)(host_object(name)));
}

SWIPTERM_EXPORT const char *sqlite3_uri_parameter(sqlite3_filename name, const char *parameter) {
    return HOST(sqlite3_uri_parameter)(host_object(name), parameter);
}

SWIPTERM_EXPORT int sqlite3_uri_boolean(sqlite3_filename name, const char *parameter, int fallback) {
    return HOST(sqlite3_uri_boolean)(host_object(name), parameter, fallback);
}

SWIPTERM_EXPORT sqlite3_int64 sqlite3_uri_int64(sqlite3_filename name, const char *parameter, sqlite3_int64 fallback) {
    return HOST(sqlite3_uri_int64)(host_object(name), parameter, fallback);
}

SWIPTERM_EXPORT const char *sqlite3_uri_key(sqlite3_filename name, int index) {
    return HOST(sqlite3_uri_key)(host_object(name), index);
}
