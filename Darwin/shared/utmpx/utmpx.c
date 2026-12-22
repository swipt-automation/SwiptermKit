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
#include "shared/utmpx/utmpx.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* Apple Libc-1752.120.2, gen/utmpx-darwin.c.
 * these routines assume natural alignment so that struct utmpx32 has
 * the same size and layout as the 32-bit struct utmpx
 */
void darwin_utmpx_decode(const struct utmpx32 *u32, struct utmpx *u) {
    bzero(u, sizeof(*u));
    memcpy(u, u32, offsetof(struct utmpx, ut_type) + sizeof(u->ut_type));
    u->ut_tv.tv_sec = u32->ut_tv.tv_sec;
    u->ut_tv.tv_usec = u32->ut_tv.tv_usec;
    memcpy((char *)u + offsetof(struct utmpx, ut_host), (char *)u32 + offsetof(struct utmpx32, ut_host),
           sizeof(struct utmpx) - offsetof(struct utmpx, ut_host));
}

void darwin_utmpx_encode(const struct utmpx *u, struct utmpx32 *u32) {
    bzero(u32, sizeof(*u32));
    memcpy(u32, u, offsetof(struct utmpx32, ut_type) + sizeof(u32->ut_type));
    u32->ut_tv.tv_sec = u->ut_tv.tv_sec;
    u32->ut_tv.tv_usec = u->ut_tv.tv_usec;
    memcpy((char *)u32 + offsetof(struct utmpx32, ut_host), (char *)u + offsetof(struct utmpx, ut_host),
           sizeof(struct utmpx32) - offsetof(struct utmpx32, ut_host));
}

#define UT_USER (1 << 0)
#define UT_ID (1 << 1)
#define UT_LINE (1 << 2)
#define UT_PID (1 << 3)
#define UT_TV (1 << 4)

const struct utmpx *darwin_utmpx_working_copy(const struct utmpx *utx, struct utmpx *temp, int onlyid) {
    int which;
    static char idzero[_UTX_IDSIZE];

    if ((utx->ut_type & (UTMPX_AUTOFILL_MASK | UTMPX_DEAD_IF_CORRESPONDING_MASK)) == 0) {
        return utx;
    }
    memcpy(temp, utx, sizeof(*temp));
    temp->ut_type &= ~(UTMPX_AUTOFILL_MASK | UTMPX_DEAD_IF_CORRESPONDING_MASK);

    if ((utx->ut_type & UTMPX_AUTOFILL_MASK) == 0) {
        return temp;
    }

    which = UT_TV; /* they all need time */
    switch (temp->ut_type) {
    case EMPTY:
        return temp;
    case USER_PROCESS:
        which |= (UT_USER | UT_LINE | UT_PID);
        /* Set UT_ID if ut_id isn't there */
        if (memcmp(temp->ut_id, idzero, sizeof(temp->ut_id)) == 0) {
            which |= UT_ID;
        }
        break;
    case INIT_PROCESS:
        which |= UT_PID;
        break;
    case LOGIN_PROCESS:
        which |= (UT_USER | UT_PID);
        break;
    case DEAD_PROCESS:
        which |= UT_PID;
        /* Set UT_ID if ut_id isn't there.  We will also need UT_LINE */
        if (memcmp(temp->ut_id, idzero, sizeof(temp->ut_id)) == 0) {
            which |= (UT_ID | UT_LINE);
        }
        break;
    }
    /*
     * If onlyid is set: if ut_id isn't set but is needed, then set
     * which to (UT_LINE | UT_ID), otherwise zero
     */
    if (onlyid) {
        which = (which & UT_ID) ? (UT_LINE | UT_ID) : 0;
    }
    if ((which & UT_LINE) && !*temp->ut_line) {
        char buf[256];
        char *cp;
        int err;

        err = ttyname_r(0, buf, sizeof(buf));
        if (err) {
            err = ttyname_r(1, buf, sizeof(buf));
        }
        if (err) {
            err = ttyname_r(2, buf, sizeof(buf));
        }
        if (err) {
            return NULL;
        }
        cp = strrchr(buf, '/');
        if (cp) {
            cp++;
        } else {
            cp = buf;
        }
        strncpy(temp->ut_line, cp, sizeof(temp->ut_line));
    }
    /* UT_ID is set only if we already know we need to add it */
    if ((which & UT_ID)) {
        char *cp;
        size_t i = sizeof(temp->ut_line);

        for (cp = temp->ut_line; i > 0 && *cp; i--) {
            cp++;
        }
        i = cp - temp->ut_line;
        if (i >= sizeof(temp->ut_id)) {
            memcpy(temp->ut_id, cp - sizeof(temp->ut_id), sizeof(temp->ut_id));
        } else {
            memcpy(temp->ut_id, temp->ut_line, i);
        }
    }
    if ((which & UT_PID) && !temp->ut_pid) {
        temp->ut_pid = getpid();
    }
    if ((which & UT_USER) && !*temp->ut_user) {
        return NULL;
    }
    if ((which & UT_TV) && !temp->ut_tv.tv_sec && !temp->ut_tv.tv_usec) {
        gettimeofday(&temp->ut_tv, NULL);
    }
    return temp;
}

