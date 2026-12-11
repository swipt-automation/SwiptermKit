#include "darwin_internal.h"
#include "darwin_libc.h"

#include <TargetConditionals.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach-o/fat.h>
#include <mach-o/fixup-chains.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>


// MARK: - Unwind and runtime registration

typedef struct {
    uintptr_t dso_base;
    uintptr_t dwarf_section;
    size_t dwarf_section_length;
    uintptr_t compact_unwind_section;
    size_t compact_unwind_section_length;
} unwind_sections;

typedef struct {
    uintptr_t start;
    uintptr_t end;
    unwind_sections sections;
} unwind_entry;

static unwind_entry *unwind_entries;
static size_t unwind_count;
static size_t unwind_capacity;
static pthread_rwlock_t unwind_lock = PTHREAD_RWLOCK_INITIALIZER;

static int unwind_find(uintptr_t address, unwind_sections *info) {
    int found = 0;
    pthread_rwlock_rdlock(&unwind_lock);
    for (size_t index = 0; index < unwind_count; ++index) {
        if (address >= unwind_entries[index].start && address < unwind_entries[index].end) {
            *info = unwind_entries[index].sections;
            found = 1;
            break;
        }
    }
    pthread_rwlock_unlock(&unwind_lock);
    return found;
}

static void unwind_add(darwin_image *image) {
    pthread_rwlock_wrlock(&unwind_lock);
    if (unwind_count == unwind_capacity) {
        unwind_capacity = unwind_capacity == 0 ? 16 : unwind_capacity * 2;
        unwind_entries = realloc(unwind_entries, unwind_capacity * sizeof(unwind_entry));
    }
    unwind_entries[unwind_count++] = (unwind_entry){
        .start = image->base,
        .end = image->base + image->code[image->code_count - 1].offset + image->code[image->code_count - 1].size,
        .sections =
            {
                .dso_base = image->base,
                .dwarf_section = image->eh_frame == 0 ? 0 : image->base + image->eh_frame,
                .dwarf_section_length = image->eh_frame_size,
                .compact_unwind_section = image->unwind_info == 0 ? 0 : image->base + image->unwind_info,
                .compact_unwind_section_length = image->unwind_info_size,
            },
    };
    pthread_rwlock_unlock(&unwind_lock);
}

static void unwind_remove(darwin_image *image) {
    pthread_rwlock_wrlock(&unwind_lock);
    for (size_t index = 0; index < unwind_count; ++index) {
        if (unwind_entries[index].start == image->base) {
            unwind_entries[index] = unwind_entries[--unwind_count];
            break;
        }
    }
    pthread_rwlock_unlock(&unwind_lock);
}

// MARK: - Parsing

static uint64_t read_uleb(const uint8_t **cursor, const uint8_t *end) {
    uint64_t result = 0;
    int shift = 0;
    while (*cursor < end) {
        uint8_t byte = *(*cursor)++;
        result |= (uint64_t)(byte & 0x7F) << shift;
        shift += 7;
        if ((byte & 0x80) == 0) {
            break;
        }
    }
    return result;
}

static int64_t read_sleb(const uint8_t **cursor, const uint8_t *end) {
    int64_t result = 0;
    int shift = 0;
    uint8_t byte = 0;
    while (*cursor < end) {
        byte = *(*cursor)++;
        result |= (int64_t)(byte & 0x7F) << shift;
        shift += 7;
        if ((byte & 0x80) == 0) {
            break;
        }
    }
    if (shift < 64 && (byte & 0x40) != 0) {
        result |= -((int64_t)1 << shift);
    }
    return result;
}

static bool select_slice(darwin_image *image, char **error_message) {
    const uint8_t *file = image->file;
    uint32_t magic = *(const uint32_t *)file;
    if (magic == FAT_CIGAM || magic == FAT_MAGIC) {
        const struct fat_header *fat = (const void *)file;
        uint32_t count = OSSwapBigToHostInt32(fat->nfat_arch);
        const struct fat_arch *arches = (const void *)(fat + 1);
        const struct fat_arch *chosen = nullptr;
        for (uint32_t index = 0; index < count; ++index) {
            if ((cpu_type_t)OSSwapBigToHostInt32((uint32_t)arches[index].cputype) != CPU_TYPE_ARM64) {
                continue;
            }
            uint32_t subtype = OSSwapBigToHostInt32((uint32_t)arches[index].cpusubtype) & ~CPU_SUBTYPE_MASK;
            if (chosen == nullptr || subtype != CPU_SUBTYPE_ARM64E) {
                chosen = &arches[index];
            }
        }
        if (chosen == nullptr) {
            darwin_set_error(error_message, "%s: no arm64 slice", image->path);
            return false;
        }
        image->slice = file + OSSwapBigToHostInt32(chosen->offset);
        image->slice_size = OSSwapBigToHostInt32(chosen->size);
        return true;
    }
    image->slice = file;
    image->slice_size = image->file_size;
    const struct mach_header_64 *header = (const void *)file;
    if (header->magic != MH_MAGIC_64 || header->cputype != CPU_TYPE_ARM64) {
        darwin_set_error(error_message, "%s: not an arm64 Mach-O file", image->path);
        return false;
    }
    return true;
}

static const struct section_64 *image_sections(darwin_image *image, uint32_t *count_out);

static int range_compare(const void *left, const void *right) {
    size_t a = ((const darwin_range *)left)->offset, b = ((const darwin_range *)right)->offset;
    return a < b ? -1 : a > b;
}

// Collects the pages of the executable segments, which must not share a page with data.
static bool code_ranges(darwin_image *image, char **error_message) {
    image->code = calloc(image->segment_count, sizeof(darwin_range));
    for (uint32_t index = 0; index < image->segment_count; ++index) {
        const darwin_segment *segment = &image->segments[index];
        if ((segment->initprot & VM_PROT_EXECUTE) != 0 && segment->vmsize != 0) {
            size_t start = (segment->vmaddr - image->vm_base) & ~(uint64_t)(DARWIN_PAGE_SIZE - 1);
            image->code[image->code_count++] = (darwin_range){
                .offset = start,
                .size = DARWIN_PAGE_ROUND(segment->vmaddr + segment->vmsize - image->vm_base) - start,
            };
        }
    }
    if (image->code_count == 0) {
        darwin_set_error(error_message, "%s: no executable segment", image->path);
        return false;
    }
    qsort(image->code, image->code_count, sizeof(darwin_range), range_compare);
    uint32_t merged = 0;
    for (uint32_t index = 1; index < image->code_count; ++index) {
        darwin_range *last = &image->code[merged];
        const darwin_range *range = &image->code[index];
        if (range->offset <= last->offset + last->size) {
            size_t end = range->offset + range->size;
            last->size = end > last->offset + last->size ? end - last->offset : last->size;
        } else {
            image->code[++merged] = *range;
        }
    }
    image->code_count = merged + 1;
    for (uint32_t index = 0; index < image->segment_count; ++index) {
        const darwin_segment *segment = &image->segments[index];
        if ((segment->initprot & VM_PROT_EXECUTE) != 0 || segment->vmsize == 0) {
            continue;
        }
        size_t start = segment->vmaddr - image->vm_base, end = start + segment->vmsize;
        for (uint32_t range = 0; range < image->code_count; ++range) {
            if (start < image->code[range].offset + image->code[range].size && end > image->code[range].offset) {
                darwin_set_error(error_message, "%s: segment %.16s shares a page with code", image->path,
                                 segment->segname);
                return false;
            }
        }
    }
    return true;
}

static bool parse_image(darwin_image *image, char **error_message) {
    const struct mach_header_64 *header = (const void *)image->slice;
    if (image->slice_size < sizeof(*header) || header->magic != MH_MAGIC_64 || header->cputype != CPU_TYPE_ARM64) {
        darwin_set_error(error_message, "%s: not an arm64 Mach-O file", image->path);
        return false;
    }
    if (header->filetype != MH_EXECUTE && header->filetype != MH_DYLIB && header->filetype != MH_BUNDLE) {
        darwin_set_error(error_message, "%s: unsupported Mach-O file type %u", image->path, header->filetype);
        return false;
    }
    image->header = header;
    const uint8_t *cursor = (const uint8_t *)(header + 1);
    const uint8_t *end = cursor + header->sizeofcmds;
    image->segments = calloc(header->ncmds, sizeof(darwin_segment));
    image->deps = calloc(header->ncmds, sizeof(darwin_dep));
    image->rpaths = calloc(header->ncmds, sizeof(char *));
    uint64_t low = UINT64_MAX, high = 0;
    for (uint32_t index = 0; index < header->ncmds && cursor < end; ++index) {
        const struct load_command *command = (const void *)cursor;
        switch (command->cmd) {
        case LC_SEGMENT_64: {
            const struct segment_command_64 *segment = (const void *)command;
            if (segment->initprot == 0 && segment->vmaddr == 0) {
                break;
            }
            if (strcmp(segment->segname, SEG_LINKEDIT) == 0) {
                break;
            }
            darwin_segment *out = &image->segments[image->segment_count++];
            memcpy(out->segname, segment->segname, sizeof(out->segname));
            out->vmaddr = segment->vmaddr;
            out->vmsize = segment->vmsize;
            out->fileoff = segment->fileoff;
            out->filesize = segment->filesize;
            out->initprot = (uint32_t)segment->initprot;
            low = segment->vmaddr < low ? segment->vmaddr : low;
            high = segment->vmaddr + segment->vmsize > high ? segment->vmaddr + segment->vmsize : high;
            break;
        }
        case LC_LOAD_DYLIB:
        case LC_LOAD_WEAK_DYLIB:
        case LC_REEXPORT_DYLIB:
        case LC_LOAD_UPWARD_DYLIB:
        case LC_LAZY_LOAD_DYLIB: {
            const struct dylib_command *dylib = (const void *)command;
            darwin_dep *dep = &image->deps[image->dep_count++];
            dep->name = (const char *)command + dylib->dylib.name.offset;
            dep->weak = command->cmd == LC_LOAD_WEAK_DYLIB;
            dep->reexport = command->cmd == LC_REEXPORT_DYLIB;
            dep->upward = command->cmd == LC_LOAD_UPWARD_DYLIB;
            break;
        }
        case LC_ID_DYLIB: {
            const struct dylib_command *dylib = (const void *)command;
            image->install_name = (const char *)command + dylib->dylib.name.offset;
            break;
        }
        case LC_RPATH: {
            const struct rpath_command *rpath = (const void *)command;
            image->rpaths[image->rpath_count++] = (char *)command + rpath->path.offset;
            break;
        }
        case LC_DYLD_CHAINED_FIXUPS:
            image->chained_fixups = (const void *)command;
            break;
        case LC_DYLD_EXPORTS_TRIE: {
            const struct linkedit_data_command *trie = (const void *)command;
            image->exports = image->slice + trie->dataoff;
            image->exports_size = trie->datasize;
            break;
        }
        case LC_DYLD_INFO:
        case LC_DYLD_INFO_ONLY: {
            image->dyld_info = (const void *)command;
            if (image->dyld_info->export_size != 0) {
                image->exports = image->slice + image->dyld_info->export_off;
                image->exports_size = image->dyld_info->export_size;
            }
            break;
        }
        case LC_MAIN:
            image->entry_offset = ((const struct entry_point_command *)command)->entryoff;
            break;
        case LC_UUID:
            memcpy(image->uuid, ((const struct uuid_command *)command)->uuid, sizeof(image->uuid));
            image->has_uuid = true;
            break;
        case LC_BUILD_VERSION: {
            const struct build_version_command *version = (const void *)command;
            if (version->platform == PLATFORM_MACOS) {
                image->minimum_version = version->minos;
                image->sdk_version = version->sdk;
            }
            break;
        }
        case LC_VERSION_MIN_MACOSX: {
            const struct version_min_command *version = (const void *)command;
            image->minimum_version = version->version;
            image->sdk_version = version->sdk;
            break;
        }
        default:
            break;
        }
        cursor += command->cmdsize;
    }
    image->vm_base = low;
    image->size = DARWIN_PAGE_ROUND(high - low);
    if (!code_ranges(image, error_message)) {
        return false;
    }
    uint32_t section_count = 0;
    const struct section_64 *sections = image_sections(image, &section_count);
    uint64_t tlv_low = UINT64_MAX, tlv_high = 0, tlv_init_end = 0;
    for (uint32_t index = 0; index < section_count; ++index) {
        const struct section_64 *section = &sections[index];
        uint32_t type = section->flags & SECTION_TYPE;
        if (type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL) {
            tlv_low = section->addr < tlv_low ? section->addr : tlv_low;
            tlv_high = section->addr + section->size > tlv_high ? section->addr + section->size : tlv_high;
            if (type == S_THREAD_LOCAL_REGULAR && section->addr + section->size > tlv_init_end) {
                tlv_init_end = section->addr + section->size;
            }
        }
        if (strncmp(section->sectname, "__eh_frame", 16) == 0) {
            image->eh_frame = section->addr - low;
            image->eh_frame_size = section->size;
        } else if (strncmp(section->sectname, "__unwind_info", 16) == 0) {
            image->unwind_info = section->addr - low;
            image->unwind_info_size = section->size;
        } else if (strncmp(section->sectname, "__swift5_", 9) == 0) {
            image->has_objc = true;
        } else {
            static const char *const definitions[] = {"__objc_classlist", "__objc_nlclslist", "__objc_catlist",
                                                      "__objc_catlist2", "__objc_nlcatlist", "__objc_protolist"};
            for (size_t name = 0; name < sizeof(definitions) / sizeof(definitions[0]); ++name) {
                image->has_objc |= strncmp(section->sectname, definitions[name], 16) == 0;
            }
        }
    }
    if (tlv_high != 0) {
        image->tlv_start = tlv_low - low;
        image->tlv_size = tlv_high - tlv_low;
        image->tlv_init_size = tlv_init_end > tlv_low ? tlv_init_end - tlv_low : 0;
    }
    return true;
}

