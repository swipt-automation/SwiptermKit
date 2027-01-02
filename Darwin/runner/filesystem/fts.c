/*
 * Copyright (c) 1999, 2000, 2003, 2005, 2008, 2012, 2016 Apple Inc. All rights reserved.
 *
 * @APPLE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this
 * file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_LICENSE_HEADER_END@
 */
/*
 * Copyright (c) 1990, 1993, 1994
 *	The Regents of the University of California.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */
/*
 * Copyright (c) 2003 Todd C. Miller <Todd.Miller@courtesan.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 * Sponsored in part by the Defense Advanced Research Projects
 * Agency (DARPA) and Air Force Research Laboratory, Air Force
 * Materiel Command, USAF, under agreement number F39502-99-1-0512.
 */

// fts(3) and ftw(3) over the guest namespace, after Apple Libc gen/fts.c and gen/nftw.c (OpenBSD fts).

#define WANT_FTS_COMPAT 1

#include "runner/filesystem/filesystem.h"
#include "runner/loader/image.h"
#include "runner/shim.h"
#include "shared/allocation.h"

#include <Block.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <ftw.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

enum : int {
    // fts_build modes.
    BUILD_CHILD = 1,
    BUILD_NAMES = 2,
    BUILD_READ = 3,
    // Which entries fts_build stats, or'ed with d_type.
    STAT_SHIFT = 4,
    STAT_NONE = 0 << STAT_SHIFT,
    STAT_DIRECTORIES_LINKS = 1 << STAT_SHIFT,
    STAT_ALWAYS = 2 << STAT_SHIFT,
    STAT_DIRECTORIES = 3 << STAT_SHIFT,
    STAT_TYPE = 4 << STAT_SHIFT,
    STAT_TYPE_LINKS = 5 << STAT_SHIFT,
    // Private option: programs built for macOS before 15.4 only drop the trailing slash of a root that is "/".
    FTS_LEGACY_APPEND = 0x40000000,
};

#define ISDOT(name) ((name)[0] == '.' && ((name)[1] == '\0' || ((name)[1] == '.' && (name)[2] == '\0')))
#define ISSET(option) ((sp->fts_options & (option)) != 0)
#define SET(option) (sp->fts_options |= (option))
#define CLR(option) (sp->fts_options &= ~(option))
#define FCHDIR(sp, fd) (!ISSET(FTS_NOCHDIR) && shim_fchdir(fd) != 0)

typedef int (*entry_compare)(const FTSENT **, const FTSENT **);
typedef int (^entry_compare_block)(const FTSENT **, const FTSENT **);

static bool program_before_15_4(void) {
    uint32_t version = darwin_main_image->minimum_version;
    return version != 0 && version < 0x000F0400;
}

// Length of the parent path that names are appended to after a slash.
static size_t append_offset(const FTS *sp, const FTSENT *p) {
    if (ISSET(FTS_LEGACY_APPEND)) {
        return p->fts_level == FTS_ROOTLEVEL && p->fts_pathlen == 1 && p->fts_path[0] == '/' ? 0 : p->fts_pathlen;
    }
    return p->fts_path[p->fts_pathlen - 1] == '/' ? p->fts_pathlen - 1u : p->fts_pathlen;
}

// MARK: - Entries

static FTSENT *entry_alloc(FTS *sp, const char *name, size_t length) {
    size_t size = sizeof(FTSENT) + length;
    if (!ISSET(FTS_NOSTAT)) {
        size += sizeof(struct stat) + ALIGNBYTES;
    }
    FTSENT *p = runtime_calloc(1, size);
    if (p == nullptr) {
        return nullptr;
    }
    p->fts_symfd = -1;
    p->fts_path = sp->fts_path;
    p->fts_namelen = (unsigned short)length;
    p->fts_instr = FTS_NOINSTR;
    if (!ISSET(FTS_NOSTAT)) {
        p->fts_statp = (struct stat *)ALIGN(p->fts_name + length + 2);
    }
    memcpy(p->fts_name, name, length);
    return p;
}

static void entry_free(FTSENT *p) {
    if (p->fts_symfd >= 0) {
        darwin_close_keep_errno(p->fts_symfd);
    }
    runtime_free(p);
}

static void list_free(FTSENT *head) {
    while (head != nullptr) {
        FTSENT *next = head->fts_link;
        entry_free(head);
        head = next;
    }
}

