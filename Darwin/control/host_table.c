#include "control/host_table.h"

#include "shared/files.h"
#include "shared/host_calls.h"
#include "shared/log.h"

#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>
#include <uuid/uuid.h>

extern const void *_dyld_get_shared_cache_range(size_t *size);

// MARK: - Formats of dyld

// From dyld_cache_format.h
typedef struct {
    uint8_t unused1[16];
    // The fields of the header that a cache has end here.
    uint32_t header_size;
    uint8_t unused2[68];
    uint8_t uuid[16];
    uint64_t type;
    uint8_t unused3[40];
    uint64_t patch_info;
    uint8_t unused4[64];
    uint64_t base;
    uint8_t unused5[80];
    uint32_t mappings_offset;
    uint32_t mappings_count;
    uint8_t unused6[72];
    uint32_t files_offset;
    uint32_t files_count;
    uint8_t unused7[48];
    uint32_t images_offset;
    uint32_t images_count;
    uint32_t subtype;
} cache_header;

static_assert(offsetof(cache_header, type) == 104);
static_assert(offsetof(cache_header, patch_info) == 152);
static_assert(offsetof(cache_header, base) == 224);
static_assert(offsetof(cache_header, mappings_offset) == 312);
static_assert(offsetof(cache_header, files_offset) == 392);
static_assert(offsetof(cache_header, images_offset) == 448);

enum : uint64_t {
    CACHE_DEVELOPMENT = 0,
    // One of the others, which `subtype` tells.
    CACHE_UNIVERSAL = 2,
};

typedef struct {
    uint64_t address;
    uint64_t size;
    uint64_t file_offset;
    uint64_t slide_info_offset;
    uint64_t slide_info_size;
    uint64_t flags;
    uint32_t maximum_protection;
    uint32_t protection;
} cache_mapping;

static_assert(sizeof(cache_mapping) == 56);

// dyld calls it __AUTH_CONST_GOT, and only maps it for a development cache.
enum : uint64_t { MAPPING_AUTH_GOT = 1 << 7 };

// Each of these files has a header with mappings of its own.
typedef struct {
    uint8_t uuid[16];
    // From the start of the cache.
    uint64_t offset;
    char suffix[32];
} cache_file;

static_assert(sizeof(cache_file) == 56);

typedef struct {
    uint64_t address;
    uint64_t modified;
    uint64_t inode;
    uint32_t path;
    uint32_t padding;
} cache_image;

typedef struct {
    uint64_t address;
    uint64_t count;
} patch_array;

// From CachePatching.h
typedef struct {
    uint32_t version;
    uint32_t location_version;
    patch_array images;
    patch_array exports;
    patch_array clients;
    patch_array client_exports;
    patch_array locations;
    patch_array names;
    // From version 3 on, for the tables that several libraries share.
    patch_array got_clients;
    patch_array got_exports;
    patch_array got_locations;
} patch_info;

enum : uint32_t {
    PATCH_VERSION_MIN = 2,
    PATCH_VERSION_GOT = 3,
    PATCH_VERSION_AUTH_GOT = 4,
    PATCH_VERSION_MAX = 4,
};

typedef struct {
    uint32_t first_client;
    uint32_t client_count;
    uint32_t first_export;
    uint32_t export_count;
} patch_image;

typedef struct {
    // From the start of the image that exports it.
    uint32_t offset;
    uint32_t name;
} patch_export;

typedef struct {
    uint32_t image;
    uint32_t first_export;
    uint32_t export_count;
} patch_client;

typedef struct {
    uint32_t first_export;
    uint32_t export_count;
} patch_got_client;

typedef struct {
    uint32_t export;
    uint32_t first_location;
    uint32_t location_count;
} patch_client_export;

typedef struct {
    // From the start of the client.
    uint32_t offset;
    uint32_t pointer;
} patch_location;

typedef struct {
    // From the start of the cache.
    uint64_t offset;
    uint32_t pointer;
    // From version 4 on.
    uint32_t in_auth_got : 1;
    uint32_t unused : 31;
} patch_got_location;

static_assert(sizeof(patch_got_location) == 16);

// MARK: - Reading

typedef struct {
    // 0 for the slots that several libraries share, or else one more than the index of the image.
    uint32_t owner;
    uint32_t page;
    darwin_host_slot slot;
} location;

typedef struct {
    uint32_t offset;
    uint16_t function;
} target;