/* Apple Libc-1752.120.2, gen/NetBSD/utmpx.c */
/*	$NetBSD: utmpx.c,v 1.25 2008/04/28 20:22:59 martin Exp $	 */

/*-
 * Copyright (c) 2002 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by Christos Zoulas.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

void darwin_setutxent(struct _utmpx *U) {

    (void)memset(&U->ut, 0, sizeof(U->ut));
    if (U->fp == NULL) {
        return;
    }
    (void)fseeko(U->fp, (off_t)sizeof(struct utmpx32), SEEK_SET);
}

void darwin_endutxent(struct _utmpx *U) {
    (void)memset(&U->ut, 0, sizeof(U->ut));
    if (U->fp != NULL) {
        int saveerrno = errno;
        (void)fclose(U->fp);
        errno = saveerrno;
        U->fp = NULL;
        U->readonly = 0;
    }
}

struct utmpx *darwin_getutxent(struct _utmpx *U) {
    int saveerrno;
    struct utmpx32 ut32;

    if (U->fp == NULL) {
        struct stat st;

        if ((U->fp = darwin_utmpx_open(U)) == NULL) {
            goto fail;
        }

        /* get file size in order to check if new file */
        if (fstat(fileno(U->fp), &st) == -1) {
            goto failclose;
        }

        if (st.st_size == 0) {
            /* new file, add signature record */
            (void)memset(&ut32, 0, sizeof(ut32));
            ut32.ut_type = SIGNATURE;
            (void)memcpy(ut32.ut_user, DARWIN_UTMPX_VERSION, sizeof(DARWIN_UTMPX_VERSION));
            if (fwrite(&ut32, sizeof(ut32), 1, U->fp) != 1) {
                goto failclose;
            }
        } else {
            /* old file, read signature record */
            if (fread(&ut32, sizeof(ut32), 1, U->fp) != 1) {
                goto failclose;
            }
            if (memcmp(ut32.ut_user, DARWIN_UTMPX_VERSION, sizeof(DARWIN_UTMPX_VERSION)) != 0 ||
                ut32.ut_type != SIGNATURE) {
                errno = EINVAL;
                goto failclose;
            }
        }
    }

    if (fread(&ut32, sizeof(ut32), 1, U->fp) != 1) {
        goto fail;
    }

    darwin_utmpx_decode(&ut32, &U->ut);
    return &U->ut;
failclose:
    saveerrno = errno;
    (void)fclose(U->fp);
    errno = saveerrno;
    U->fp = NULL;
fail:
    (void)memset(&U->ut, 0, sizeof(U->ut));
    return NULL;
}

struct utmpx *darwin_getutxid(struct _utmpx *U, const struct utmpx *utx) {

    do {
        if (U->ut.ut_type == EMPTY) {
            continue;
        }
        switch (utx->ut_type) {
        case EMPTY:
            return NULL;
        case RUN_LVL:
        case BOOT_TIME:
        case OLD_TIME:
        case NEW_TIME:
            if (U->ut.ut_type == utx->ut_type) {
                return &U->ut;
            }
            break;
        case INIT_PROCESS:
        case LOGIN_PROCESS:
        case USER_PROCESS:
        case DEAD_PROCESS:
            switch (U->ut.ut_type) {
            case INIT_PROCESS:
            case LOGIN_PROCESS:
            case USER_PROCESS:
            case DEAD_PROCESS:
                if (memcmp(U->ut.ut_id, utx->ut_id, sizeof(U->ut.ut_id)) == 0) {
                    return &U->ut;
                }
                break;
            default:
                break;
            }
            break;
        default:
            return NULL;
        }
    } while (darwin_getutxent(U) != NULL);
    return NULL;
}