// Sections are collected from the load commands once and cached in a static buffer per call.
static const struct section_64 *image_sections(darwin_image *image, uint32_t *count_out) {
    if (image->sections == nullptr) {
        uint32_t count = 0;
        const uint8_t *cursor = (const uint8_t *)(image->header + 1);
        for (uint32_t index = 0; index < image->header->ncmds; ++index) {
            const struct load_command *command = (const void *)cursor;
            if (command->cmd == LC_SEGMENT_64) {
                count += ((const struct segment_command_64 *)command)->nsects;
            }
            cursor += command->cmdsize;
        }
        image->sections = calloc(count == 0 ? 1 : count, sizeof(struct section_64));
        cursor = (const uint8_t *)(image->header + 1);
        for (uint32_t index = 0; index < image->header->ncmds; ++index) {
            const struct load_command *command = (const void *)cursor;
            if (command->cmd == LC_SEGMENT_64) {
                const struct segment_command_64 *segment = (const void *)command;
                memcpy(&image->sections[image->section_count], segment + 1, segment->nsects * sizeof(struct section_64));
                image->section_count += segment->nsects;
            }
            cursor += command->cmdsize;
        }
    }
    *count_out = image->section_count;
    return image->sections;
}

// MARK: - Image registry

// Committed images of every domain by address, for host runtimes that ask about guest code and metadata.
static darwin_image **committed_images;
static size_t committed_count;
static pthread_rwlock_t committed_lock = PTHREAD_RWLOCK_INITIALIZER;

static void committed_add(darwin_image *image) {
    pthread_rwlock_wrlock(&committed_lock);
    committed_images = realloc(committed_images, (committed_count + 1) * sizeof(darwin_image *));
    committed_images[committed_count++] = image;
    pthread_rwlock_unlock(&committed_lock);
}

static void committed_remove(darwin_image *image) {
    pthread_rwlock_wrlock(&committed_lock);
    for (size_t index = 0; index < committed_count; ++index) {
        if (committed_images[index] == image) {
            committed_images[index] = committed_images[--committed_count];
            break;
        }
    }
    pthread_rwlock_unlock(&committed_lock);
}

darwin_image *darwin_image_find_global(uintptr_t address) {
    darwin_image *found = nullptr;
    pthread_rwlock_rdlock(&committed_lock);
    for (size_t index = 0; index < committed_count; ++index) {
        darwin_image *image = committed_images[index];
        if (address >= image->base && address < image->base + image->size) {
            found = image;
            break;
        }
    }
    pthread_rwlock_unlock(&committed_lock);
    return found;
}

// MARK: - Pool

// Pooled and resident images of every domain, guarded by `pool_lock`; `pool_cond` announces a lease given back or a
// resident image that finished loading.
static darwin_image **pool_images;
static size_t pool_count;
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_cond = PTHREAD_COND_INITIALIZER;
static uint64_t pool_generation;

// Thread-local variable keys, global since pooled and resident images live in several domains at once.
static uint32_t *free_tlv_keys;
static size_t free_tlv_key_count;
static uint32_t next_tlv_key;

static uint32_t tlv_key_allocate(void) {
    pthread_mutex_lock(&pool_lock);
    uint32_t key = free_tlv_key_count > 0 ? free_tlv_keys[--free_tlv_key_count] : ++next_tlv_key;
    pthread_mutex_unlock(&pool_lock);
    return key;
}

static void tlv_key_free(uint32_t key) {
    pthread_mutex_lock(&pool_lock);
    free_tlv_keys = realloc(free_tlv_keys, (free_tlv_key_count + 1) * sizeof(uint32_t));
    free_tlv_keys[free_tlv_key_count++] = key;
    pthread_mutex_unlock(&pool_lock);
}

static void pool_insert_locked(darwin_image *image) {
    pool_images = realloc(pool_images, (pool_count + 1) * sizeof(darwin_image *));
    pool_images[pool_count++] = image;
}

static void pool_remove(darwin_image *image) {
    pthread_mutex_lock(&pool_lock);
    for (size_t index = 0; index < pool_count; ++index) {
        if (pool_images[index] == image) {
            pool_images[index] = pool_images[--pool_count];
            pool_generation++;
            pthread_cond_broadcast(&pool_cond);
            break;
        }
    }
    pthread_mutex_unlock(&pool_lock);
}

typedef struct {
    uint64_t generation;
} pool_wait_request;

static bool pool_wait_changed(void *argument) {
    pool_wait_request *request = argument;
    pthread_mutex_lock(&pool_lock);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 100 * 1000 * 1000;
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000;
    }
    while (pool_generation == request->generation) {
        if (pthread_cond_timedwait(&pool_cond, &pool_lock, &deadline) == ETIMEDOUT) {
            break;
        }
    }
    pthread_mutex_unlock(&pool_lock);
    return true;
}

// Waits with the pool lock dropped until the pool changes. Called with the pool lock held, which it holds again after.
static void pool_wait_locked(void) {
    pool_wait_request request = {.generation = pool_generation};
    pthread_mutex_unlock(&pool_lock);
    if (darwin_thread_current() != nullptr) {
        darwin_block(pool_wait_changed, &request, sizeof(request));
    } else {
        pool_wait_changed(&request);
    }
    pthread_mutex_lock(&pool_lock);
}

static bool image_is_exclusive(const darwin_image *image) {
    return image->tier == DARWIN_IMAGE_POOLED || image->header->filetype == MH_EXECUTE;
}

static bool image_same_file(const darwin_image *image, const darwin_image *other) {
    if (image->has_uuid != other->has_uuid || (image->has_uuid && memcmp(image->uuid, other->uuid, 16) != 0)) {
        return false;
    }
    return strcmp(image->host_path, other->host_path) == 0;
}

static void domain_add_image(darwin_domain *domain, darwin_image *image) {
    domain->images = realloc(domain->images, (domain->image_count + 1) * sizeof(darwin_image *));
    domain->images[domain->image_count++] = image;
}

static bool domain_has_image(darwin_domain *domain, const darwin_image *image) {
    for (size_t index = 0; index < domain->image_count; ++index) {
        if (domain->images[index] == image) {
            return true;
        }
    }
    return false;
}

// Adds a resident image and its dependencies, all resident, to a domain. Called with the pool lock held.
static void domain_attach_resident_locked(darwin_domain *domain, darwin_image *image) {
    if (domain_has_image(domain, image)) {
        return;
    }
    image->users++;
    domain_add_image(domain, image);
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        const darwin_dep *dep = &image->deps[index];
        if (dep->kind == DARWIN_DEP_IMAGE && dep->image->tier == DARWIN_IMAGE_RESIDENT) {
            domain_attach_resident_locked(domain, dep->image);
        }
    }
}

// Whether the domain that holds a lease waits for `domain`, which must then not wait for the lease.
static bool lease_waits_for(const darwin_domain *holder, const darwin_domain *domain, darwin_domain *const *ancestors,
                            size_t ancestor_count) {
    if (holder == domain) {
        return true;
    }
    for (size_t index = 0; index < ancestor_count; ++index) {
        if (ancestors[index] == holder) {
            return true;
        }
    }
    return false;
}

// Finds a loaded copy of the file `fresh` was just read from for `domain`, whose process descends from those of
// `ancestors`: a shared resident image, the resident executable once its lease is free, or a pooled copy no domain
// holds. Returns nullptr when `fresh` loads as a new copy, which is then entered in the pool.
static darwin_image *pool_acquire(darwin_domain *domain, darwin_image *fresh, darwin_domain *const *ancestors,
                                  size_t ancestor_count) {
    pthread_mutex_lock(&pool_lock);
    for (;;) {
        darwin_image *found = nullptr;
        bool busy = false, leased = false, holder_waits = false;
        for (size_t index = 0; index < pool_count && found == nullptr; ++index) {
            darwin_image *image = pool_images[index];
            if (!image_same_file(image, fresh)) {
                continue;
            }
            if (image->tier == DARWIN_IMAGE_RESIDENT) {
                if (!image->committed || (image_is_exclusive(image) && image->lease != nullptr)) {
                    busy = true;
                    continue;
                }
                found = image;
            } else if (image->committed && image->lease == nullptr) {
                found = image;
            } else {
                leased = true;
                holder_waits = holder_waits || lease_waits_for(image->lease, domain, ancestors, ancestor_count);
            }
        }
        busy = busy || (found == nullptr && leased && !holder_waits && !darwin_exec_has_spare(fresh->size));
        if (found != nullptr) {
            if (found->tier == DARWIN_IMAGE_RESIDENT) {
                if (image_is_exclusive(found)) {
                    found->lease = domain;
                    found->reused = true;
                }
                domain_attach_resident_locked(domain, found);
            } else {
                found->lease = domain;
                found->domain = domain;
                found->reused = true;
                found->visiting = false;
                domain_add_image(domain, found);
            }
            pthread_mutex_unlock(&pool_lock);
            return found;
        }
        if (!busy) {
            break;
        }
        pool_wait_locked();
    }
    if (fresh->tier == DARWIN_IMAGE_RESIDENT) {
        fresh->users = 1;
        if (image_is_exclusive(fresh)) {
            fresh->lease = domain;
        }
    } else {
        fresh->lease = domain;
    }
    pool_insert_locked(fresh);
    pthread_mutex_unlock(&pool_lock);
    return nullptr;
}

void darwin_image_detach(darwin_domain *domain, darwin_image *image) {
    if (image->tier == DARWIN_IMAGE_TRANSIENT || !image->committed) {
        darwin_image_unload(image);
        return;
    }
    pthread_mutex_lock(&pool_lock);
    if (image->lease == domain) {
        image->lease = nullptr;
    }
    if (image->tier == DARWIN_IMAGE_RESIDENT && image->users > 0) {
        image->users--;
    }
    image->reused = false;
    pool_generation++;
    pthread_cond_broadcast(&pool_cond);
    pthread_mutex_unlock(&pool_lock);
}

// MARK: - Image files