typedef struct {
    const uint8_t *cache;
    const cache_header *header;
    const cache_image *images;
    const patch_info *patches;
    bool auth_got_mapped;
    uint32_t image_count;
    // The images of the cache in the order of the table, and where each of them is in it.
    uint32_t *order;
    uint32_t *position;
    uint64_t functions[DARWIN_HOST_FUNCTIONS];
    location *locations;
    size_t location_count;
    size_t location_capacity;
} builder;

static const void *at(const builder *b, uint64_t address) {
    return b->cache + (address - b->header->base);
}

static const char *image_path(const builder *b, uint32_t image) {
    return (const char *)b->cache + b->images[image].path;
}

static uint64_t read_uleb(const uint8_t **cursor) {
    uint64_t value = 0;
    uint8_t byte;
    unsigned shift = 0;
    do {
        byte = *(*cursor)++;
        value |= (uint64_t)(byte & 0x7f) << shift;
        shift += 7;
    } while ((byte & 0x80) != 0);
    return value;
}

static const uint8_t *exports_trie(const builder *b, uint32_t image) {
    const struct mach_header_64 *header = at(b, b->images[image].address);
    const struct load_command *command = (const void *)(header + 1);
    const struct segment_command_64 *linkedit = nullptr;
    uint32_t offset = 0;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const void *)command;
            linkedit = strcmp(segment->segname, SEG_LINKEDIT) == 0 ? segment : linkedit;
        } else if (command->cmd == LC_DYLD_EXPORTS_TRIE) {
            offset = ((const struct linkedit_data_command *)command)->dataoff;
        } else if (command->cmd == LC_DYLD_INFO || command->cmd == LC_DYLD_INFO_ONLY) {
            offset = ((const struct dyld_info_command *)command)->export_off;
        }
        command = (const void *)((const uint8_t *)command + command->cmdsize);
    }
    return offset == 0 || linkedit == nullptr ? nullptr : at(b, linkedit->vmaddr + offset - linkedit->fileoff);
}