// Grows the path buffer by at least `more` bytes; paths stay below USHRT_MAX because FTSENT lengths are 16-bit.
static bool path_grow(FTS *sp, size_t more) {
    size_t length = (size_t)sp->fts_pathlen + more + 256;
    if (length >= USHRT_MAX) {
        runtime_free(sp->fts_path);
        sp->fts_path = nullptr;
        errno = ENAMETOOLONG;
        return false;
    }
    char *grown = runtime_realloc(sp->fts_path, length);
    if (grown == nullptr) {
        runtime_free(sp->fts_path);
        sp->fts_path = nullptr;
        return false;
    }
    sp->fts_path = grown;
    sp->fts_pathlen = (int)length;
    return true;
}

// Rebases the path pointers of every live entry after the path buffer moved.
static void path_adjust(FTS *sp, FTSENT *head) {
    char *address = sp->fts_path;
#define ADJUST(entry)                                                                                                  \
    do {                                                                                                               \
        if ((entry)->fts_accpath != (entry)->fts_name) {                                                               \
            (entry)->fts_accpath = address + ((entry)->fts_accpath - (entry)->fts_path);                               \
        }                                                                                                              \
        (entry)->fts_path = address;                                                                                   \
    } while (0)
    for (FTSENT *p = sp->fts_child; p != nullptr; p = p->fts_link) {
        ADJUST(p);
    }
    for (FTSENT *p = head; p->fts_level >= FTS_ROOTLEVEL;) {
        ADJUST(p);
        p = p->fts_link != nullptr ? p->fts_link : p->fts_parent;
    }
#undef ADJUST
}

static FTSENT *entry_sort(FTS *sp, FTSENT *head, int count) {
    if (count > sp->fts_nitems) {
        int capacity = count + 40;
        FTSENT **grown = runtime_realloc(sp->fts_array, (size_t)capacity * sizeof(FTSENT *));
        if (grown == nullptr) {
            runtime_free(sp->fts_array);
            sp->fts_array = nullptr;
            sp->fts_nitems = 0;
            return head;
        }
        sp->fts_array = grown;
        sp->fts_nitems = capacity;
    }
    FTSENT **cursor = sp->fts_array;
    for (FTSENT *p = head; p != nullptr; p = p->fts_link) {
        *cursor++ = p;
    }
    if (ISSET(FTS_BLOCK_COMPAR)) {
        qsort_b(sp->fts_array, (size_t)count, sizeof(FTSENT *), (int (^)(const void *, const void *))sp->fts_compar_b);
    } else {
        qsort(sp->fts_array, (size_t)count, sizeof(FTSENT *),
              (int (*)(const void *, const void *))(void *)sp->fts_compar);
    }
    head = sp->fts_array[0];
    for (int index = 0; index < count - 1; ++index) {
        sp->fts_array[index]->fts_link = sp->fts_array[index + 1];
    }
    sp->fts_array[count - 1]->fts_link = nullptr;
    return head;
}

// MARK: - Stat and directory changes

// `follow` is 1 to follow symbolic links, -1 to follow them only to directories.
static unsigned short entry_stat(FTS *sp, FTSENT *p, int follow, int dirfd) {
    const char *path = p->fts_accpath;
    if (dirfd == -1) {
        dirfd = AT_FDCWD;
    } else {
        path = p->fts_name;
    }
    struct stat scratch;
    struct stat *info = ISSET(FTS_NOSTAT) ? &scratch : p->fts_statp;
    if (ISSET(FTS_LOGICAL) || follow != 0) {
        if (shim_fstatat(dirfd, path, info, 0) != 0) {
            int saved = errno;
            if (shim_fstatat(dirfd, path, info, AT_SYMLINK_NOFOLLOW) == 0) {
                if (saved == ELOOP) {
                    p->fts_errno = ELOOP;
                }
                errno = 0;
                return FTS_SLNONE;
            }
            p->fts_errno = saved;
            memset(info, 0, sizeof(*info));
            return FTS_NS;
        }
        if (follow == -1 && !S_ISDIR(info->st_mode) && shim_fstatat(dirfd, path, info, AT_SYMLINK_NOFOLLOW) != 0) {
            p->fts_errno = errno;
            memset(info, 0, sizeof(*info));
            return FTS_NS;
        }
    } else if (shim_fstatat(dirfd, path, info, AT_SYMLINK_NOFOLLOW) != 0) {
        p->fts_errno = errno;
        memset(info, 0, sizeof(*info));
        return FTS_NS;
    }
    if (S_ISDIR(info->st_mode)) {
        p->fts_dev = info->st_dev;
        p->fts_ino = info->st_ino;
        p->fts_nlink = info->st_nlink;
        if (ISDOT(p->fts_name)) {
            return FTS_DOT;
        }
        for (FTSENT *ancestor = p->fts_parent; ancestor->fts_level >= FTS_ROOTLEVEL; ancestor = ancestor->fts_parent) {
            if (p->fts_ino == ancestor->fts_ino && p->fts_dev == ancestor->fts_dev) {
                p->fts_cycle = ancestor;
                return FTS_DC;
            }
        }
        return FTS_D;
    }
    if (S_ISLNK(info->st_mode)) {
        return FTS_SL;
    }
    return S_ISREG(info->st_mode) ? FTS_F : FTS_DEFAULT;
}