struct utmpx *darwin_getutxline(struct _utmpx *U, const struct utmpx *utx) {
    do {
        switch (U->ut.ut_type) {
        case EMPTY:
            break;
        case LOGIN_PROCESS:
        case USER_PROCESS:
            if (strncmp(U->ut.ut_line, utx->ut_line, sizeof(U->ut.ut_line)) == 0) {
                return &U->ut;
            }
            break;
        default:
            break;
        }
    } while (darwin_getutxent(U) != NULL);
    return NULL;
}

struct utmpx *darwin_pututxline(struct _utmpx *U, const struct utmpx *utx) {
    struct utmpx temp, *u = NULL, *x;
    const struct utmpx *ux;
    struct utmpx32 ut32;
    struct flock fl = {};
#define gotlock (fl.l_start >= 0)

    fl.l_start = -1; /* also means we haven't locked */

    if (U->fp == NULL) {
        (void)darwin_getutxent(U);
        if (U->fp == NULL || U->readonly) {
            if (U->readonly) {
                errno = EPERM;
            }
            return NULL;
        }
    }

    /* make a copy as needed, and auto-fill if requested */
    ux = darwin_utmpx_working_copy(utx, &temp, 0);
    if (!ux) {
        return NULL;
    }

    if ((x = darwin_getutxid(U, ux)) == NULL) {
        darwin_setutxent(U);
        if ((x = darwin_getutxid(U, ux)) == NULL) {
            /*
             * utx->ut_type has any original mask bits, while
             * ux->ut_type has those mask bits removed.  If we
             * are trying to record a dead process, and
             * UTMPX_DEAD_IF_CORRESPONDING_MASK is set, then since
             * there is no matching entry, we return NULL.
             */
            if (ux->ut_type == DEAD_PROCESS && (utx->ut_type & UTMPX_DEAD_IF_CORRESPONDING_MASK)) {
                errno = EINVAL;
                return NULL;
            }
            /*
             * Replace lockf() with fcntl() and a fixed start
             * value.  We should already be at EOF.
             */
            if ((fl.l_start = lseek(fileno(U->fp), 0, SEEK_CUR)) < 0) {
                return NULL;
            }
            fl.l_len = 0;
            fl.l_whence = SEEK_SET;
            fl.l_type = F_WRLCK;
            if (fcntl(fileno(U->fp), F_SETLKW, &fl) == -1) {
                return NULL;
            }
            if (fseeko(U->fp, (off_t)0, SEEK_END) == -1) {
                goto fail;
            }
        }
    }

    if (!gotlock) {
        /*
         * utx->ut_type has any original mask bits, while
         * ux->ut_type has those mask bits removed.  If we
         * are trying to record a dead process, if
         * UTMPX_DEAD_IF_CORRESPONDING_MASK is set, but the found
         * entry is not a (matching) USER_PROCESS, then return NULL.
         */
        if (ux->ut_type == DEAD_PROCESS && (utx->ut_type & UTMPX_DEAD_IF_CORRESPONDING_MASK) &&
            x->ut_type != USER_PROCESS) {
            errno = EINVAL;
            return NULL;
        }
        /* we are not appending */
        if (fseeko(U->fp, -(off_t)sizeof(ut32), SEEK_CUR) == -1) {
            return NULL;
        }
    }

    darwin_utmpx_encode(ux, &ut32);
    if (fwrite(&ut32, sizeof(ut32), 1, U->fp) != 1) {
        goto fail;
    }

    if (fflush(U->fp) == -1) {
        goto fail;
    }

    u = memcpy(&U->ut, ux, sizeof(U->ut));
fail:
    if (gotlock) {
        int save = errno;
        fl.l_type = F_UNLCK;
        if (fcntl(fileno(U->fp), F_SETLK, &fl) == -1) {
            return NULL;
        }
        errno = save;
    }
    return u;
}