static bool find_export(const uint8_t *trie, const char *name, uint64_t *offset) {
    for (const uint8_t *cursor = trie;;) {
        const uint64_t size = read_uleb(&cursor);
        if (*name == '\0') {
            if (size == 0 || (read_uleb(&cursor) & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
                return false;
            }
            *offset = read_uleb(&cursor);
            return true;
        }
        cursor += size;
        uint64_t next = 0;
        for (uint8_t children = *cursor++; children > 0 && next == 0; --children) {
            const char *label = (const char *)cursor;
            const size_t length = strlen(label);
            cursor += length + 1;
            const uint64_t child = read_uleb(&cursor);
            if (strncmp(name, label, length) == 0) {
                name += length;
                next = child;
            }
        }
        if (next == 0) {
            return false;
        }
        cursor = trie + next;
    }
}

static int compare_target(const void *left, const void *right) {
    const target *a = left, *b = right;
    return a->offset != b->offset ? (a->offset < b->offset ? -1 : 1) : a->function - b->function;
}

// Finds what `image` exports of the functions that no other image has.
static size_t find_targets(builder *b, uint32_t image, target targets[DARWIN_HOST_FUNCTIONS]) {
    const uint8_t *trie = exports_trie(b, image);
    if (trie == nullptr) {
        return 0;
    }
    size_t found = 0;
    for (uint16_t function = 0; function < DARWIN_HOST_FUNCTIONS; ++function) {
        char name[128] = "_";
        snprintf(name + 1, sizeof(name) - 1, darwin_host_call_variants[function % DARWIN_HOST_CALL_VARIANTS],
                 darwin_host_call_names[function / DARWIN_HOST_CALL_VARIANTS]);
        uint64_t offset;
        if (b->functions[function] == 0 && find_export(trie, name, &offset)) {
            b->functions[function] = b->images[image].address - b->header->base + offset;
            targets[found++] = (target){.offset = (uint32_t)offset, .function = function};
        }
    }
    qsort(targets, found, sizeof(*targets), compare_target);
    size_t count = 0;
    for (size_t i = 0; i < found; ++i) {
        if (count == 0 || targets[count - 1].offset != targets[i].offset) {
            targets[count++] = targets[i];
        }
    }
    return count;
}

static const target *find_target(const target *targets, size_t count, uint32_t offset) {
    size_t low = 0, high = count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (targets[middle].offset < offset) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low < count && targets[low].offset == offset ? &targets[low] : nullptr;
}

// Whether the slot has nothing but the address of the function, which is signed as code if at all.
static bool read_pointer(uint32_t version, uint32_t pointer, darwin_host_slot *slot) {
    bool data_key;
    uint32_t extra;
    if (version >= 4) {
        slot->authenticated = (pointer & 1) != 0;
        slot->address_diversity = slot->authenticated && (pointer >> 14 & 1) != 0;
        data_key = slot->authenticated && (pointer >> 15 & 1) != 0;
        // Bit 8 is for weak imports.
        extra = (pointer >> 1 & 0x7f) | (slot->authenticated ? pointer >> 9 & 0x1f : pointer >> 9);
    } else {
        slot->authenticated = (pointer >> 12 & 1) != 0;
        slot->address_diversity = slot->authenticated && (pointer >> 13 & 1) != 0;
        data_key = slot->authenticated && (pointer >> 14 & 3) != 0;
        extra = pointer & 0xfff;
    }
    slot->discriminator = slot->authenticated ? (uint16_t)(pointer >> 16) : 0;
    return !data_key && extra == 0;
}

static bool maps_auth_got(const cache_header *header) {
    return header->type == CACHE_DEVELOPMENT ||
           (header->type == CACHE_UNIVERSAL && header->subtype == CACHE_DEVELOPMENT);
}

static bool is_mapped(const builder *b, uint64_t offset) {
    if (b->auth_got_mapped) {
        return true;
    }
    const cache_file *files = (const void *)(b->cache + b->header->files_offset);
    for (uint32_t i = 0; i <= b->header->files_count; ++i) {
        const uint8_t *file = i == 0 ? b->cache : b->cache + files[i - 1].offset;
        const cache_header *header = (const void *)file;
        const cache_mapping *mappings = (const void *)(file + header->mappings_offset);
        for (uint32_t j = 0; j < header->mappings_count; ++j) {
            if ((mappings[j].flags & MAPPING_AUTH_GOT) != 0 &&
                offset - (mappings[j].address - b->header->base) < mappings[j].size) {
                return false;
            }
        }
    }
    return true;
}

static int add_location(builder *b, uint32_t owner, uint64_t offset, uint32_t pointer, uint16_t function) {
    location added = {
        .owner = owner,
        .page = (uint32_t)(offset / DARWIN_PAGE_SIZE),
        .slot = {.offset = (uint16_t)(offset % DARWIN_PAGE_SIZE / sizeof(uintptr_t)), .function = function},
    };
    if (!is_mapped(b, offset) || !read_pointer(b->patches->version, pointer, &added.slot)) {
        return 0;
    }
    if (b->location_count == b->location_capacity) {
        size_t capacity = MAX(b->location_capacity * 2, (size_t)1024);
        location *grown = realloc(b->locations, capacity * sizeof(*grown));
        if (grown == nullptr) {
            return ENOMEM;
        }
        b->locations = grown;
        b->location_capacity = capacity;
    }
    b->locations[b->location_count++] = added;
    return 0;
}

static int add_locations(builder *b, uint32_t image) {
    target targets[DARWIN_HOST_FUNCTIONS];
    const size_t count = find_targets(b, image, targets);
    if (count == 0) {
        return 0;
    }
    const patch_info *patches = b->patches;
    const patch_export *exports = at(b, patches->exports.address);
    const patch_image *exporter = (const patch_image *)at(b, patches->images.address) + image;
    const patch_client *clients = (const patch_client *)at(b, patches->clients.address) + exporter->first_client;
    for (uint32_t i = 0; i < exporter->client_count; ++i) {
        const uint64_t start = b->images[clients[i].image].address - b->header->base;
        const patch_client_export *uses =
            (const patch_client_export *)at(b, patches->client_exports.address) + clients[i].first_export;
        for (uint32_t j = 0; j < clients[i].export_count; ++j) {
            const target *used = find_target(targets, count, exports[uses[j].export].offset);
            const patch_location *locations =
                (const patch_location *)at(b, patches->locations.address) + uses[j].first_location;
            for (uint32_t k = 0; used != nullptr && k < uses[j].location_count; ++k) {
                int error = add_location(b, b->position[clients[i].image] + 1, start + locations[k].offset,
                                         locations[k].pointer, used->function);
                if (error != 0) {
                    return error;
                }
            }
        }
    }
    if (patches->version < PATCH_VERSION_GOT) {
        return 0;
    }
    const patch_got_client *client = (const patch_got_client *)at(b, patches->got_clients.address) + image;
    const patch_client_export *uses =
        (const patch_client_export *)at(b, patches->got_exports.address) + client->first_export;
    for (uint32_t i = 0; i < client->export_count; ++i) {
        const target *used = find_target(targets, count, exports[uses[i].export].offset);
        const patch_got_location *locations =
            (const patch_got_location *)at(b, patches->got_locations.address) + uses[i].first_location;
        for (uint32_t j = 0; used != nullptr && j < uses[i].location_count; ++j) {
            if (patches->version >= PATCH_VERSION_AUTH_GOT && locations[j].in_auth_got && !b->auth_got_mapped) {
                continue;
            }
            int error = add_location(b, 0, locations[j].offset, locations[j].pointer, used->function);
            if (error != 0) {
                return error;
            }
        }
    }
    return 0;
}

// MARK: - Writing

static int compare_location(const void *left, const void *right) {
    const location *a = left, *b = right;
    return a->owner != b->owner ? (a->owner < b->owner ? -1 : 1)
           : a->page != b->page ? (a->page < b->page ? -1 : 1)
                                : a->slot.offset - b->slot.offset;
}

static bool is_dependency(uint32_t command) {
    switch (command) {
    case LC_LOAD_DYLIB:
    case LC_LOAD_WEAK_DYLIB:
    case LC_REEXPORT_DYLIB:
    case LC_LOAD_UPWARD_DYLIB:
    case LC_LAZY_LOAD_DYLIB:
        return true;
    default:
        return false;
    }
}

// Adds those of the image to `dependencies`, or only counts them.
static uint32_t find_dependencies(const builder *b, uint32_t image, const darwin_host_table *table,
                                  uint16_t *dependencies) {
    const struct mach_header_64 *header = at(b, b->images[image].address);
    const struct load_command *command = (const void *)(header + 1);
    uint32_t count = 0;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (is_dependency(command->cmd)) {
            const struct dylib_command *library = (const void *)command;
            int found = dependencies == nullptr
                            ? 0
                            : darwin_host_table_find(table, (const char *)command + library->dylib.name.offset);
            if (dependencies != nullptr && found >= 0) {
                dependencies[count] = (uint16_t)found;
            }
            count += found >= 0;
        }
        command = (const void *)((const uint8_t *)command + command->cmdsize);
    }
    return count;
}