// Collapses "." and ".." components and repeated slashes of an absolute path without looking at the file system, as
// dyld does with the paths it builds from @executable_path, @loader_path and LC_RPATH.
static void normalize_path(char *path) {
    if (path[0] != '/') {
        return;
    }
    char *out = path;
    const char *in = path;
    while (*in != '\0') {
        while (*in == '/') {
            in++;
        }
        const char *end = in + strcspn(in, "/");
        size_t length = (size_t)(end - in);
        if (length == 0) {
            break;
        }
        if (length == 1 && in[0] == '.') {
            in = end;
            continue;
        }
        if (length == 2 && in[0] == '.' && in[1] == '.') {
            while (out > path && *--out != '/') {
            }
            in = end;
            continue;
        }
        *out++ = '/';
        memmove(out, in, length);
        out += length;
        in = end;
    }
    if (out == path) {
        *out++ = '/';
    }
    *out = '\0';
}

static bool guest_file_exists(darwin_domain *domain, const char *path) {
    darwin_node node;
    return darwin_namespace_resolve(domain->container, path, true, &node) && node.kind == DARWIN_NODE_HOST &&
           node.exists && S_ISREG(node.host.st_mode);
}

// An image of the domain that a load of `name` refers to, as dyld matches loaded images by path and install name.
static darwin_image *image_loaded(darwin_domain *domain, const char *name) {
    for (size_t index = 0; index < domain->image_count; ++index) {
        darwin_image *image = domain->images[index];
        if (strcmp(image->path, name) == 0 ||
            (image->install_name != nullptr && strcmp(image->install_name, name) == 0)) {
            return image;
        }
    }
    return nullptr;
}

static bool image_in_xcode_bundle_directory(const char *path) {
    static const char *const directories[] = {".app/Contents/Frameworks/", ".app/Contents/SharedFrameworks/",
                                              ".app/Contents/PlugIns/", "/Library/Developer/PrivateFrameworks/"};
    for (size_t index = 0; index < sizeof(directories) / sizeof(directories[0]); ++index) {
        if (strstr(path, directories[index]) != nullptr) {
            return true;
        }
    }
    return false;
}

static darwin_image_tier image_classify(const darwin_image *image) {
    if (!image->has_objc) {
        return DARWIN_IMAGE_TRANSIENT;
    }
    return image->bundle || image_in_xcode_bundle_directory(image->path) ? DARWIN_IMAGE_RESIDENT
                                                                         : DARWIN_IMAGE_POOLED;
}

// Frees an image that never got memory of its own.
static void image_discard_record(darwin_image *image) {
    if (image->file != nullptr) {
        munmap(image->file, image->file_size);
    }
    free(image->segments);
    free(image->code);
    free(image->sections);
    free(image->deps);
    free(image->rpaths);
    free(image->path);
    free(image->host_path);
    free(image);
}

static darwin_image *image_open_as(darwin_domain *domain, const char *raw_path, bool bundle, char **error_message) {
    char path[DARWIN_PATH_MAX];
    strlcpy(path, raw_path, sizeof(path));
    normalize_path(path);
    darwin_node node;
    char guest[DARWIN_PATH_MAX];
    // Host frameworks hand guests the host paths of mounted images (bundle URLs): such a path names the image there.
    if (path[0] == '/' && !darwin_namespace_resolve(domain->container, path, true, &node) &&
        darwin_guest_path_from_host(domain->container, path, guest)) {
        strlcpy(path, guest, sizeof(path));
    }
    darwin_image *loaded = image_loaded(domain, path);
    if (loaded != nullptr) {
        return loaded;
    }
    char host[PATH_MAX];
    int fd = darwin_namespace_resolve(domain->container, path, true, &node) ? darwin_node_open_host(&node, O_RDONLY) : -1;
    if (fd < 0 || darwin_node_host_path(&node, host) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        darwin_set_error(error_message, "%s: %s", path, strerror(errno));
        return nullptr;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || info.st_size < (off_t)sizeof(struct mach_header_64)) {
        close(fd);
        darwin_set_error(error_message, "%s: not a Mach-O file", path);
        return nullptr;
    }
    for (size_t index = 0; index < domain->image_count; ++index) {
        darwin_image *image = domain->images[index];
        if (image->dev == info.st_dev && image->ino == info.st_ino) {
            close(fd);
            return image;
        }
    }
    void *file = mmap(nullptr, (size_t)info.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) {
        darwin_set_error(error_message, "%s: mmap failed: %s", path, strerror(errno));
        return nullptr;
    }
    darwin_image *image = calloc(1, sizeof(*image));
    image->domain = domain;
    image->path = strdup(path);
    image->host_path = strdup(host);
    image->file = file;
    image->file_size = (size_t)info.st_size;
    image->dev = info.st_dev;
    image->ino = info.st_ino;
    image->bundle = bundle;
    if (!select_slice(image, error_message) || !parse_image(image, error_message)) {
        image_discard_record(image);
        return nullptr;
    }
    image->tier = image_classify(image);
    if (image->tier != DARWIN_IMAGE_TRANSIENT) {
        darwin_domain *ancestors[64];
        size_t ancestor_count =
            domain->owner != nullptr ? darwin_process_ancestor_domains(domain->owner, ancestors, 64) : 0;
        darwin_image *pooled = pool_acquire(domain, image, ancestors, ancestor_count);
        if (pooled != nullptr) {
            image_discard_record(image);
            if (pooled->tier == DARWIN_IMAGE_POOLED) {
                free(pooled->path);
                pooled->path = strdup(path);
            }
            return pooled;
        }
    }
    image->base = darwin_exec_reserve(image->size, image->code, image->code_count);
    if (image->base == 0) {
        darwin_set_error(error_message, "%s: cannot reserve %zu KiB of executable memory", path, image->size >> 10);
        darwin_image_unload(image);
        return nullptr;
    }
    vm_address_t staging = 0;
    if (vm_allocate(mach_task_self(), &staging, image->size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        darwin_set_error(error_message, "%s: cannot allocate staging memory", path);
        darwin_image_unload(image);
        return nullptr;
    }
    image->staging = (uint8_t *)staging;
    for (uint32_t index = 0; index < image->segment_count; ++index) {
        const darwin_segment *segment = &image->segments[index];
        uint64_t size = segment->filesize < segment->vmsize ? segment->filesize : segment->vmsize;
        if (segment->fileoff + size > image->slice_size) {
            darwin_set_error(error_message, "%s: segment %.16s exceeds the file", path, segment->segname);
            darwin_image_unload(image);
            return nullptr;
        }
        memcpy(image->staging + (segment->vmaddr - image->vm_base), image->slice + segment->fileoff, size);
    }
    domain_add_image(domain, image);
    if (image->tlv_size != 0) {
        image->tlv_key = tlv_key_allocate();
    }
    return image;
}

static darwin_image *image_open(darwin_domain *domain, const char *path, char **error_message) {
    return image_open_as(domain, path, false, error_message);
}

static bool expand_path(darwin_domain *domain, darwin_image *image, const char *name, char *out, size_t size) {
    const char *main_path = domain->main_image != nullptr ? domain->main_image->path : image->path;
    const char *prefixes[] = {"@executable_path", "@loader_path"};
    // @loader_path starts at the file of the image rather than at a symbolic link it was opened through, as in dyld.
    char real_host[PATH_MAX];
    char real_guest[DARWIN_PATH_MAX];
    const char *loader_path = image->path;
    if (strncmp(name, "@loader_path", 12) == 0 && realpath(image->host_path, real_host) != nullptr) {
        darwin_path_to_guest(real_host, real_guest);
        loader_path = real_guest;
    }
    const char *bases[] = {main_path, loader_path};
    for (size_t index = 0; index < 2; ++index) {
        size_t length = strlen(prefixes[index]);
        if (strncmp(name, prefixes[index], length) == 0) {
            const char *slash = strrchr(bases[index], '/');
            int base_length = slash == nullptr ? 0 : (int)(slash - bases[index]);
            if (snprintf(out, size, "%.*s%s", base_length, bases[index], name + length) >= (int)size) {
                return false;
            }
            normalize_path(out);
            return true;
        }
    }
    if (snprintf(out, size, "%s", name) >= (int)size) {
        return false;
    }
    normalize_path(out);
    return true;
}

static bool is_libsystem(const char *name) {
    return strncmp(name, "/usr/lib/libSystem.", 19) == 0 || strncmp(name, "/usr/lib/system/", 16) == 0;
}

void darwin_library_flat_name(const char *name, char *out, size_t size) {
    size_t length = 0;
    while (*name != '\0' && length + 1 < size) {
        const char *binary = strncmp(name, ".framework/Versions/", 20) == 0 ? strchr(name + 20, '/') : nullptr;
        if (binary != nullptr) {
            length += strlcpy(out + length, ".framework", size - length);
            length = length < size ? length : size - 1;
            name = binary;
            continue;
        }
        out[length++] = *name++;
    }
    out[length] = '\0';
}

static void host_library_path(const char *name, char *out, size_t size) {
#if TARGET_OS_IOS
    darwin_library_flat_name(name, out, size);
#else
    strlcpy(out, name, size);
#endif
}

// MARK: - Host libraries

struct darwin_host_library {
    const struct mach_header_64 *header;
    void *handle;
    // LC_ID_DYLIB, which overrides name the library by.
    const char *name;
    const uint8_t *exports;
    uint32_t exports_size;
    // The libraries the load commands name, in order, which lookups open as they reach them.
    uint32_t dep_count;
    const char **deps;
    bool *reexports;
    _Atomic(darwin_host_library *) *opened;
};

static darwin_host_library **host_libraries;
static size_t host_library_count;
static pthread_mutex_t host_library_lock = PTHREAD_MUTEX_INITIALIZER;

static const struct mach_header_64 *host_library_header(const char *path, void *handle) {
    uint32_t count = _dyld_image_count();
    for (uint32_t index = 0; index < count; ++index) {
        const char *name = _dyld_get_image_name(index);
        if (name != nullptr && strcmp(name, path) == 0) {
            return (const struct mach_header_64 *)_dyld_get_image_header(index);
        }
    }
    // The cache also knows images by other paths, such as a framework's path without its Versions directory.
    for (uint32_t index = 0; index < count; ++index) {
        const char *name = _dyld_get_image_name(index);
        void *other = name != nullptr ? dlopen(name, RTLD_NOLOAD | RTLD_LAZY | RTLD_LOCAL) : nullptr;
        if (other != nullptr) {
            dlclose(other);
        }
        if (other == handle) {
            return (const struct mach_header_64 *)_dyld_get_image_header(index);
        }
    }
    return nullptr;
}

static darwin_host_library *host_library_create(const struct mach_header_64 *header, void *handle) {
    darwin_host_library *library = calloc(1, sizeof(*library));
    library->header = header;
    library->handle = handle;
    library->deps = calloc(header->ncmds, sizeof(char *));
    library->reexports = calloc(header->ncmds, sizeof(bool));
    library->opened = calloc(header->ncmds, sizeof(*library->opened));
    uint64_t text = 0, linkedit_address = 0, linkedit_offset = 0;
    uint32_t exports_offset = 0;
    const uint8_t *cursor = (const uint8_t *)(header + 1);
    for (uint32_t index = 0; index < header->ncmds; ++index) {
        const struct load_command *command = (const void *)cursor;
        switch (command->cmd) {
        case LC_SEGMENT_64: {
            const struct segment_command_64 *segment = (const void *)command;
            if (strcmp(segment->segname, SEG_TEXT) == 0) {
                text = segment->vmaddr;
            } else if (strcmp(segment->segname, SEG_LINKEDIT) == 0) {
                linkedit_address = segment->vmaddr;
                linkedit_offset = segment->fileoff;
            }
            break;
        }
        case LC_ID_DYLIB:
            library->name = (const char *)command + ((const struct dylib_command *)command)->dylib.name.offset;
            break;
        case LC_LOAD_DYLIB:
        case LC_LOAD_WEAK_DYLIB:
        case LC_REEXPORT_DYLIB:
        case LC_LOAD_UPWARD_DYLIB:
        case LC_LAZY_LOAD_DYLIB:
            library->reexports[library->dep_count] = command->cmd == LC_REEXPORT_DYLIB;
            library->deps[library->dep_count++] =
                (const char *)command + ((const struct dylib_command *)command)->dylib.name.offset;
            break;
        case LC_DYLD_EXPORTS_TRIE:
            exports_offset = ((const struct linkedit_data_command *)command)->dataoff;
            library->exports_size = ((const struct linkedit_data_command *)command)->datasize;
            break;
        case LC_DYLD_INFO:
        case LC_DYLD_INFO_ONLY:
            exports_offset = ((const struct dyld_info_command *)command)->export_off;
            library->exports_size = ((const struct dyld_info_command *)command)->export_size;
            break;
        default:
            break;
        }
        cursor += command->cmdsize;
    }
    if (library->exports_size != 0) {
        uintptr_t linkedit = (uintptr_t)header - text + linkedit_address - linkedit_offset;
        library->exports = (const uint8_t *)(linkedit + exports_offset);
    }
    return library;
}

const char *darwin_host_library_path(const char *name) {
    return strncmp(name, "@host/", 6) == 0 ? name + 5 : nullptr;
}

darwin_host_library *darwin_host_library_open(const char *name) {
    const char *host = darwin_host_library_path(name);
    char path[DARWIN_PATH_MAX];
    host_library_path(host != nullptr ? host : name, path, sizeof(path));
    void *handle = _dyld_shared_cache_contains_path(path) ? dlopen(path, RTLD_LAZY | RTLD_LOCAL) : nullptr;
    const struct mach_header_64 *header = handle != nullptr ? host_library_header(path, handle) : nullptr;
    if (header == nullptr) {
        if (handle != nullptr) {
            dlclose(handle);
        }
        return nullptr;
    }
    pthread_mutex_lock(&host_library_lock);
    darwin_host_library *library = nullptr;
    for (size_t index = 0; index < host_library_count && library == nullptr; ++index) {
        if (host_libraries[index]->header == header) {
            library = host_libraries[index];
        }
    }
    if (library == nullptr) {
        library = host_library_create(header, handle);
        host_libraries = realloc(host_libraries, (host_library_count + 1) * sizeof(*host_libraries));
        host_libraries[host_library_count++] = library;
        handle = nullptr;
    }
    pthread_mutex_unlock(&host_library_lock);
    if (handle != nullptr) {
        dlclose(handle);
    }
    return library;
}

bool darwin_host_library_is(const void *handle) {
    pthread_mutex_lock(&host_library_lock);
    bool found = false;
    for (size_t index = 0; index < host_library_count && !found; ++index) {
        found = host_libraries[index] == handle;
    }
    pthread_mutex_unlock(&host_library_lock);
    return found;
}

void *darwin_host_library_handle(const darwin_host_library *library) {
    return library->handle;
}

static darwin_host_library *host_library_dep(darwin_host_library *library, uint32_t index) {
    darwin_host_library *dep = atomic_load_explicit(&library->opened[index], memory_order_acquire);
    if (dep == nullptr) {
        dep = darwin_host_library_open(library->deps[index]);
        atomic_store_explicit(&library->opened[index], dep, memory_order_release);
    }
    return dep;
}

typedef enum {
    LIBRARY_NONE,
    LIBRARY_FILE,
    LIBRARY_HOST,
} library_location;

// A library path names a file of the container, or else the image of the host's shared cache at that path.
static library_location locate_library(darwin_domain *domain, const char *path) {
    if (guest_file_exists(domain, path)) {
        return LIBRARY_FILE;
    }
    char host[DARWIN_PATH_MAX];
    host_library_path(path, host, sizeof(host));
    return _dyld_shared_cache_contains_path(host) ? LIBRARY_HOST : LIBRARY_NONE;
}

// The images whose loading led to the current load, innermost first. An @rpath search tries the LC_RPATHs of each in
// turn and then those of the main executable, as dyld does.
typedef struct load_chain {
    darwin_image *image;
    const struct load_chain *previous;
} load_chain;

static bool load_dependencies(darwin_image *image, const load_chain *previous, char **error_message);

static library_location rpath_search(darwin_domain *domain, darwin_image *owner, const char *rest, char *path,
                                     size_t size) {
    for (uint32_t index = 0; index < owner->rpath_count; ++index) {
        char base[DARWIN_PATH_MAX];
        if (expand_path(domain, owner, owner->rpaths[index], base, sizeof(base)) &&
            snprintf(path, size, "%s/%s", base, rest) < (int)size) {
            normalize_path(path);
            library_location location = locate_library(domain, path);
            if (location != LIBRARY_NONE) {
                return location;
            }
        }
    }
    return LIBRARY_NONE;
}

// "Foo.framework/Foo" or "Foo.framework/Versions/A/Foo" at the end of `path`, as dyld's getFrameworkPartialPath.
static const char *framework_partial_path(const char *path) {
    const char *suffix = nullptr;
    for (const char *found = strstr(path, ".framework/"); found != nullptr; found = strstr(found + 1, ".framework/")) {
        suffix = found;
    }
    if (suffix == nullptr) {
        return nullptr;
    }
    const char *start = suffix;
    while (start > path && start[-1] != '/') {
        start--;
    }
    const char *leaf = strrchr(path, '/');
    size_t length = (size_t)(suffix - start);
    return strlen(leaf + 1) == length && strncmp(start, leaf + 1, length) == 0 ? start : nullptr;
}

// dyld's standard fallback directories, which it searches for the libraries of binaries built with an SDK older than
// macOS 14.
static library_location fallback_search(darwin_domain *domain, const char *name, char *path, size_t size) {
    static const char *const framework_directories[] = {"/Library/Frameworks", "/System/Library/Frameworks"};
    static const char *const library_directories[] = {"/usr/local/lib", "/usr/lib"};
    const char *partial = framework_partial_path(name);
    const char *leaf = strrchr(name, '/');
    leaf = partial != nullptr ? partial : leaf == nullptr ? name : leaf + 1;
    const char *const *directories = partial != nullptr ? framework_directories : library_directories;
    for (size_t index = 0; index < 2; ++index) {
        if (snprintf(path, size, "%s/%s", directories[index], leaf) >= (int)size || strcmp(path, name) == 0) {
            continue;
        }
        library_location location = locate_library(domain, path);
        if (location != LIBRARY_NONE) {
            return location;
        }
    }
    return LIBRARY_NONE;
}

// Finds what `name`, loaded on behalf of `image` (whose @loader_path it is), refers to.
static library_location find_library(darwin_domain *domain, darwin_image *image, const load_chain *chain,
                                     const char *name, char *path, size_t size) {
    library_location location = LIBRARY_NONE;
    if (strncmp(name, "@rpath/", 7) == 0) {
        bool main_searched = false;
        for (const load_chain *link = chain; link != nullptr && location == LIBRARY_NONE; link = link->previous) {
            location = rpath_search(domain, link->image, name + 7, path, size);
            main_searched |= link->image == domain->main_image;
        }
        if (location == LIBRARY_NONE && !main_searched && domain->main_image != nullptr) {
            location = rpath_search(domain, domain->main_image, name + 7, path, size);
        }
    } else if (image != nullptr && expand_path(domain, image, name, path, size) && path[0] == '/') {
        location = locate_library(domain, path);
    }
    if (location == LIBRARY_NONE && image != nullptr && image->sdk_version < 0x000E0000) {
        location = fallback_search(domain, name, path, size);
    }
    return location;
}

static bool resolve_dependency(darwin_image *image, darwin_dep *dep, const load_chain *chain, char **error_message) {
    darwin_domain *domain = image->domain;
    if (is_libsystem(dep->name)) {
        dep->kind = DARWIN_DEP_LIBSYSTEM;
        return true;
    }
    if (darwin_host_library_path(dep->name) != nullptr) {
        dep->host = darwin_host_library_open(dep->name);
        dep->kind = dep->host != nullptr ? DARWIN_DEP_HOST : DARWIN_DEP_MISSING;
        return true;
    }
    // Loaded images are matched by name before any search, so an install name stands for its image wherever it is.
    darwin_image *loaded = image_loaded(domain, dep->name);
    if (loaded != nullptr) {
        dep->image = loaded;
        dep->kind = DARWIN_DEP_IMAGE;
        return true;
    }
    if (dep->kind == DARWIN_DEP_HOST) {
        return true;
    }
    char path[DARWIN_PATH_MAX];
    switch (find_library(domain, image, chain, dep->name, path, sizeof(path))) {
    case LIBRARY_FILE:
        dep->image = image_open(domain, path, error_message);
        if (dep->image == nullptr) {
            return false;
        }
        dep->kind = DARWIN_DEP_IMAGE;
        return load_dependencies(dep->image, chain, error_message);
    case LIBRARY_HOST:
        dep->host = darwin_host_library_open(path);
        dep->kind = dep->host != nullptr ? DARWIN_DEP_HOST : DARWIN_DEP_MISSING;
        return true;
    case LIBRARY_NONE:
        dep->kind = DARWIN_DEP_MISSING;
        return true;
    }
    return true;
}

static bool load_dependencies(darwin_image *image, const load_chain *previous, char **error_message) {
    if (image->visiting) {
        return true;
    }
    image->visiting = true;
    load_chain chain = {.image = image, .previous = previous};
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        if (!resolve_dependency(image, &image->deps[index], &chain, error_message)) {
            return false;
        }
    }
    return true;
}