// Changes into the directory open as `fd`, or at `path` when `fd` is -1. Going down onto another device keeps a
// descriptor of the current directory so that ".." returns through it.
static int safe_changedir(FTS *sp, FTSENT *p, int fd, const char *path) {
    if (ISSET(FTS_NOCHDIR)) {
        return 0;
    }
    int target = fd;
    if (fd < 0 && (target = shim_open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
        return -1;
    }
    int result = -1;
    struct stat info;
    if (shim_fstat(target, &info) != 0) {
        goto done;
    }
    if (fd != -1) {
        int current = shim_open(".", O_RDONLY | O_CLOEXEC);
        struct stat current_info;
        if (current < 0) {
            goto done;
        }
        if (shim_fstat(current, &current_info) != 0) {
            darwin_close_keep_errno(current);
            goto done;
        }
        if (info.st_dev != current_info.st_dev) {
            p->fts_symfd = current;
            p->fts_flags |= FTS_CHDIRFD;
        } else {
            shim_close(current);
        }
    } else if (strcmp(path, "..") == 0 && (p->fts_flags & FTS_CHDIRFD) != 0) {
        shim_close(target);
        target = p->fts_symfd;
        p->fts_symfd = -1;
        p->fts_flags &= ~FTS_CHDIRFD;
    }
    result = shim_fchdir(target);
done:;
    if (fd < 0) {
        darwin_close_keep_errno(target);
    }
    return result;
}

// MARK: - Building

// Reads the directory of the current entry into a list of children.
static FTSENT *build(FTS *sp, int type) {
    FTSENT *cur = sp->fts_cur;
    DIR *dir = shim_opendir(cur->fts_accpath);
    if (dir == nullptr) {
        if (type == BUILD_READ) {
            cur->fts_info = FTS_DNR;
            cur->fts_errno = errno;
        }
        return nullptr;
    }
    int stat_mode;
    if (type == BUILD_NAMES) {
        stat_mode = STAT_NONE;
    } else if (ISSET(FTS_NOSTAT_TYPE)) {
        stat_mode = ISSET(FTS_PHYSICAL) ? STAT_TYPE : STAT_TYPE_LINKS;
    } else if (ISSET(FTS_NOSTAT)) {
        stat_mode = ISSET(FTS_PHYSICAL) ? STAT_DIRECTORIES : STAT_DIRECTORIES_LINKS;
    } else {
        stat_mode = STAT_ALWAYS;
    }
    int changedir_error = 0;
    bool descend = false;
    if (stat_mode != STAT_NONE || type == BUILD_READ) {
        if (safe_changedir(sp, cur, dir->__dd_fd, nullptr) != 0) {
            if (stat_mode != STAT_NONE && type == BUILD_READ) {
                cur->fts_errno = errno;
            }
            cur->fts_flags |= FTS_DONTCHDIR;
            changedir_error = errno;
            darwin_closedir(dir);
            dir = nullptr;
        } else {
            descend = true;
        }
    }
    size_t length = append_offset(sp, cur);
    char *cursor = nullptr;
    if (ISSET(FTS_NOCHDIR)) {
        cursor = sp->fts_path + length;
        *cursor++ = '/';
    }
    length++;
    size_t room = (size_t)sp->fts_pathlen - length;
    int level = cur->fts_level < SHRT_MAX ? cur->fts_level + 1 : cur->fts_level;
    bool adjust = false;
    FTSENT *head = nullptr;
    FTSENT *tail = nullptr;
    int count = 0;
    struct dirent *entry;
    while (dir != nullptr && (entry = shim_readdir(dir)) != nullptr) {
        if (!ISSET(FTS_SEEDOT) && ISDOT(entry->d_name)) {
            continue;
        }
        size_t name_length = entry->d_namlen;
        FTSENT *p = entry_alloc(sp, entry->d_name, name_length);
        if (p == nullptr) {
            goto fail;
        }
        if (name_length >= room) {
            char *old = sp->fts_path;
            if (!path_grow(sp, name_length + length + 1)) {
                entry_free(p);
                goto fail;
            }
            if (old != sp->fts_path) {
                adjust = true;
                if (ISSET(FTS_NOCHDIR)) {
                    cursor = sp->fts_path + length;
                }
            }
            room = (size_t)sp->fts_pathlen - length;
        }
        if (length + name_length >= USHRT_MAX) {
            entry_free(p);
            errno = ENAMETOOLONG;
            goto fail;
        }
        p->fts_level = (short)level;
        p->fts_parent = sp->fts_cur;
        p->fts_pathlen = (unsigned short)(length + name_length);
        if (changedir_error != 0) {
            if (stat_mode != STAT_NONE) {
                p->fts_info = FTS_NS;
                p->fts_errno = changedir_error;
            } else {
                p->fts_info = FTS_NSOK;
            }
            p->fts_accpath = cur->fts_accpath;
        } else {
            switch (stat_mode | entry->d_type) {
            case STAT_DIRECTORIES | DT_UNKNOWN:
            case STAT_DIRECTORIES | DT_DIR:
            case STAT_DIRECTORIES_LINKS | DT_UNKNOWN:
            case STAT_DIRECTORIES_LINKS | DT_DIR:
            case STAT_DIRECTORIES_LINKS | DT_LNK:
            case STAT_ALWAYS | DT_UNKNOWN:
            case STAT_ALWAYS | DT_FIFO:
            case STAT_ALWAYS | DT_CHR:
            case STAT_ALWAYS | DT_DIR:
            case STAT_ALWAYS | DT_BLK:
            case STAT_ALWAYS | DT_REG:
            case STAT_ALWAYS | DT_LNK:
            case STAT_ALWAYS | DT_SOCK:
            case STAT_ALWAYS | DT_WHT:
            case STAT_TYPE | DT_UNKNOWN:
            case STAT_TYPE | DT_DIR:
            case STAT_TYPE_LINKS | DT_UNKNOWN:
            case STAT_TYPE_LINKS | DT_DIR:
            case STAT_TYPE_LINKS | DT_LNK:
                if (ISSET(FTS_NOCHDIR)) {
                    p->fts_accpath = p->fts_path;
                    memmove(cursor, p->fts_name, p->fts_namelen + 1u);
                    p->fts_info = entry_stat(sp, p, 0, dir->__dd_fd);
                } else {
                    p->fts_accpath = p->fts_name;
                    p->fts_info = entry_stat(sp, p, 0, -1);
                }
                break;
            case STAT_TYPE | DT_FIFO:
            case STAT_TYPE | DT_CHR:
            case STAT_TYPE | DT_BLK:
            case STAT_TYPE | DT_SOCK:
            case STAT_TYPE_LINKS | DT_FIFO:
            case STAT_TYPE_LINKS | DT_CHR:
            case STAT_TYPE_LINKS | DT_BLK:
            case STAT_TYPE_LINKS | DT_SOCK:
                p->fts_info = FTS_DEFAULT;
                p->fts_accpath = ISSET(FTS_NOCHDIR) ? p->fts_path : p->fts_name;
                break;
            case STAT_TYPE | DT_REG:
            case STAT_TYPE_LINKS | DT_REG:
                p->fts_info = FTS_F;
                p->fts_accpath = ISSET(FTS_NOCHDIR) ? p->fts_path : p->fts_name;
                break;
            case STAT_TYPE | DT_LNK:
                p->fts_info = FTS_SL;
                p->fts_accpath = ISSET(FTS_NOCHDIR) ? p->fts_path : p->fts_name;
                break;
            case STAT_TYPE | DT_WHT:
            case STAT_TYPE_LINKS | DT_WHT:
                p->fts_info = FTS_W;
                p->fts_accpath = ISSET(FTS_NOCHDIR) ? p->fts_path : p->fts_name;
                break;
            default:
                p->fts_info = FTS_NSOK;
                p->fts_accpath = ISSET(FTS_NOCHDIR) ? p->fts_path : p->fts_name;
                break;
            }
        }
        p->fts_link = nullptr;
        if (head == nullptr) {
            head = tail = p;
        } else {
            tail->fts_link = p;
            tail = p;
        }
        ++count;
    }
    if (dir != nullptr) {
        darwin_closedir(dir);
    }
    if (adjust) {
        path_adjust(sp, head);
    }
    if (ISSET(FTS_NOCHDIR)) {
        sp->fts_path[cur->fts_pathlen] = '\0';
    }
    if (descend && (type == BUILD_CHILD || count == 0) &&
        (cur->fts_level == FTS_ROOTLEVEL ? FCHDIR(sp, sp->fts_rfd) : safe_changedir(sp, cur, -1, "..") != 0)) {
        cur->fts_info = FTS_ERR;
        SET(FTS_STOP);
        list_free(head);
        return nullptr;
    }
    if (count == 0) {
        if (type == BUILD_READ) {
            cur->fts_info = FTS_DP;
        }
        return nullptr;
    }
    if ((sp->fts_compar != nullptr || ISSET(FTS_BLOCK_COMPAR)) && count > 1) {
        head = entry_sort(sp, head, count);
    }
    return head;

fail:;
    int saved = errno;
    list_free(head);
    if (dir != nullptr) {
        darwin_closedir(dir);
    }
    cur->fts_info = FTS_ERR;
    SET(FTS_STOP);
    errno = saved;
    return nullptr;
}

// MARK: - Streams

static FTS *stream_open(char *const *argv, FTS *sp) {
    if (ISSET(FTS_LOGICAL)) {
        SET(FTS_NOCHDIR);
    }
    if (program_before_15_4()) {
        SET(FTS_LEGACY_APPEND);
    }
    size_t longest = 0;
    for (char *const *argument = argv; *argument != nullptr; ++argument) {
        size_t length = strlen(*argument);
        longest = length > longest ? length : longest;
    }
    if (!path_grow(sp, MAX(longest + 1, (size_t)PATH_MAX))) {
        goto fail_stream;
    }
    FTSENT *parent = entry_alloc(sp, "", 0);
    if (parent == nullptr) {
        goto fail_path;
    }
    parent->fts_level = FTS_ROOTPARENTLEVEL;
    bool sorted = sp->fts_compar != nullptr || ISSET(FTS_BLOCK_COMPAR);
    FTSENT *root = nullptr;
    FTSENT *tail = nullptr;
    int count = 0;
    for (; *argv != nullptr; ++argv, ++count) {
        FTSENT *p = entry_alloc(sp, *argv, strlen(*argv));
        if (p == nullptr) {
            goto fail_roots;
        }
        p->fts_level = FTS_ROOTLEVEL;
        p->fts_parent = parent;
        p->fts_accpath = p->fts_name;
        p->fts_info = entry_stat(sp, p, ISSET(FTS_COMFOLLOWDIR) ? -1 : ISSET(FTS_COMFOLLOW) ? 1 : 0, -1);
        if (p->fts_info == FTS_DOT) {
            p->fts_info = FTS_D;
        }
        if (sorted) {
            p->fts_link = root;
            root = p;
        } else {
            p->fts_link = nullptr;
            if (root == nullptr) {
                root = tail = p;
            } else {
                tail->fts_link = p;
                tail = p;
            }
        }
    }
    if (sorted && count > 1) {
        root = entry_sort(sp, root, count);
    }
    sp->fts_cur = entry_alloc(sp, "", 0);
    if (sp->fts_cur == nullptr) {
        goto fail_roots;
    }
    sp->fts_cur->fts_link = root;
    sp->fts_cur->fts_info = FTS_INIT;
    if (!ISSET(FTS_NOCHDIR) && (sp->fts_rfd = shim_open(".", O_RDONLY | O_CLOEXEC)) < 0) {
        SET(FTS_NOCHDIR);
    }
    if (count == 0) {
        entry_free(parent);
    }
    return sp;

fail_roots:
    list_free(root);
    entry_free(parent);
fail_path:
    runtime_free(sp->fts_path);
fail_stream:
    if (ISSET(FTS_BLOCK_COMPAR)) {
        Block_release(sp->fts_compar_b);
    }
    runtime_free(sp);
    return nullptr;
}

FTS *shim_fts_open(char *const *argv, int options, entry_compare compare) {
    if ((options & ~FTS_OPTIONMASK) != 0) {
        errno = EINVAL;
        return nullptr;
    }
    if ((options & FTS_NOSTAT_TYPE) != 0) {
        options |= FTS_NOSTAT;
    }
    FTS *sp = runtime_calloc(1, sizeof(FTS));
    if (sp == nullptr) {
        return nullptr;
    }
    sp->fts_compar = (int (*)())(void *)compare;
    sp->fts_options = options;
    return stream_open(argv, sp);
}
DARWIN_SHIM(fts_open)

FTS *shim_fts_open_b(char *const *argv, int options, entry_compare_block compare) {
    if ((options & ~FTS_OPTIONMASK) != 0) {
        errno = EINVAL;
        return nullptr;
    }
    if ((options & FTS_NOSTAT_TYPE) != 0) {
        options |= FTS_NOSTAT;
    }
    FTS *sp = runtime_calloc(1, sizeof(FTS));
    if (sp == nullptr) {
        return nullptr;
    }
    sp->fts_compar_b = (int (^)())Block_copy(compare);
    sp->fts_options = options | FTS_BLOCK_COMPAR;
    return stream_open(argv, sp);
}
DARWIN_SHIM(fts_open_b)

// Loads the root `p` into the path buffer for the next traversal.
static void root_load(FTS *sp, FTSENT *p) {
    size_t length = p->fts_pathlen = p->fts_namelen;
    memmove(sp->fts_path, p->fts_name, length + 1);
    char *slash = strrchr(p->fts_name, '/');
    if (slash != nullptr && (slash != p->fts_name || slash[1] != '\0')) {
        length = strlen(++slash);
        memmove(p->fts_name, slash, length + 1);
        p->fts_namelen = (unsigned short)length;
    }
    p->fts_accpath = p->fts_path = sp->fts_path;
    sp->fts_dev = p->fts_dev;
}

int shim_fts_close(FTS *sp) {
    if (sp->fts_cur != nullptr) {
        FTSENT *p = sp->fts_cur;
        while (p->fts_level >= FTS_ROOTLEVEL) {
            FTSENT *freed = p;
            p = p->fts_link != nullptr ? p->fts_link : p->fts_parent;
            entry_free(freed);
        }
        entry_free(p);
    }
    int root = ISSET(FTS_NOCHDIR) ? -1 : sp->fts_rfd;
    if (sp->fts_child != nullptr) {
        list_free(sp->fts_child);
    }
    runtime_free(sp->fts_array);
    runtime_free(sp->fts_path);
    if (ISSET(FTS_BLOCK_COMPAR)) {
        Block_release(sp->fts_compar_b);
    }
    int result = 0;
    if (root != -1) {
        int saved = errno;
        if (shim_fchdir(root) != 0) {
            result = -1;
            saved = errno;
        }
        if (shim_close(root) != 0) {
            result = -1;
            saved = errno;
        }
        errno = saved;
    }
    runtime_free(sp);
    return result;
}
DARWIN_SHIM(fts_close)

// Keeps a descriptor of the current directory for a followed symbolic link to a directory.
static void follow_directory(FTS *sp, FTSENT *p) {
    p->fts_info = entry_stat(sp, p, 1, -1);
    if (p->fts_info == FTS_D && !ISSET(FTS_NOCHDIR)) {
        if ((p->fts_symfd = shim_open(".", O_RDONLY | O_CLOEXEC)) < 0) {
            p->fts_errno = errno;
            p->fts_info = FTS_ERR;
        } else {
            p->fts_flags |= FTS_SYMFOLLOW;
        }
    }
}

FTSENT *shim_fts_read(FTS *sp) {
    if (sp->fts_cur == nullptr || ISSET(FTS_STOP)) {
        return nullptr;
    }
    FTSENT *p = sp->fts_cur;
    int instruction = p->fts_instr;
    p->fts_instr = FTS_NOINSTR;
    if (instruction == FTS_AGAIN) {
        p->fts_info = entry_stat(sp, p, 0, -1);
        return p;
    }
    if (instruction == FTS_FOLLOW && (p->fts_info == FTS_SL || p->fts_info == FTS_SLNONE)) {
        follow_directory(sp, p);
        return p;
    }
    FTSENT *previous;
    if (p->fts_info == FTS_D) {
        if (instruction == FTS_SKIP || (ISSET(FTS_XDEV) && p->fts_dev != sp->fts_dev)) {
            if ((p->fts_flags & FTS_SYMFOLLOW) != 0) {
                shim_close(p->fts_symfd);
                p->fts_symfd = -1;
            }
            if (sp->fts_child != nullptr) {
                list_free(sp->fts_child);
                sp->fts_child = nullptr;
            }
            p->fts_info = FTS_DP;
            return p;
        }
        if (sp->fts_child != nullptr && ISSET(FTS_NAMEONLY)) {
            CLR(FTS_NAMEONLY);
            list_free(sp->fts_child);
            sp->fts_child = nullptr;
        }
        if (sp->fts_child != nullptr) {
            if (safe_changedir(sp, p, -1, p->fts_accpath) != 0) {
                p->fts_errno = errno;
                p->fts_flags |= FTS_DONTCHDIR;
                for (FTSENT *child = sp->fts_child; child != nullptr; child = child->fts_link) {
                    child->fts_accpath = child->fts_parent->fts_accpath;
                }
            }
        } else if ((sp->fts_child = build(sp, BUILD_READ)) == nullptr) {
            return ISSET(FTS_STOP) ? nullptr : p;
        }
        p = sp->fts_child;
        sp->fts_child = nullptr;
        goto name;
    }
next:
    previous = p;
    if ((p = p->fts_link) != nullptr) {
        entry_free(previous);
        if (p->fts_level == FTS_ROOTLEVEL) {
            sp->fts_cur = p;
            if (FCHDIR(sp, sp->fts_rfd)) {
                SET(FTS_STOP);
                return nullptr;
            }
            root_load(sp, p);
            return sp->fts_cur;
        }
        if (p->fts_instr == FTS_SKIP) {
            goto next;
        }
        if (p->fts_instr == FTS_FOLLOW) {
            follow_directory(sp, p);
            p->fts_instr = FTS_NOINSTR;
        }
    name:;
        char *cursor = sp->fts_path + append_offset(sp, p->fts_parent);
        *cursor++ = '/';
        memmove(cursor, p->fts_name, p->fts_namelen + 1u);
        return sp->fts_cur = p;
    }
    p = previous->fts_parent;
    entry_free(previous);
    if (p->fts_level == FTS_ROOTPARENTLEVEL) {
        entry_free(p);
        errno = 0;
        return sp->fts_cur = nullptr;
    }
    sp->fts_path[p->fts_pathlen] = '\0';
    if (p->fts_level == FTS_ROOTLEVEL) {
        if (FCHDIR(sp, sp->fts_rfd)) {
            SET(FTS_STOP);
            sp->fts_cur = p;
            return nullptr;
        }
    } else if ((p->fts_flags & FTS_SYMFOLLOW) != 0) {
        if (FCHDIR(sp, p->fts_symfd)) {
            darwin_close_keep_errno(p->fts_symfd);
            p->fts_symfd = -1;
            SET(FTS_STOP);
            sp->fts_cur = p;
            return nullptr;
        }
        shim_close(p->fts_symfd);
        p->fts_symfd = -1;
    } else if ((p->fts_flags & FTS_DONTCHDIR) == 0 && safe_changedir(sp, p, -1, "..") != 0) {
        SET(FTS_STOP);
        sp->fts_cur = p;
        return nullptr;
    }
    p->fts_info = p->fts_errno != 0 ? FTS_ERR : FTS_DP;
    return sp->fts_cur = p;
}
DARWIN_SHIM(fts_read)

int shim_fts_set(FTS *sp, FTSENT *p, int instruction) {
    (void)sp;
    if (instruction != 0 && instruction != FTS_AGAIN && instruction != FTS_FOLLOW && instruction != FTS_NOINSTR &&
        instruction != FTS_SKIP) {
        errno = EINVAL;
        return 1;
    }
    p->fts_instr = (unsigned short)instruction;
    return 0;
}
DARWIN_SHIM(fts_set)

FTSENT *shim_fts_children(FTS *sp, int instruction) {
    if (instruction != 0 && instruction != FTS_NAMEONLY) {
        errno = EINVAL;
        return nullptr;
    }
    FTSENT *p = sp->fts_cur;
    errno = 0;
    if (ISSET(FTS_STOP)) {
        return nullptr;
    }
    if (p->fts_info == FTS_INIT) {
        return p->fts_link;
    }
    if (p->fts_info != FTS_D) {
        return nullptr;
    }
    if (sp->fts_child != nullptr) {
        list_free(sp->fts_child);
    }
    int type = BUILD_CHILD;
    if (instruction == FTS_NAMEONLY) {
        SET(FTS_NAMEONLY);
        type = BUILD_NAMES;
    }
    if (p->fts_level != FTS_ROOTLEVEL || p->fts_accpath[0] == '/' || ISSET(FTS_NOCHDIR)) {
        sp->fts_child = build(sp, type);
        if (errno != 0) {
            p->fts_errno = errno;
        }
        return sp->fts_child;
    }
    int fd = shim_open(".", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return nullptr;
    }
    sp->fts_child = build(sp, type);
    if (errno != 0) {
        p->fts_errno = errno;
    }
    bool returned = shim_fchdir(fd) == 0;
    shim_close(fd);
    return returned ? sp->fts_child : nullptr;
}
DARWIN_SHIM(fts_children)

// MARK: - ftw

static int walk(const char *path, int (*old_function)(const char *, const struct stat *, int),
                int (*function)(const char *, const struct stat *, int, struct FTW *), int descriptors, int flags) {
    FTS *sp = nullptr;
    int cwd = -1;
    int result = -1;
    if (descriptors < 1 || descriptors > OPEN_MAX) {
        errno = EINVAL;
        goto done;
    }
    int options = FTS_COMFOLLOW | ((flags & FTW_CHDIR) == 0 ? FTS_NOCHDIR : 0) |
                  ((flags & FTW_MOUNT) != 0 ? FTS_XDEV : 0) | ((flags & FTW_PHYS) != 0 ? FTS_PHYSICAL : FTS_LOGICAL);
    bool postorder = (flags & FTW_DEPTH) != 0;
    if ((flags & FTW_CHDIR) != 0) {
        if ((cwd = shim_open(".", O_RDONLY)) < 0) {
            goto done;
        }
        options |= FTS_NOCHDIR;
    }
    struct stat root_info = {};
    int root_stat = shim_stat(path, &root_info);
    if (root_stat < 0 &&
        (errno == ELOOP || errno == ENAMETOOLONG || errno == ENOENT || errno == ENOTDIR || errno == EACCES)) {
        goto done;
    }
    if (root_stat >= 0 && function != nullptr && !S_ISDIR(root_info.st_mode)) {
        errno = ENOTDIR;
        goto done;
    }
    char *paths[] = {(char *)path, nullptr};
    sp = shim_fts_open(paths, options, nullptr);
    if (sp == nullptr) {
        goto done;
    }
    result = 0;
    FTSENT *cur;
    while ((cur = shim_fts_read(sp)) != nullptr) {
        bool other_mount = (flags & FTW_MOUNT) != 0 && cur->fts_statp->st_dev != root_info.st_dev;
        int kind;
        switch (cur->fts_info) {
        case FTS_D:
            if (postorder || other_mount || shim_access(cur->fts_path, R_OK) != 0) {
                continue;
            }
            kind = FTW_D;
            break;
        case FTS_DNR:
            kind = FTW_DNR;
            break;
        case FTS_DP:
            if (!postorder || other_mount) {
                continue;
            }
            kind = FTW_DP;
            break;
        case FTS_F:
        case FTS_DEFAULT:
            if (other_mount) {
                continue;
            }
            kind = FTW_F;
            break;
        case FTS_NS:
        case FTS_NSOK:
            kind = FTW_NS;
            break;
        case FTS_SL:
            kind = FTW_SL;
            break;
        case FTS_SLNONE: {
            kind = function != nullptr ? FTW_SLN : FTW_SL;
            struct stat info;
            if (shim_stat(cur->fts_path, &info) < 0 && errno == ELOOP) {
                result = -1;
                goto done;
            }
            break;
        }
        case FTS_DC:
            if (function != nullptr && (flags & FTW_PHYS) == 0) {
                if (postorder) {
                    continue;
                }
                kind = FTW_D;
                break;
            }
            errno = ELOOP;
            result = -1;
            goto done;
        default:
            result = -1;
            goto done;
        }
        if (cwd >= 0) {
            char *directory = runtime_strdup(cur->fts_path);
            if (directory == nullptr) {
                result = -1;
                goto done;
            }
            if (kind != FTW_D) {
                directory[cur->fts_pathlen - cur->fts_namelen] = '\0';
            }
            int changed = shim_chdir(directory);
            runtime_free(directory);
            if (changed < 0) {
                if (cur->fts_pathlen == cur->fts_namelen && kind == FTW_DNR) {
                    errno = EMFILE;
                }
                result = -1;
                goto done;
            }
        }
        if (function != nullptr) {
            struct FTW position = {.base = cur->fts_pathlen - cur->fts_namelen, .level = cur->fts_level};
            result = function(cur->fts_path, cur->fts_statp, kind, &position);
        } else {
            result = old_function(cur->fts_path, cur->fts_statp, kind);
        }
        if (cwd >= 0 && shim_fchdir(cwd) < 0) {
            result = -1;
            goto done;
        }
        if (result != 0) {
            break;
        }
    }
done:;
    int saved = errno;
    if (sp != nullptr) {
        shim_fts_close(sp);
    }
    if (cwd >= 0) {
        shim_close(cwd);
    }
    errno = saved;
    return result;
}

int shim_ftw(const char *path, int (*function)(const char *, const struct stat *, int), int descriptors) {
    return walk(path, function, nullptr, descriptors, FTW_PHYS);
}
DARWIN_SHIM(ftw)

int shim_nftw(const char *path, int (*function)(const char *, const struct stat *, int, struct FTW *), int descriptors,
              int flags) {
    return walk(path, nullptr, function, descriptors, flags);
}
DARWIN_SHIM(nftw)