static int write_table(builder *b, darwin_host_table **out, size_t *size) {
    qsort(b->locations, b->location_count, sizeof(*b->locations), compare_location);
    uint32_t pages = 0, dependencies = 0;
    for (size_t i = 0; i < b->location_count; ++i) {
        const location *item = &b->locations[i];
        pages += i == 0 || item[-1].owner != item->owner || item[-1].page != item->page;
    }
    for (uint32_t i = 0; i < b->image_count; ++i) {
        dependencies += find_dependencies(b, i, nullptr, nullptr);
    }
    darwin_host_table *table = calloc(
        1, sizeof(*table) + (b->image_count + 1) * sizeof(darwin_host_image) + (pages + 1) * sizeof(darwin_host_page) +
               b->location_count * sizeof(darwin_host_slot) + dependencies * sizeof(uint16_t));
    if (table == nullptr) {
        return ENOMEM;
    }
    memcpy(table->functions, b->functions, sizeof(table->functions));
    table->image_count = b->image_count;
    table->page_count = pages;
    table->slot_count = (uint32_t)b->location_count;
    darwin_host_image *images = (darwin_host_image *)darwin_host_table_images(table);
    darwin_host_page *page = (darwin_host_page *)darwin_host_table_pages(table);
    darwin_host_slot *slots = (darwin_host_slot *)darwin_host_table_slots(table);
    uint16_t *dependency = (uint16_t *)darwin_host_table_dependencies(table);
    for (uint32_t i = 0; i < b->image_count; ++i) {
        images[i].path = b->images[b->order[i]].path;
    }
    uint32_t page_index = 0, owner = 0;
    for (size_t i = 0; i < b->location_count; ++i) {
        const location *item = &b->locations[i];
        while (owner < item->owner) {
            images[owner++].first_page = page_index;
        }
        if (i == 0 || item[-1].owner != item->owner || item[-1].page != item->page) {
            page[page_index++] = (darwin_host_page){.number = item->page, .first_slot = (uint32_t)i};
        }
        slots[i] = item->slot;
    }
    while (owner <= b->image_count) {
        images[owner++].first_page = page_index;
    }
    page[page_index].first_slot = table->slot_count;
    for (uint32_t i = 0; i < b->image_count; ++i) {
        images[i].first_dependency = table->dependency_count;
        table->dependency_count += find_dependencies(b, b->order[i], table, dependency + table->dependency_count);
    }
    images[b->image_count].first_dependency = table->dependency_count;
    *out = table;
    *size = (size_t)((const uint8_t *)(dependency + table->dependency_count) - (const uint8_t *)table);
    return 0;
}