// MARK: - Symbols

static const uint8_t *trie_find(const uint8_t *start, const uint8_t *end, const char *name) {
    const uint8_t *node = start;
    while (node < end) {
        const uint8_t *cursor = node;
        uint64_t terminal = read_uleb(&cursor, end);
        if (*name == '\0' && terminal != 0) {
            return cursor;
        }
        const uint8_t *children = cursor + terminal;
        if (children >= end) {
            return nullptr;
        }
        uint8_t count = *children++;
        const uint8_t *next = nullptr;
        for (uint8_t child = 0; child < count && next == nullptr; ++child) {
            const char *edge = (const char *)children;
            size_t length = strnlen(edge, (size_t)(end - children));
            children += length + 1;
            uint64_t offset = read_uleb(&children, end);
            if (strncmp(name, edge, length) == 0) {
                name += length;
                next = start + offset;
            }
        }
        if (next == nullptr) {
            return nullptr;
        }
        node = next;
    }
    return nullptr;
}

static bool resolve_in_dep(darwin_image *image, darwin_dep *dep, const char *name, uintptr_t *address);

bool darwin_image_lookup(darwin_image *image, const char *name, uintptr_t *address) {
    if (image->exports != nullptr) {
        const uint8_t *end = image->exports + image->exports_size;
        const uint8_t *info = trie_find(image->exports, end, name);
        if (info != nullptr) {
            uint64_t flags = read_uleb(&info, end);
            if ((flags & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
                uint64_t ordinal = read_uleb(&info, end);
                const char *imported = (const char *)info;
                if (*imported == '\0') {
                    imported = name;
                }
                if (ordinal == 0 || ordinal > image->dep_count) {
                    return false;
                }
                return resolve_in_dep(image, &image->deps[ordinal - 1], imported, address);
            }
            uint64_t offset = read_uleb(&info, end);
            switch (flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) {
            case EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE:
                *address = (uintptr_t)offset;
                return true;
            default:
                if ((flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) != 0) {
                    uint64_t resolver = read_uleb(&info, end);
                    if (image->committed) {
                        uintptr_t (*function)(void) = (void *)(image->base + resolver);
                        *address = function();
                        return true;
                    }
                }
                *address = image->base + (uintptr_t)offset;
                return true;
            }
        }
    }
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        if (image->deps[index].reexport && resolve_in_dep(image, &image->deps[index], name, address)) {
            return true;
        }
    }
    return false;
}

