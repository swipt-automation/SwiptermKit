/*
 * Copyright (c) 2005-2009 Apple Inc. All rights reserved.
 *
 * @APPLE_LICENSE_HEADER_START@
 *
 * "Portions Copyright (c) 2004 Apple Computer, Inc.  All Rights
 * Reserved.  This file contains Original Code and/or Modifications of
 * Original Code as defined in and that are subject to the Apple Public
 * Source License Version 1.0 (the 'License').  You may not use this file
 * except in compliance with the License.  Please obtain a copy of the
 * License at http://www.apple.com/publicsource and read it before using
 * this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE OR NON-INFRINGEMENT.  Please see the
 * License for the specific language governing rights and limitations
 * under the License."
 *
 * @APPLE_LICENSE_HEADER_END@
 */
/* Apple Libc-1752.120.2, gen/utmpx-darwin.c, file backend */
#include "runner/system/wtmpx.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "shared/allocation.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WTMP_COUNT 32

void darwin_wtmpx_end(struct wtmp_reader *reader) {
    if (reader->fd >= 0) {
        shim_close(reader->fd);
        reader->fd = -1;
    }
    reader->left = 0;
    if (reader->buf) {
        runtime_free(reader->buf);
        reader->buf = NULL;
    }
}

void darwin_wtmpx_set(struct wtmp_reader *reader, int forward) {
    struct stat s;
    size_t c;
    int n, r;
    char *cp;

    reader->left = 0;
    if (forward >= 0) {
        reader->dir = forward ? 1 : -1;
    }
    if (reader->buf == NULL &&
        (reader->buf = (struct utmpx32 *)runtime_malloc(WTMP_COUNT * sizeof(struct utmpx32))) == NULL) {
        return;
    }
    if (reader->fd >= 0) {
        shim_close(reader->fd);
    }
    if ((reader->fd = shim_open(reader->file ?: DARWIN_WTMPX, O_RDONLY | O_CLOEXEC)) < 0) {
        return;
    }
    if (shim_fstat(reader->fd, &s) < 0) {
        goto set_file_error;
    }
    /*
     * We must have a file at least 2 sizeof(struct utmpx) in size,
     * with the first struct utmpx matching a signature record.
     */
    if ((reader->count = s.st_size / sizeof(struct utmpx32)) <= 1) {
        goto set_file_error;
    }
    if (darwin_fd_read(reader->fd, reader->buf, sizeof(struct utmpx32)) != sizeof(struct utmpx32)) {
        goto set_file_error;
    }
    if (memcmp(reader->buf->ut_user, DARWIN_UTMPX_VERSION, sizeof(DARWIN_UTMPX_VERSION)) != 0 ||
        reader->buf->ut_type != SIGNATURE) {
        goto set_file_error;
    }
    reader->count--;

    /*
     * We will first read any records modulo WTMP_COUNT (or WTMP_COUNT),
     * either at the beginning or the end, so that all subsequent reads
     * must contain WTMP_COUNT records.
     */
    c = WTMP_COUNT * ((reader->count - 1) / WTMP_COUNT);
    reader->left = reader->count - c;
    reader->count -= reader->left;

    /* Seek to the end for reverse reading */
    if (reader->dir < 0) {
        reader->off = (c + 1) * sizeof(struct utmpx32);
        if (darwin_fd_seek(reader->fd, reader->off, SEEK_SET) < 0) {
            goto set_file_error;
        }
    }
    n = reader->left * sizeof(struct utmpx32);
    cp = (char *)reader->buf;
    do {
        if ((r = (int)darwin_fd_read(reader->fd, cp, (size_t)n)) <= 0) {
            if (r < 0 && (errno == EINTR || errno == EAGAIN)) {
                continue;
            }
            goto set_file_error;
        }
        cp += r;
    } while ((n -= r) > 0);

    /* Point to either the beginning or end of the buffer */
    if (reader->dir > 0) {
        reader->next = reader->buf;
    } else {
        reader->next = reader->buf + reader->left - 1;
    }
    return;

set_file_error:
    reader->left = 0;
    shim_close(reader->fd);
    reader->fd = -1;
    return;
}

struct utmpx *darwin_wtmpx_get(struct wtmp_reader *reader) {
    int n, r;
    char *cp;

get_file_repeat:
    if (reader->left > 0) {
        struct utmpx32 *u = reader->next;
        reader->next += reader->dir;
        reader->left--;
        darwin_utmpx_decode(u, &reader->record);
        return &reader->record;
    } else if (reader->fd < 0) {
        darwin_wtmpx_set(reader, -1); /* keep current read direction */
        if (reader->fd < 0) {
            return NULL;
        }
        goto get_file_repeat;
    }
    if (reader->count <= 0) {
        return NULL;
    }

    n = WTMP_COUNT * sizeof(struct utmpx32);
    if (reader->dir > 0) {
        reader->next = reader->buf;
    } else {
        reader->next = reader->buf + WTMP_COUNT - 1;
        reader->off -= n;
        if (darwin_fd_seek(reader->fd, reader->off, SEEK_SET) < 0) {
        get_file_done:
            reader->count = 0;
            return NULL;
        }
    }

    cp = (char *)reader->buf;
    do {
        if ((r = (int)darwin_fd_read(reader->fd, cp, (size_t)n)) <= 0) {
            if (r < 0 && (errno == EINTR || errno == EAGAIN)) {
                continue;
            }
            goto get_file_done;
        }
        cp += r;
    } while ((n -= r) > 0);

    reader->left = WTMP_COUNT;
    reader->count -= WTMP_COUNT;

    goto get_file_repeat;
}