static int build(builder *b, darwin_host_table **table, size_t *size) {
    if (b->header->patch_info == 0) {
        return ENOTSUP;
    }
    b->patches = at(b, b->header->patch_info);
    if (b->patches->version < PATCH_VERSION_MIN || b->patches->version > PATCH_VERSION_MAX) {
        return ENOTSUP;
    }
    // Older caches have no such mapping.
    b->auth_got_mapped = b->header->header_size <= offsetof(cache_header, subtype) || maps_auth_got(b->header);
    b->images = (const void *)(b->cache + b->header->images_offset);
    b->image_count = (uint32_t)b->patches->images.count;
    b->order = malloc(b->image_count * sizeof(*b->order));
    b->position = malloc(b->image_count * sizeof(*b->position));
    if (b->order == nullptr || b->position == nullptr) {
        return ENOMEM;
    }
    for (uint32_t i = 0; i < b->image_count; ++i) {
        b->order[i] = i;
    }
    qsort_b(b->order, b->image_count, sizeof(*b->order), ^(const void *left, const void *right) {
        return strcmp(image_path(b, *(const uint32_t *)left), image_path(b, *(const uint32_t *)right));
    });
    for (uint32_t i = 0; i < b->image_count; ++i) {
        b->position[b->order[i]] = i;
    }
    static const char directory[] = "/usr/lib/system/";
    for (uint32_t i = 0; i < b->image_count; ++i) {
        if (strncmp(image_path(b, i), directory, sizeof(directory) - 1) == 0) {
            int error = add_locations(b, i);
            if (error != 0) {
                return error;
            }
        }
    }
    return write_table(b, table, size);
}

// MARK: - Storage

static void remove_files(int directory) {
    int fd = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *files = fd < 0 ? nullptr : fdopendir(fd);
    if (files == nullptr) {
        return;
    }
    const struct dirent *file;
    while ((file = readdir(files)) != nullptr) {
        if (file->d_name[0] != '.') {
            unlinkat(directory, file->d_name, 0);
        }
    }
    closedir(files);
}

static int store(int directory, const char *name, const darwin_host_table *table, size_t size) {
    static const char temporary[] = ".new";
    int fd = openat(directory, temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return errno;
    }
    int error = darwin_write_all(fd, table, size);
    close(fd);
    return error != 0 ? error : renameat(directory, temporary, directory, name) == 0 ? 0 : errno;
}

int darwin_host_table_prepare(const char *cache_path, const char *run_path, char **error_message) {
    size_t cache_size;
    const uint8_t *cache = _dyld_get_shared_cache_range(&cache_size);
    builder b = {.cache = cache, .header = (const void *)cache};
    uuid_string_t uuid;
    uuid_unparse(b.header->uuid, uuid);
    char directory_path[PATH_MAX], name[64], path[PATH_MAX], target_path[PATH_MAX];
    snprintf(directory_path, sizeof(directory_path), "%s/swipterm-%s", cache_path, DARWIN_HOST_TABLE_NAME);
    snprintf(name, sizeof(name), "%s-%s", uuid, HOST_TABLE_VERSION);
    snprintf(path, sizeof(path), "%s/%s", directory_path, name);
    snprintf(target_path, sizeof(target_path), "%s/%s", run_path, DARWIN_HOST_TABLE_NAME);
    int error = mkpath_np(directory_path, 0700);
    if (error != 0 && error != EEXIST) {
        return darwin_error(error_message, "create", directory_path, error);
    }
    int directory = open(directory_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_EXLOCK);
    if (directory < 0) {
        return darwin_error(error_message, "lock", directory_path, errno);
    }
    error = 0;
    if (faccessat(directory, name, R_OK, 0) != 0) {
        darwin_host_table *table = nullptr;
        size_t size;
        error =
            darwin_error(error_message, "read", "the patch table of the dyld shared cache", build(&b, &table, &size));
        if (error == 0) {
            remove_files(directory);
            error = darwin_error(error_message, "write", path, store(directory, name, table, size));
        }
        free(table);
        free(b.order);
        free(b.position);
        free(b.locations);
    }
    if (error == 0 && copyfile(path, target_path, nullptr, COPYFILE_CLONE) != 0) {
        error = darwin_error(error_message, "copy", path, errno);
    }
    close(directory);
    return error;
}