// As dyld looks a symbol up in a library of the two-level namespace: its exports, then the libraries it re-exports. An
// override of a library stands for the library's own export.
bool darwin_host_library_lookup(darwin_domain *domain, darwin_host_library *library, const char *name,
                                uintptr_t *address) {
    if (darwin_override_resolve(domain, library->name, name, address)) {
        return true;
    }
    if (library->exports != nullptr) {
        const uint8_t *end = library->exports + library->exports_size;
        const uint8_t *info = trie_find(library->exports, end, name);
        if (info != nullptr) {
            uint64_t flags = read_uleb(&info, end);
            if ((flags & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
                uint64_t ordinal = read_uleb(&info, end);
                const char *imported = *(const char *)info == '\0' ? name : (const char *)info;
                darwin_host_library *dep = ordinal != 0 && ordinal <= library->dep_count
                                               ? host_library_dep(library, (uint32_t)ordinal - 1)
                                               : nullptr;
                return dep != nullptr && darwin_host_library_lookup(domain, dep, imported, address);
            }
            uint64_t offset = read_uleb(&info, end);
            if ((flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) == EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE) {
                *address = (uintptr_t)offset;
            } else if ((flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) != 0) {
                uintptr_t (*resolver)(void) = (void *)((uintptr_t)library->header + read_uleb(&info, end));
                *address = resolver();
            } else {
                *address = (uintptr_t)library->header + (uintptr_t)offset;
            }
            return true;
        }
    }
    for (uint32_t index = 0; index < library->dep_count; ++index) {
        darwin_host_library *dep = library->reexports[index] ? host_library_dep(library, index) : nullptr;
        if (dep != nullptr && darwin_host_library_lookup(domain, dep, name, address)) {
            return true;
        }
    }
    return false;
}

// Per-process state of libSystem for `image`: resident images share the state that stands for every process.
static darwin_domain *state_domain(darwin_image *image) {
    return image->tier == DARWIN_IMAGE_RESIDENT ? nullptr : image->domain;
}

static bool resolve_in_dep(darwin_image *image, darwin_dep *dep, const char *name, uintptr_t *address) {
    switch (dep->kind) {
    case DARWIN_DEP_IMAGE:
        return darwin_image_lookup(dep->image, name, address);
    case DARWIN_DEP_LIBSYSTEM:
        return darwin_libsystem_resolve(state_domain(image), name, address);
    case DARWIN_DEP_HOST:
        return darwin_host_library_lookup(state_domain(image), dep->host, name, address);
    case DARWIN_DEP_MISSING:
        return false;
    }
    return false;
}

static bool resolve_flat(darwin_domain *domain, darwin_image *image, const char *name, uintptr_t *address) {
    for (size_t index = 0; index < domain->image_count; ++index) {
        if (darwin_image_lookup(domain->images[index], name, address)) {
            return true;
        }
    }
    if (darwin_libsystem_resolve(state_domain(image), name, address)) {
        return true;
    }
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        if (image->deps[index].kind != DARWIN_DEP_IMAGE && resolve_in_dep(image, &image->deps[index], name, address)) {
            return true;
        }
    }
    return false;
}

static uintptr_t resolve_bind(darwin_image *image, int64_t ordinal, const char *name, bool weak_import) {
    darwin_domain *domain = image->domain;
    uintptr_t address = 0;
    bool found = false;
    const char *library = "flat namespace";
    if (ordinal > 0 && (uint64_t)ordinal <= image->dep_count) {
        darwin_dep *dep = &image->deps[ordinal - 1];
        library = dep->name;
        found = resolve_in_dep(image, dep, name, &address);
        // As with dyld, every symbol of a weakly linked library that is missing binds to 0.
        weak_import = weak_import || (dep->weak && dep->kind == DARWIN_DEP_MISSING);
    } else if (ordinal == BIND_SPECIAL_DYLIB_SELF) {
        found = darwin_image_lookup(image, name, &address);
    } else if (ordinal == BIND_SPECIAL_DYLIB_MAIN_EXECUTABLE) {
        found = domain->main_image != nullptr && darwin_image_lookup(domain->main_image, name, &address);
    } else {
        found = resolve_flat(domain, image, name, &address);
    }
    if (found) {
        return address;
    }
    return weak_import ? 0 : darwin_missing_symbol(library, name, image->minimum_version);
}

// Whether a bind of `image` refers to what differs between the domains that use the image over time: images that are
// not resident, per-process libSystem state, and lookups in the domain's images.
static bool bind_per_domain(darwin_image *image, int64_t ordinal, const char *name) {
    if (ordinal == BIND_SPECIAL_DYLIB_SELF) {
        return false;
    }
    if (ordinal < 0 || (uint64_t)ordinal > image->dep_count) {
        return true;
    }
    const darwin_dep *dep = &image->deps[ordinal - 1];
    switch (dep->kind) {
    case DARWIN_DEP_IMAGE:
        return dep->image->tier != DARWIN_IMAGE_RESIDENT;
    case DARWIN_DEP_LIBSYSTEM:
        return darwin_libsystem_is_state(name);
    default:
        return false;
    }
}

// MARK: - Fixups

// Fixups run once in the staging copy of a new image. A selective pass instead redoes only the binds that refer to
// per-domain targets (bind_per_domain), reading the original chains from the file: for a pooled image that a new domain
// reuses, in its live memory, and for a new image that became resident after binding, in its staging copy.
typedef struct {
    darwin_image *image;
    bool selective;
} fixup_pass;

// Signs as dyld does, on the keys of this process, which arm64e code authenticates with whether it runs in place or
// interpreted.
static uint64_t sign_fixup(uint64_t value, const struct dyld_chained_ptr_arm64e_auth_rebase *auth, uint64_t location) {
    if (value == 0) {
        return 0;
    }
    uint64_t discriminator = auth->addrDiv != 0 ? (location & 0x0000FFFFFFFFFFFF) | ((uint64_t)auth->diversity << 48)
                                                : auth->diversity;
    switch (auth->key) {
    case 0: __asm__(".arch_extension pauth\n\tpacia %0, %1" : "+r"(value) : "r"(discriminator)); break;
    case 1: __asm__(".arch_extension pauth\n\tpacib %0, %1" : "+r"(value) : "r"(discriminator)); break;
    case 2: __asm__(".arch_extension pauth\n\tpacda %0, %1" : "+r"(value) : "r"(discriminator)); break;
    case 3: __asm__(".arch_extension pauth\n\tpacdb %0, %1" : "+r"(value) : "r"(discriminator)); break;
    }
    return value;
}

static uint64_t *fixup_location(const fixup_pass *pass, uint64_t offset) {
    darwin_image *image = pass->image;
    return image->committed ? (uint64_t *)(image->base + offset) : (uint64_t *)(image->staging + offset);
}

// The value the file holds at `offset` from the image base, where a selective pass reads the fixup chains.
static uint64_t fixup_raw(const fixup_pass *pass, uint64_t offset) {
    darwin_image *image = pass->image;
    if (!pass->selective) {
        return *(uint64_t *)(image->staging + offset);
    }
    for (uint32_t index = 0; index < image->segment_count; ++index) {
        const darwin_segment *segment = &image->segments[index];
        uint64_t start = segment->vmaddr - image->vm_base;
        if (offset >= start && offset + 8 <= start + segment->filesize) {
            uint64_t raw;
            memcpy(&raw, image->slice + segment->fileoff + (offset - start), sizeof(raw));
            return raw;
        }
    }
    return 0;
}

static bool apply_chained_fixups(const fixup_pass *pass, char **error_message) {
    darwin_image *image = pass->image;
    const uint8_t *data = image->slice + image->chained_fixups->dataoff;
    const struct dyld_chained_fixups_header *header = (const void *)data;
    if (header->fixups_version != 0) {
        darwin_set_error(error_message, "%s: unsupported chained fixups version %u", image->path,
                         header->fixups_version);
        return false;
    }
    uint32_t import_count = header->imports_count;
    uintptr_t *targets = calloc(import_count == 0 ? 1 : import_count, sizeof(uintptr_t));
    int64_t *addends = calloc(import_count == 0 ? 1 : import_count, sizeof(int64_t));
    bool *selected = calloc(import_count == 0 ? 1 : import_count, sizeof(bool));
    const char *symbols = (const char *)data + header->symbols_offset;
    const uint8_t *imports = data + header->imports_offset;
    for (uint32_t index = 0; index < import_count; ++index) {
        int64_t ordinal;
        uint32_t name_offset;
        bool weak;
        switch (header->imports_format) {
        case DYLD_CHAINED_IMPORT: {
            const struct dyld_chained_import *import = (const void *)(imports + index * sizeof(*import));
            ordinal = (int8_t)import->lib_ordinal;
            weak = import->weak_import;
            name_offset = import->name_offset;
            break;
        }
        case DYLD_CHAINED_IMPORT_ADDEND: {
            const struct dyld_chained_import_addend *import = (const void *)(imports + index * sizeof(*import));
            ordinal = (int8_t)import->lib_ordinal;
            weak = import->weak_import;
            name_offset = import->name_offset;
            addends[index] = import->addend;
            break;
        }
        case DYLD_CHAINED_IMPORT_ADDEND64: {
            const struct dyld_chained_import_addend64 *import = (const void *)(imports + index * sizeof(*import));
            ordinal = (int16_t)import->lib_ordinal;
            weak = import->weak_import;
            name_offset = import->name_offset;
            addends[index] = (int64_t)import->addend;
            break;
        }
        default:
            darwin_set_error(error_message, "%s: unsupported chained import format %u", image->path,
                             header->imports_format);
            free(targets);
            free(addends);
            free(selected);
            return false;
        }
        const char *name = symbols + name_offset;
        selected[index] = !pass->selective || bind_per_domain(image, ordinal, name);
        if (selected[index]) {
            targets[index] = resolve_bind(image, ordinal, name, weak);
        }
    }
    const struct dyld_chained_starts_in_image *starts = (const void *)(data + header->starts_offset);
    bool ok = true;
    for (uint32_t segment = 0; segment < starts->seg_count && ok; ++segment) {
        if (starts->seg_info_offset[segment] == 0) {
            continue;
        }
        const struct dyld_chained_starts_in_segment *info =
            (const void *)((const uint8_t *)starts + starts->seg_info_offset[segment]);
        uint16_t format = info->pointer_format;
        bool arm64e = format == DYLD_CHAINED_PTR_ARM64E || format == DYLD_CHAINED_PTR_ARM64E_USERLAND ||
                      format == DYLD_CHAINED_PTR_ARM64E_USERLAND24;
        if (format != DYLD_CHAINED_PTR_64 && format != DYLD_CHAINED_PTR_64_OFFSET && !arm64e) {
            darwin_set_error(error_message, "%s: unsupported chained pointer format %u", image->path, format);
            ok = false;
            break;
        }
        for (uint32_t page = 0; page < info->page_count; ++page) {
            uint16_t start = info->page_start[page];
            if (start == DYLD_CHAINED_PTR_START_NONE) {
                continue;
            }
            uint64_t offset = info->segment_offset + (uint64_t)page * info->page_size + start;
            for (;;) {
                if (offset + 8 > image->size) {
                    darwin_set_error(error_message, "%s: chained fixup outside the image", image->path);
                    ok = false;
                    break;
                }
                uint64_t raw = fixup_raw(pass, offset);
                uint64_t next, ordinal = UINT64_MAX;
                int64_t addend = 0;
                uint64_t rebase_target = 0, high8 = 0;
                bool vmaddr_target = false;
                const struct dyld_chained_ptr_arm64e_auth_rebase *signing = nullptr;
                if (arm64e) {
                    const struct dyld_chained_ptr_arm64e_rebase *rebase = (const void *)&raw;
                    bool auth = rebase->auth != 0;
                    if (auth) {
                        signing = (const void *)&raw;
                    }
                    next = rebase->next;
                    if (rebase->bind != 0) {
                        if (format == DYLD_CHAINED_PTR_ARM64E_USERLAND24) {
                            const struct dyld_chained_ptr_arm64e_bind24 *bind = (const void *)&raw;
                            ordinal = bind->ordinal;
                            addend = auth ? 0 : (int64_t)((int32_t)(bind->addend << 13) >> 13);
                        } else {
                            const struct dyld_chained_ptr_arm64e_bind *bind = (const void *)&raw;
                            ordinal = bind->ordinal;
                            addend = auth ? 0 : (int64_t)((int32_t)(bind->addend << 13) >> 13);
                        }
                    } else if (auth) {
                        rebase_target = ((const struct dyld_chained_ptr_arm64e_auth_rebase *)(const void *)&raw)->target;
                    } else {
                        rebase_target = rebase->target;
                        high8 = rebase->high8;
                        vmaddr_target = format == DYLD_CHAINED_PTR_ARM64E;
                    }
                } else if ((raw >> 63) != 0) {
                    const struct dyld_chained_ptr_64_bind *bind = (const void *)&raw;
                    next = bind->next;
                    ordinal = bind->ordinal;
                    addend = bind->addend;
                } else {
                    const struct dyld_chained_ptr_64_rebase *rebase = (const void *)&raw;
                    next = rebase->next;
                    rebase_target = rebase->target;
                    high8 = rebase->high8;
                    vmaddr_target = format == DYLD_CHAINED_PTR_64;
                }
                if (ordinal != UINT64_MAX) {
                    if (ordinal >= import_count) {
                        darwin_set_error(error_message, "%s: bind ordinal out of range", image->path);
                        ok = false;
                        break;
                    }
                    if (selected[ordinal]) {
                        uintptr_t target = targets[ordinal];
                        uint64_t value = target == 0 ? 0 : target + (uint64_t)addends[ordinal] + (uint64_t)addend;
                        *fixup_location(pass, offset) =
                            signing != nullptr ? sign_fixup(value, signing, image->base + offset) : value;
                    }
                } else if (!pass->selective) {
                    if (vmaddr_target) {
                        rebase_target -= image->vm_base;
                    }
                    uint64_t value = (image->base + rebase_target) | (high8 << 56);
                    *fixup_location(pass, offset) =
                        signing != nullptr ? sign_fixup(value, signing, image->base + offset) : value;
                }
                if (next == 0) {
                    break;
                }
                offset += next * (arm64e ? 8 : 4);
            }
            if (!ok) {
                break;
            }
        }
    }
    free(targets);
    free(addends);
    free(selected);
    return ok;
}

static bool segment_offset(darwin_image *image, uint32_t index, uint64_t offset, uint64_t *out) {
    const uint8_t *cursor = (const uint8_t *)(image->header + 1);
    uint32_t segment_index = 0;
    for (uint32_t command_index = 0; command_index < image->header->ncmds; ++command_index) {
        const struct load_command *command = (const void *)cursor;
        if (command->cmd == LC_SEGMENT_64) {
            if (segment_index == index) {
                const struct segment_command_64 *segment = (const void *)command;
                *out = segment->vmaddr - image->vm_base + offset;
                return *out + 8 <= image->size;
            }
            segment_index++;
        }
        cursor += command->cmdsize;
    }
    return false;
}

static bool run_rebase_opcodes(darwin_image *image, char **error_message) {
    const struct dyld_info_command *info = image->dyld_info;
    const uint8_t *cursor = image->slice + info->rebase_off;
    const uint8_t *end = cursor + info->rebase_size;
    uint32_t segment = 0;
    uint64_t offset = 0;
    intptr_t slide = (intptr_t)image->base - (intptr_t)image->vm_base;
    while (cursor < end) {
        uint8_t byte = *cursor++;
        uint8_t immediate = byte & REBASE_IMMEDIATE_MASK;
        uint64_t count = 0, skip = 0;
        switch (byte & REBASE_OPCODE_MASK) {
        case REBASE_OPCODE_DONE:
            return true;
        case REBASE_OPCODE_SET_TYPE_IMM:
            break;
        case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            segment = immediate;
            offset = read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_ADD_ADDR_ULEB:
            offset += read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
            offset += (uint64_t)immediate * 8;
            break;
        case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
            count = immediate;
            break;
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
            count = read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
            count = 1;
            skip = read_uleb(&cursor, end);
            break;
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB:
            count = read_uleb(&cursor, end);
            skip = read_uleb(&cursor, end);
            break;
        default:
            darwin_set_error(error_message, "%s: bad rebase opcode 0x%x", image->path, byte);
            return false;
        }
        for (uint64_t index = 0; index < count; ++index) {
            uint64_t location;
            if (!segment_offset(image, segment, offset, &location)) {
                darwin_set_error(error_message, "%s: rebase outside the image", image->path);
                return false;
            }
            *(uint64_t *)(image->staging + location) += (uint64_t)slide;
            offset += 8 + skip;
        }
    }
    return true;
}

typedef enum {
    BIND_REGULAR,
    BIND_LAZY,
    BIND_WEAK,
} bind_kind;

static bool run_bind_opcodes(const fixup_pass *pass, uint32_t off, uint32_t size, bind_kind kind,
                             char **error_message) {
    darwin_image *image = pass->image;
    const uint8_t *cursor = image->slice + off;
    const uint8_t *end = cursor + size;
    uint32_t segment = 0;
    uint64_t offset = 0;
    int64_t ordinal = 0, addend = 0;
    const char *name = nullptr;
    bool weak_import = false;
    bool strong_definition = false;
    while (cursor < end) {
        uint8_t byte = *cursor++;
        uint8_t immediate = byte & BIND_IMMEDIATE_MASK;
        uint64_t count = 0, skip = 0;
        switch (byte & BIND_OPCODE_MASK) {
        case BIND_OPCODE_DONE:
            if (kind != BIND_LAZY) {
                return true;
            }
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
            ordinal = immediate;
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
            ordinal = (int64_t)read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
            ordinal = immediate == 0 ? 0 : (int8_t)(BIND_OPCODE_MASK | immediate);
            break;
        case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
            name = (const char *)cursor;
            cursor += strnlen(name, (size_t)(end - cursor)) + 1;
            weak_import = (immediate & BIND_SYMBOL_FLAGS_WEAK_IMPORT) != 0;
            strong_definition = (immediate & BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION) != 0;
            break;
        case BIND_OPCODE_SET_TYPE_IMM:
            break;
        case BIND_OPCODE_SET_ADDEND_SLEB:
            addend = read_sleb(&cursor, end);
            break;
        case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            segment = immediate;
            offset = read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_ADD_ADDR_ULEB:
            offset += read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_DO_BIND:
            count = 1;
            break;
        case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
            count = 1;
            skip = read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
            count = 1;
            skip = (uint64_t)immediate * 8;
            break;
        case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
            count = read_uleb(&cursor, end);
            skip = read_uleb(&cursor, end);
            break;
        case BIND_OPCODE_THREADED:
            darwin_set_error(error_message, "%s: threaded binds are unsupported", image->path);
            return false;
        default:
            darwin_set_error(error_message, "%s: bad bind opcode 0x%x", image->path, byte);
            return false;
        }
        for (uint64_t index = 0; index < count; ++index) {
            uint64_t location;
            if (name == nullptr || !segment_offset(image, segment, offset, &location)) {
                darwin_set_error(error_message, "%s: bind outside the image", image->path);
                return false;
            }
            if (kind == BIND_WEAK) {
                uintptr_t target;
                if (!strong_definition && resolve_flat(image->domain, image, name, &target)) {
                    *fixup_location(pass, location) = target + (uint64_t)addend;
                }
            } else if (!pass->selective || bind_per_domain(image, ordinal, name)) {
                uintptr_t target = resolve_bind(image, ordinal, name, weak_import);
                *fixup_location(pass, location) = target == 0 ? 0 : target + (uint64_t)addend;
            }
            offset += 8 + skip;
        }
    }
    return true;
}

static uint64_t *objc_link(const fixup_pass *pass, uint64_t address, uint64_t offset) {
    darwin_image *image = pass->image;
    address &= 0x00FFFFFFFFFFFFFF;
    if (address < image->base || address + offset + 8 > image->base + image->size) {
        return nullptr;
    }
    return fixup_location(pass, address - image->base + offset);
}

static void unlink_missing(uint64_t *link) {
    if (link != nullptr && darwin_missing_symbol_range((uintptr_t)(*link & 0x00FFFFFFFFFFFFFF))) {
        *link = 0;
    }
}

// libobjc does not register a class whose superclass is nil although it is not a root class, nor a category whose
// class is nil (objc4 missingWeakSuperclass, attachCategories), as for a weakly linked class that is missing. A missing
// class that strong imports name gets the same treatment where classes and categories link to it.
static void unlink_missing_classes(const fixup_pass *pass) {
    darwin_image *image = pass->image;
    uint32_t count = 0;
    const struct section_64 *sections = image_sections(image, &count);
    for (uint32_t index = 0; index < count; ++index) {
        const struct section_64 *section = &sections[index];
        bool classes = strncmp(section->sectname, "__objc_classlist", 16) == 0;
        bool categories = strncmp(section->sectname, "__objc_catlist", 16) == 0 ||
                          strncmp(section->sectname, "__objc_catlist2", 16) == 0 ||
                          strncmp(section->sectname, "__objc_nlcatlist", 16) == 0;
        uint64_t list = image->base + (section->addr - image->vm_base);
        for (uint64_t entry = 0; (classes || categories) && entry + 8 <= section->size; entry += 8) {
            uint64_t *object = objc_link(pass, list, entry);
            if (object == nullptr) {
                continue;
            }
            if (categories) {
                unlink_missing(objc_link(pass, *object, 8));
                continue;
            }
            unlink_missing(objc_link(pass, *object, 8));
            uint64_t *metaclass = objc_link(pass, *object, 0);
            if (metaclass != nullptr) {
                unlink_missing(objc_link(pass, *metaclass, 0));
                unlink_missing(objc_link(pass, *metaclass, 8));
            }
        }
    }
}

static bool apply_fixups(darwin_image *image, bool selective, char **error_message) {
    fixup_pass pass = {.image = image, .selective = selective};
    bool applied = true;
    if (image->chained_fixups != nullptr) {
        applied = apply_chained_fixups(&pass, error_message);
    } else if (image->dyld_info != nullptr) {
        const struct dyld_info_command *info = image->dyld_info;
        applied = (selective || run_rebase_opcodes(image, error_message)) &&
                  run_bind_opcodes(&pass, info->bind_off, info->bind_size, BIND_REGULAR, error_message) &&
                  run_bind_opcodes(&pass, info->lazy_bind_off, info->lazy_bind_size, BIND_LAZY, error_message) &&
                  run_bind_opcodes(&pass, info->weak_bind_off, info->weak_bind_size, BIND_WEAK, error_message);
    }
    if (applied && image->has_objc) {
        unlink_missing_classes(&pass);
    }
    return applied;
}

// MARK: - Tiers

// Whether a category of the image, bound but not committed, extends a class of another image.
static bool image_extends_other_classes(darwin_image *image) {
    uint32_t count = 0;
    const struct section_64 *sections = image_sections(image, &count);
    for (uint32_t index = 0; index < count; ++index) {
        const struct section_64 *section = &sections[index];
        if (strncmp(section->sectname, "__objc_catlist", 16) != 0 &&
            strncmp(section->sectname, "__objc_catlist2", 16) != 0 &&
            strncmp(section->sectname, "__objc_nlcatlist", 16) != 0) {
            continue;
        }
        uint64_t offset = section->addr - image->vm_base;
        for (uint64_t entry = 0; entry + 8 <= section->size; entry += 8) {
            uint64_t category = *(const uint64_t *)(image->staging + offset + entry) & 0x00FFFFFFFFFFFFFF;
            if (category < image->base || category + 16 > image->base + image->size) {
                continue;
            }
            uint64_t cls = *(const uint64_t *)(image->staging + (category - image->base) + 8) & 0x00FFFFFFFFFFFFFF;
            if (cls != 0 && (cls < image->base || cls >= image->base + image->size)) {
                return true;
            }
        }
    }
    return false;
}

static bool make_resident(darwin_image *image, char **error_message);

// A resident image's dependencies stay as long as it does, so they become resident too.
static bool make_dependencies_resident(darwin_image *image, char **error_message) {
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        darwin_dep *dep = &image->deps[index];
        if (dep->kind == DARWIN_DEP_IMAGE && dep->image->tier != DARWIN_IMAGE_RESIDENT &&
            !make_resident(dep->image, error_message)) {
            return false;
        }
    }
    return true;
}

static bool make_resident(darwin_image *image, char **error_message) {
    if (image->tier == DARWIN_IMAGE_RESIDENT) {
        return true;
    }
    if (image->tier == DARWIN_IMAGE_TRANSIENT && image->committed) {
        darwin_log("darwin: %s: a resident image depends on it, but it already belongs to one process\n",
                   image->path);
        return true;
    }
    pthread_mutex_lock(&pool_lock);
    if (image->tier == DARWIN_IMAGE_TRANSIENT) {
        pool_insert_locked(image);
    }
    image->tier = DARWIN_IMAGE_RESIDENT;
    image->lease = image_is_exclusive(image) ? image->domain : nullptr;
    image->users = 1;
    pthread_mutex_unlock(&pool_lock);
    // Its binds to per-process libSystem state now go to the state every process shares.
    return apply_fixups(image, true, error_message) && make_dependencies_resident(image, error_message);
}

// Settles the tiers of the images a load just bound, before they are committed.
static bool settle_tiers(darwin_domain *domain, size_t first, char **error_message) {
    for (size_t index = first; index < domain->image_count; ++index) {
        darwin_image *image = domain->images[index];
        if (!image->committed && image->tier == DARWIN_IMAGE_POOLED && image_extends_other_classes(image)) {
            image->external_categories = true;
            if (!make_resident(image, error_message)) {
                return false;
            }
        }
    }
    for (size_t index = first; index < domain->image_count; ++index) {
        darwin_image *image = domain->images[index];
        if (image->tier == DARWIN_IMAGE_RESIDENT && !make_dependencies_resident(image, error_message)) {
            return false;
        }
    }
    return true;
}

// MARK: - Commit

static void prepare_runtime_sections(darwin_image *image) {
    uint32_t count = 0;
    const struct section_64 *sections = image_sections(image, &count);
    for (uint32_t index = 0; index < count; ++index) {
        const struct section_64 *section = &sections[index];
        uint64_t offset = section->addr - image->vm_base;
        if ((section->flags & SECTION_TYPE) == S_THREAD_LOCAL_VARIABLES) {
            for (uint64_t entry = 0; entry + 24 <= section->size; entry += 24) {
                uint64_t *descriptor = (uint64_t *)(image->staging + offset + entry);
                descriptor[0] = (uint64_t)(uintptr_t)darwin_tlv_get_addr;
                descriptor[1] = image->tlv_key;
            }
        } else if (strncmp(section->sectname, "__objc_imageinfo", 16) == 0 && section->size >= 8) {
            // Clear OptimizedByDyld and DyldCategoriesOptimized; libobjc would otherwise index shared cache tables.
            uint32_t *flags = (uint32_t *)(image->staging + offset + 4);
            *flags &= ~(uint32_t)((1U << 3) | (1U << 0));
        } else if (!image->has_objc && strncmp(section->sectname, "__objc_selrefs", 16) == 0) {
            // libobjc does not see an image that defines nothing for it, so its selectors are uniqued here.
            for (uint64_t entry = 0; entry + 8 <= section->size; entry += 8) {
                uint64_t *reference = (uint64_t *)(image->staging + offset + entry);
                uint64_t name = *reference & 0x00FFFFFFFFFFFFFF;
                if (name >= image->base && name < image->base + image->size) {
                    *reference = (uint64_t)(uintptr_t)sel_registerName((const char *)(image->staging +
                                                                                      (name - image->base)));
                }
            }
        }
    }
    if (image->has_objc && image->header->filetype == MH_EXECUTE) {
        ((struct mach_header_64 *)image->staging)->filetype = MH_BUNDLE;
    }
}

// MARK: - Leases

// Whether a later lease of the image starts from the segment's data as committed: writable segments but those that
// hold only fixups, which leases rebind.
static bool segment_restores(const darwin_segment *segment) {
    return (segment->initprot & VM_PROT_WRITE) != 0 && strncmp(segment->segname, "__DATA_CONST", 16) != 0 &&
           strncmp(segment->segname, "__AUTH_CONST", 16) != 0;
}

typedef struct {
    darwin_image *image;
    darwin_range *ranges;
    uint32_t count;
    uint32_t capacity;
} kept_list;

static void keep_range(kept_list *list, uint64_t address, uint64_t size) {
    darwin_image *image = list->image;
    address &= 0x00FFFFFFFFFFFFFF;
    if (address < image->base || address + size > image->base + image->size || size == 0) {
        return;
    }
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 64 : list->capacity * 2;
        list->ranges = realloc(list->ranges, list->capacity * sizeof(darwin_range));
    }
    list->ranges[list->count++] = (darwin_range){.offset = address - image->base, .size = size};
}

static uint64_t staged_word(darwin_image *image, uint64_t address, uint64_t offset) {
    address &= 0x00FFFFFFFFFFFFFF;
    if (address < image->base || address + offset + 8 > image->base + image->size) {
        return 0;
    }
    return *(const uint64_t *)(image->staging + (address - image->base) + offset);
}

// Keeps a class the runtime registered (realized, given a method cache, linked to its subclasses) and its metaclass:
// objc_class, or for a Swift class its whole metadata around the address point.
static void keep_class(kept_list *list, uint64_t cls) {
    darwin_image *image = list->image;
    keep_range(list, staged_word(image, cls, 0), 40);
    if ((staged_word(image, cls, 32) & 3) == 0) {
        keep_range(list, cls, 40);
        return;
    }
    uint64_t sizes = staged_word(image, cls, 56);
    uint64_t size = sizes & 0xFFFFFFFF, address_point = sizes >> 32;
    keep_range(list, (cls & 0x00FFFFFFFFFFFFFF) - address_point, size);
}

// Saves the data of an image that processes take in turn, before it is placed.
static void capture_pristine(darwin_image *image) {
    if (image->tier == DARWIN_IMAGE_TRANSIENT || !image_is_exclusive(image)) {
        return;
    }
    vm_address_t pristine = 0;
    if (vm_allocate(mach_task_self(), &pristine, image->size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        return;
    }
    image->pristine = (uint8_t *)pristine;
    for (uint32_t index = 0; index < image->segment_count; ++index) {
        const darwin_segment *segment = &image->segments[index];
        if (segment_restores(segment)) {
            uint64_t offset = segment->vmaddr - image->vm_base;
            memcpy(image->pristine + offset, image->staging + offset, segment->vmsize);
        }
    }
    static const char *const runtime_sections[] = {
        "__objc_const",    "__objc_data",     "__objc_selrefs", "__objc_classrefs",
        "__objc_superrefs", "__objc_protorefs", "__objc_ivar",    "__objc_msgrefs",
    };
    kept_list list = {.image = image};
    uint32_t count = 0;
    const struct section_64 *sections = image_sections(image, &count);
    for (uint32_t index = 0; index < count; ++index) {
        const struct section_64 *section = &sections[index];
        uint64_t address = image->base + (section->addr - image->vm_base);
        for (size_t name = 0; name < sizeof(runtime_sections) / sizeof(runtime_sections[0]); ++name) {
            if (strncmp(section->sectname, runtime_sections[name], 16) == 0) {
                keep_range(&list, address, section->size);
            }
        }
        bool classes = strncmp(section->sectname, "__objc_classlist", 16) == 0 ||
                       strncmp(section->sectname, "__objc_nlclslist", 16) == 0;
        bool protocols = strncmp(section->sectname, "__objc_protolist", 16) == 0;
        for (uint64_t entry = 0; (classes || protocols) && entry + 8 <= section->size; entry += 8) {
            uint64_t object = staged_word(image, address, entry);
            if (classes) {
                keep_class(&list, object);
            } else {
                keep_range(&list, object, staged_word(image, object, 64) & 0xFFFFFFFF);
            }
        }
    }
    qsort(list.ranges, list.count, sizeof(darwin_range), range_compare);
    uint32_t merged = 0;
    for (uint32_t index = 0; index < list.count; ++index) {
        darwin_range *last = merged > 0 ? &list.ranges[merged - 1] : nullptr;
        if (last != nullptr && list.ranges[index].offset <= last->offset + last->size) {
            size_t end = list.ranges[index].offset + list.ranges[index].size;
            last->size = end > last->offset + last->size ? end - last->offset : last->size;
        } else {
            list.ranges[merged++] = list.ranges[index];
        }
    }
    image->kept = list.ranges;
    image->kept_count = merged;
}

// Returns a reused image's data to its state as committed, so that the lease runs its initializers on fresh data
// rather than on what the previous process left, which may point into that process's discarded heap.
static void restore_pristine(darwin_image *image) {
    if (image->pristine == nullptr) {
        return;
    }
    for (uint32_t index = 0; index < image->segment_count; ++index) {
        const darwin_segment *segment = &image->segments[index];
        if (!segment_restores(segment)) {
            continue;
        }
        size_t cursor = segment->vmaddr - image->vm_base, end = cursor + segment->vmsize;
        for (uint32_t kept = 0; kept <= image->kept_count && cursor < end; ++kept) {
            size_t gap_end = kept < image->kept_count ? image->kept[kept].offset : end;
            gap_end = gap_end < end ? gap_end : end;
            if (gap_end > cursor) {
                memcpy((uint8_t *)image->base + cursor, image->pristine + cursor, gap_end - cursor);
            }
            if (kept < image->kept_count) {
                size_t kept_end = image->kept[kept].offset + image->kept[kept].size;
                cursor = kept_end > cursor ? kept_end : cursor;
            }
        }
    }
    image->initialized = false;
}

static bool commit_image(darwin_image *image, char **error_message) {
    prepare_runtime_sections(image);
    capture_pristine(image);
    size_t data_start = 0;
    for (uint32_t range = 0; range <= image->code_count; ++range) {
        size_t data_end = range < image->code_count ? image->code[range].offset : image->size;
        if (data_end > data_start &&
            !darwin_exec_place_data(image->base + data_start, image->staging + data_start, data_end - data_start,
                                    error_message)) {
            return false;
        }
        if (range < image->code_count) {
            data_start = image->code[range].offset + image->code[range].size;
        }
    }
    for (uint32_t range = 0; range < image->code_count; ++range) {
        const darwin_range *code = &image->code[range];
        if (!darwin_exec_commit_code(image->base + code->offset, image->staging + code->offset, code->size,
                                     error_message)) {
            return false;
        }
    }
    data_start = 0;
    for (uint32_t range = 0; range <= image->code_count; ++range) {
        size_t data_end = range < image->code_count ? image->code[range].offset : image->size;
        // Only a transient image's data follows the versions of its domain's members; the data of the others
        // outlives the domain.
        if (data_end > data_start && image->tier == DARWIN_IMAGE_TRANSIENT) {
            darwin_domain_add_region(image->domain, image->base + data_start, data_end - data_start);
        }
        if (range < image->code_count) {
            const darwin_range *code = &image->code[range];
            vm_deallocate(mach_task_self(), (vm_address_t)(image->staging + code->offset), code->size);
            data_start = code->offset + code->size;
        }
    }
    image->staging = nullptr;
    pthread_mutex_lock(&pool_lock);
    image->committed = true;
    pool_generation++;
    pthread_cond_broadcast(&pool_cond);
    pthread_mutex_unlock(&pool_lock);
    unwind_add(image);
    committed_add(image);
    darwin_interp_image_added(image);
    return true;
}

static void register_objc(darwin_domain *domain, size_t first) {
    typedef void (*map_images)(unsigned, const char *const[], const struct mach_header *const[]);
    typedef void (*load_image)(const char *, const struct mach_header *);
    static map_images map;
    static load_image load;
    static bool resolved;
    if (!resolved) {
        map = (map_images)dlsym(RTLD_DEFAULT, "_objc_map_images");
        load = (load_image)dlsym(RTLD_DEFAULT, "_objc_load_image");
        resolved = true;
    }
    const char *paths[domain->image_count + 1];
    const struct mach_header *headers[domain->image_count + 1];
    darwin_image *images[domain->image_count + 1];
    unsigned count = 0;
    for (size_t index = first; index < domain->image_count; ++index) {
        darwin_image *image = domain->images[index];
        if (image->has_objc && !image->reused && image->domain == domain && !image->initialized) {
            paths[count] = image->host_path;
            headers[count] = (const struct mach_header *)image->base;
            images[count] = image;
            count++;
        }
    }
    if (count == 0) {
        return;
    }
    if (map == nullptr || load == nullptr) {
        darwin_log("darwin: libobjc lacks _objc_map_images; Objective-C and Swift metadata is not registered\n");
        return;
    }
    map(count, paths, headers);
    for (unsigned index = 0; index < count; ++index) {
        load(paths[index], headers[index]);
        darwin_interp_classes_added(images[index]);
    }
}

// Binds, settles and commits the images that a load added to the domain from `first` on: new images are fixed up and
// committed, reused images return to their data as committed and rebind what refers to the domain.
static bool link_images(darwin_domain *domain, size_t first, char **error_message) {
    for (size_t index = first; index < domain->image_count; ++index) {
        darwin_image *image = domain->images[index];
        if (!image->committed && !apply_fixups(image, false, error_message)) {
            return false;
        }
    }
    for (size_t index = first; index < domain->image_count; ++index) {
        darwin_image *image = domain->images[index];
        if (!image->committed || !image->reused) {
            continue;
        }
        restore_pristine(image);
        if (!apply_fixups(image, true, error_message)) {
            return false;
        }
    }
    if (!settle_tiers(domain, first, error_message)) {
        return false;
    }
    for (size_t index = domain->image_count; index > first; --index) {
        darwin_image *image = domain->images[index - 1];
        if (!image->committed && !commit_image(image, error_message)) {
            return false;
        }
    }
    register_objc(domain, first);
    for (size_t index = first; index < domain->image_count; ++index) {
        if (domain->images[index]->tier == DARWIN_IMAGE_RESIDENT) {
            darwin_context_note_resident_user();
            break;
        }
    }
    darwin_foundation_images_loaded(domain, domain->images + first, domain->image_count - first);
    darwin_dyld_images_added(domain, domain->images + first, domain->image_count - first);
    return true;
}

darwin_image *darwin_load_executable(darwin_domain *domain, const char *path, char **error_message) {
    darwin_image *image = image_open(domain, path, error_message);
    if (image == nullptr) {
        return nullptr;
    }
    if (image->header->filetype != MH_EXECUTE || image->entry_offset == 0) {
        darwin_set_error(error_message, "%s: not an executable with LC_MAIN", path);
        return nullptr;
    }
    domain->main_image = image;
    if (!load_dependencies(image, nullptr, error_message) || !link_images(domain, 0, error_message)) {
        return nullptr;
    }
    return image;
}

// Stand-ins until the dyld API implements the notifications.
__attribute__((weak)) void darwin_dyld_images_added(darwin_domain *domain, darwin_image *const *images, size_t count) {
    (void)domain, (void)images, (void)count;
}

__attribute__((weak)) void darwin_dyld_image_initializing(darwin_domain *domain, darwin_image *image) {
    (void)domain, (void)image;
}

__attribute__((weak)) void darwin_dyld_images_removed(darwin_domain *domain, darwin_image *const *images,
                                                      size_t count) {
    (void)domain, (void)images, (void)count;
}

typedef struct {
    int argc;
    char **argv;
    char **envp;
    char **apple;
} init_arguments;

typedef struct {
    darwin_image **images;
    size_t count;
    size_t capacity;
} image_list;

static void image_list_add(image_list *list, darwin_image *image) {
    for (size_t index = 0; index < list->count; ++index) {
        if (list->images[index] == image) {
            return;
        }
    }
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        list->images = realloc(list->images, list->capacity * sizeof(darwin_image *));
    }
    list->images[list->count++] = image;
}

static void run_own_initializers(darwin_image *image, const init_arguments *arguments) {
    int argc = arguments->argc;
    char **argv = arguments->argv, **envp = arguments->envp, **apple = arguments->apple;
    const void *vars = darwin_libc_program_vars(image->domain);
    uint32_t count = 0;
    const struct section_64 *cached = image_sections(image, &count);
    struct section_64 sections[count == 0 ? 1 : count];
    memcpy(sections, cached, count * sizeof(struct section_64));
    typedef void (*initializer)(int, char **, char **, char **, const void *);
    for (uint32_t index = 0; index < count; ++index) {
        const struct section_64 *section = &sections[index];
        uintptr_t address = image->base + (uintptr_t)(section->addr - image->vm_base);
        switch (section->flags & SECTION_TYPE) {
        case S_MOD_INIT_FUNC_POINTERS:
            for (uint64_t offset = 0; offset + 8 <= section->size; offset += 8) {
                initializer function = darwin_guest_function(*(const void **)(address + offset));
                DARWIN_GUEST_CALL(void (*)(initializer, int, char **, char **, char **, const void *))(function, argc, argv,
                                                                                                    envp, apple, vars);
            }
            break;
        case S_INIT_FUNC_OFFSETS:
            for (uint64_t offset = 0; offset + 4 <= section->size; offset += 4) {
                initializer function =
                    darwin_guest_function((const void *)(image->base + *(const uint32_t *)(address + offset)));
                DARWIN_GUEST_CALL(void (*)(initializer, int, char **, char **, char **, const void *))(function, argc, argv,
                                                                                                    envp, apple, vars);
            }
            break;
        default:
            break;
        }
    }
}

// Runs the initializers of `image` after those of its dependencies, deferring upward links to `upward`.
static void initialize_bottom_up(darwin_image *image, const init_arguments *arguments, image_list *upward) {
    if (image->initialized) {
        return;
    }
    image->initialized = true;
    for (uint32_t index = 0; index < image->dep_count; ++index) {
        darwin_dep *dep = &image->deps[index];
        if (dep->kind != DARWIN_DEP_IMAGE) {
            continue;
        }
        if (dep->upward) {
            image_list_add(upward, dep->image);
        } else {
            initialize_bottom_up(dep->image, arguments, upward);
        }
    }
    darwin_dyld_image_initializing(image->domain, image);
    run_own_initializers(image, arguments);
}

static void initialize(darwin_image *image, const init_arguments *arguments) {
    image_list upward = {0};
    initialize_bottom_up(image, arguments, &upward);
    // Upward links found along the way may add more.
    for (size_t index = 0; index < upward.count; ++index) {
        initialize_bottom_up(upward.images[index], arguments, &upward);
    }
    free(upward.images);
}

bool darwin_run_initializers(darwin_domain *domain, int argc, char **argv, char **envp, char **apple) {
    init_arguments arguments = {.argc = argc, .argv = argv, .envp = envp, .apple = apple};
    // As dyld does, libSystem initializes first, since its initializer sets up the libraries it re-exports, and those
    // count as initialized right after it.
    darwin_image *libsystem = image_loaded(domain, "/usr/lib/libSystem.B.dylib");
    if (libsystem != nullptr && !libsystem->initialized) {
        libsystem->initialized = true;
        run_own_initializers(libsystem, &arguments);
        darwin_dyld_image_initializing(domain, libsystem);
        size_t count = domain->image_count;
        for (size_t index = 0; index < count; ++index) {
            darwin_image *image = domain->images[index];
            if (!image->initialized && image->install_name != nullptr &&
                strncmp(image->install_name, "/usr/lib/system/lib", 19) == 0) {
                image->initialized = true;
                darwin_dyld_image_initializing(domain, image);
                run_own_initializers(image, &arguments);
            }
        }
    }
    initialize(domain->main_image, &arguments);
    return true;
}

darwin_image *darwin_load_library(darwin_domain *domain, const char *path, char **error_message) {
    return darwin_load_library_from(domain, path, nullptr, error_message);
}

static darwin_image *load_library(darwin_domain *domain, const char *path, darwin_image *caller, bool bundle,
                                  char **error_message) {
    size_t first = domain->image_count;
    load_chain caller_chain = {.image = caller};
    const load_chain *chain = caller != nullptr ? &caller_chain : nullptr;
    darwin_image *image = image_loaded(domain, path);
    if (image == nullptr) {
        char found[DARWIN_PATH_MAX];
        const char *file = path;
        if (path[0] == '@') {
            if (find_library(domain, caller != nullptr ? caller : domain->main_image, chain, path, found,
                             sizeof(found)) != LIBRARY_FILE) {
                darwin_set_error(error_message, "%s: image not found", path);
                return nullptr;
            }
            file = found;
        }
        image = image_open_as(domain, file, bundle, error_message);
    }
    if (image == nullptr || domain->image_count == first) {
        return image;
    }
    bool loaded = true;
    for (size_t index = first; index < domain->image_count && loaded; ++index) {
        loaded = load_dependencies(domain->images[index], chain, error_message);
    }
    loaded = loaded && link_images(domain, first, error_message);
    if (!loaded) {
        while (domain->image_count > first) {
            darwin_image_detach(domain, domain->images[--domain->image_count]);
        }
        return nullptr;
    }
    char *empty[] = {nullptr};
    init_arguments arguments = {
        .argc = domain->libc->argc, .argv = domain->libc->argv, .envp = domain->libc->environ, .apple = empty};
    initialize(image, &arguments);
    return image;
}

darwin_image *darwin_load_library_from(darwin_domain *domain, const char *path, darwin_image *caller,
                                       char **error_message) {
    return load_library(domain, path, caller, false, error_message);
}

darwin_image *darwin_load_bundle(darwin_domain *domain, const char *path, char **error_message) {
    return load_library(domain, path, nullptr, true, error_message);
}

bool darwin_image_is_shared(const darwin_image *image) {
    return image->tier == DARWIN_IMAGE_RESIDENT && !image_is_exclusive(image);
}

darwin_image *darwin_image_containing(darwin_domain *domain, uintptr_t address) {
    for (size_t index = 0; index < domain->image_count; ++index) {
        darwin_image *image = domain->images[index];
        if (address >= image->base && address < image->base + image->size) {
            return image;
        }
    }
    return nullptr;
}

void darwin_image_unload(darwin_image *image) {
    if (image->tier != DARWIN_IMAGE_TRANSIENT) {
        pool_remove(image);
    }
    if (image->committed) {
        committed_remove(image);
        unwind_remove(image);
        typedef int (*remove_fde)(uintptr_t);
        static remove_fde remove;
        if (remove == nullptr) {
            remove = (remove_fde)dlsym(RTLD_DEFAULT, "__unw_remove_dynamic_fde");
        }
        if (remove != nullptr) {
            (void)remove(image->base);
        }
    }
    if (image->tlv_key != 0) {
        tlv_key_free(image->tlv_key);
    }
    if (image->base != 0) {
        darwin_exec_release(image->base, image->size, image->code, image->code_count, image->committed);
    }
    if (image->staging != nullptr) {
        vm_deallocate(mach_task_self(), (vm_address_t)image->staging, image->size);
    }
    if (image->pristine != nullptr) {
        vm_deallocate(mach_task_self(), (vm_address_t)image->pristine, image->size);
    }
    free(image->kept);
    image_discard_record(image);
}

// MARK: - Image names

static objc_hook_getImageName previous_image_name_hook;

// Host code (NSBundle bundleForClass:, CFBundle) asks libobjc where a class lives in host terms.
static BOOL image_name_hook(Class cls, const char **name) {
    darwin_image *image = darwin_image_find_global((uintptr_t)cls);
    if (image != nullptr) {
        *name = image->host_path;
        return YES;
    }
    return previous_image_name_hook(cls, name);
}

// Guests ask in guest terms.
static const char *guest_class_getImageName(Class cls) {
    darwin_image *image = cls == Nil ? nullptr : darwin_image_find_global((uintptr_t)cls);
    if (image != nullptr) {
        darwin_domain *domain = darwin_domain_current();
        darwin_image *own = domain != nullptr ? image_loaded(domain, image->path) : nullptr;
        return own != nullptr ? own->path : image->path;
    }
    return class_getImageName(cls);
}
DARWIN_OVERRIDE("/usr/lib/libobjc.A.dylib", "_class_getImageName", guest_class_getImageName)

static const char **guest_objc_copyClassNamesForImage(const char *path, unsigned int *count) {
    darwin_domain *domain = darwin_domain_current();
    darwin_image *image = domain != nullptr ? image_loaded(domain, path) : nullptr;
    return objc_copyClassNamesForImage(image != nullptr ? image->host_path : path, count);
}
DARWIN_OVERRIDE("/usr/lib/libobjc.A.dylib", "_objc_copyClassNamesForImage", guest_objc_copyClassNamesForImage)

void darwin_loader_global_init(void) {
    typedef int (*add_finder)(int (*)(uintptr_t, unwind_sections *));
    add_finder add = (add_finder)dlsym(RTLD_DEFAULT, "__unw_add_find_dynamic_unwind_sections");
    if (add != nullptr) {
        (void)add(unwind_find);
    }
    objc_setHook_getImageName(image_name_hook, &previous_image_name_hook);
}
