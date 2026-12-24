#include "signer/macho.h"

#include "shared/code_signature.h"
#include "shared/log.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/loader.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    HASH_SIZE = CC_SHA256_DIGEST_LENGTH,
    PAGE_SHIFT_4K = 12,
    PAGE_SIZE_4K = 1 << PAGE_SHIFT_4K,
    READ_SIZE = 256 * PAGE_SIZE_4K,
    SIGNATURE_ALIGNMENT = 16,
    CD_VERSION_EXEC_SEGMENT = 0x20400,
    CD_HASH_SHA256 = 2,
};

// struct __CodeDirectory, up to the fields of version 0x20400.
typedef struct {
    uint32_t magic;
    uint32_t length;
    uint32_t version;
    uint32_t flags;
    uint32_t hash_offset;
    uint32_t identifier_offset;
    uint32_t special_slots;
    uint32_t code_slots;
    uint32_t code_limit;
    uint8_t hash_size;
    uint8_t hash_type;
    uint8_t platform;
    uint8_t page_shift;
    uint32_t spare2;
    uint32_t scatter_offset;
    uint32_t team_offset;
    uint32_t spare3;
    uint64_t code_limit_64;
    uint64_t exec_segment_base;
    uint64_t exec_segment_limit;
    uint64_t exec_segment_flags;
} code_directory;

static_assert(sizeof(code_directory) == 88);

typedef struct {
    uint32_t magic;
    uint32_t length;
    uint32_t count;

    struct {
        uint32_t type;
        uint32_t offset;
    } slots[2];
} super_blob;

typedef struct {
    uint32_t magic;
    uint32_t length;
} blob_header;

typedef struct {
    // The Mach-O header with its load commands, and space for one more linkedit_data_command.
    struct mach_header_64 *header;
    struct segment_command_64 *text;
    struct segment_command_64 *linkedit;
    struct linkedit_data_command *signature;
    const struct section_64 *info_plist;
    uint64_t commands_limit;
    uint64_t data_end;
    uint64_t file_size;
} macho_file;

static size_t commands_size(const macho_file *file) {
    return sizeof(*file->header) + file->header->sizeofcmds;
}

static int read_exactly(int fd, void *bytes, size_t size, off_t offset) {
    while (size != 0) {
        ssize_t count = pread(fd, bytes, size, offset);
        if (count <= 0) {
            if (count < 0 && errno == EINTR) {
                continue;
            }
            return count < 0 ? errno : ENOEXEC;
        }
        bytes = (uint8_t *)bytes + count;
        size -= (size_t)count;
        offset += count;
    }
    return 0;
}

static int write_exactly(int fd, const void *bytes, size_t size, off_t offset) {
    while (size != 0) {
        ssize_t count = pwrite(fd, bytes, size, offset);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        bytes = (const uint8_t *)bytes + count;
        size -= (size_t)count;
        offset += count;
    }
    return 0;
}

int darwin_hash_range(int fd, off_t offset, size_t size, uint8_t digest[CC_SHA256_DIGEST_LENGTH]) {
    uint8_t *buffer = malloc(READ_SIZE);
    if (buffer == nullptr) {
        return ENOMEM;
    }
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    int error = 0;
    while (size != 0 && error == 0) {
        size_t count = MIN(size, READ_SIZE);
        error = read_exactly(fd, buffer, count, offset);
        if (error == 0) {
            CC_SHA256_Update(&context, buffer, (CC_LONG)count);
            offset += (off_t)count;
            size -= count;
        }
    }
    CC_SHA256_Final(digest, &context);
    free(buffer);
    return error;
}

int darwin_hash_slice(int fd, off_t offset, size_t size, uint8_t digest[CC_SHA256_DIGEST_LENGTH],
                      uint8_t **page_hashes_out, size_t *page_count_out, uint8_t **buffer_out, size_t buffer_limit) {
    *page_hashes_out = nullptr;
    *page_count_out = 0;
    if (buffer_out != nullptr) {
        *buffer_out = nullptr;
    }
    size_t page_count = howmany(size, PAGE_SIZE_4K);
    uint8_t *page_hashes = page_count == 0 ? nullptr : malloc(page_count * HASH_SIZE);
    if (page_count != 0 && page_hashes == nullptr) {
        return ENOMEM;
    }
    if (buffer_out != nullptr && size > 0 && size <= buffer_limit) {
        uint8_t *buffer = malloc(size);
        if (buffer == nullptr) {
            free(page_hashes);
            return ENOMEM;
        }
        int error = read_exactly(fd, buffer, size, offset);
        if (error != 0) {
            free(buffer);
            free(page_hashes);
            return error;
        }
        CC_SHA256(buffer, (CC_LONG)size, digest);
        for (size_t i = 0; i < page_count; ++i) {
            size_t pos = i * PAGE_SIZE_4K;
            CC_SHA256(buffer + pos, (CC_LONG)MIN(size - pos, PAGE_SIZE_4K), page_hashes + i * HASH_SIZE);
        }
        *page_hashes_out = page_hashes;
        *page_count_out = page_count;
        *buffer_out = buffer;
        return 0;
    }
    uint8_t *chunk = size == 0 ? nullptr : malloc(MIN(size, READ_SIZE));
    if (size != 0 && chunk == nullptr) {
        free(page_hashes);
        return ENOMEM;
    }
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    int error = 0;
    uint8_t *hash_cursor = page_hashes;
    for (size_t done = 0; done < size && error == 0;) {
        size_t count = MIN(size - done, READ_SIZE);
        error = read_exactly(fd, chunk, count, offset + (off_t)done);
        if (error == 0) {
            CC_SHA256_Update(&context, chunk, (CC_LONG)count);
            for (size_t page = 0; page < count; page += PAGE_SIZE_4K) {
                CC_SHA256(chunk + page, (CC_LONG)MIN(count - page, PAGE_SIZE_4K), hash_cursor);
                hash_cursor += HASH_SIZE;
            }
            done += count;
        }
    }
    CC_SHA256_Final(digest, &context);
    free(chunk);
    if (error != 0) {
        free(page_hashes);
        return error;
    }
    *page_hashes_out = page_hashes;
    *page_count_out = page_count;
    return 0;
}

static int hash_page_range(int fd, size_t start_page, size_t end_page, size_t code_limit, uint8_t *hashes) {
    size_t start_offset = start_page * PAGE_SIZE_4K;
    size_t end_offset = MIN(end_page * PAGE_SIZE_4K, code_limit);
    if (start_offset >= end_offset) {
        return 0;
    }
    size_t remaining = end_offset - start_offset;
    uint8_t page_buffer[PAGE_SIZE_4K];
    size_t chunk_cap = MIN(remaining, READ_SIZE);
    uint8_t *buffer = remaining <= PAGE_SIZE_4K ? page_buffer : malloc(chunk_cap);
    if (buffer == nullptr) {
        return ENOMEM;
    }
    int error = 0;
    for (size_t offset = start_offset; offset < end_offset && error == 0; offset += chunk_cap) {
        size_t count = MIN(end_offset - offset, chunk_cap);
        error = read_exactly(fd, buffer, count, (off_t)offset);
        for (size_t page = 0; page < count && error == 0; page += PAGE_SIZE_4K) {
            CC_SHA256(buffer + page, (CC_LONG)MIN(count - page, PAGE_SIZE_4K), hashes);
            hashes += HASH_SIZE;
        }
    }
    if (buffer != page_buffer) {
        free(buffer);
    }
    return error;
}

// MARK: - Load commands

static bool scan_segment(macho_file *file, struct segment_command_64 *segment) {
    if (segment->cmdsize < sizeof(*segment) ||
        segment->nsects > (segment->cmdsize - sizeof(*segment)) / sizeof(struct section_64) ||
        segment->fileoff > file->file_size || segment->filesize > file->file_size - segment->fileoff) {
        return false;
    }
    if (strncmp(segment->segname, SEG_LINKEDIT, sizeof(segment->segname)) == 0) {
        file->linkedit = segment;
    } else {
        file->data_end = MAX(file->data_end, segment->fileoff + segment->filesize);
    }
    if (strncmp(segment->segname, SEG_TEXT, sizeof(segment->segname)) == 0) {
        file->text = segment;
    }
    if (segment->fileoff != 0) {
        file->commands_limit = MIN(file->commands_limit, segment->fileoff);
    }
    const struct section_64 *sections = (const void *)(segment + 1);
    for (uint32_t i = 0; i < segment->nsects; ++i) {
        const struct section_64 *section = &sections[i];
        if (section->offset != 0 && section->size != 0) {
            file->commands_limit = MIN(file->commands_limit, section->offset);
        }
        if (strncmp(section->sectname, "__info_plist", sizeof(section->sectname)) == 0) {
            if (section->offset > file->file_size || section->size > file->file_size - section->offset) {
                return false;
            }
            file->info_plist = section;
        }
    }
    return true;
}

static int read_macho(int fd, macho_file *file) {
    struct stat status;
    if (fstat(fd, &status) != 0) {
        return errno;
    }
    *file = (macho_file){.commands_limit = UINT64_MAX, .file_size = (uint64_t)status.st_size};
    struct mach_header_64 header;
    int error = read_exactly(fd, &header, sizeof(header), 0);
    if (error != 0) {
        return error;
    }
    if (header.magic != MH_MAGIC_64 || header.cputype != CPU_TYPE_ARM64 ||
        header.sizeofcmds > file->file_size - sizeof(header)) {
        return ENOEXEC;
    }
    file->header = calloc(1, sizeof(header) + header.sizeofcmds + sizeof(*file->signature));
    error = read_exactly(fd, file->header, sizeof(header) + header.sizeofcmds, 0);
    uint8_t *cursor = (uint8_t *)(file->header + 1), *end = cursor + header.sizeofcmds;
    for (uint32_t i = 0; i < header.ncmds && error == 0; ++i) {
        struct load_command *command = (void *)cursor;
        if ((size_t)(end - cursor) < sizeof(*command) || command->cmdsize < sizeof(*command) ||
            command->cmdsize > (size_t)(end - cursor) ||
            (command->cmd == LC_SEGMENT_64 && !scan_segment(file, (void *)command))) {
            error = ENOEXEC;
        } else if (command->cmd == LC_CODE_SIGNATURE && command->cmdsize >= sizeof(*file->signature)) {
            file->signature = (void *)command;
        }
        cursor += command->cmdsize;
    }
    return error;
}

// Reserves the signature in the load commands and returns its offset as `code_limit`.
static int prepare_commands(macho_file *file, size_t (^signature_size)(size_t code_limit), uint32_t *code_limit) {
    if (file->text == nullptr || file->linkedit == nullptr) {
        return ENOEXEC;
    }
    uint64_t end = file->file_size;
    if (file->signature != nullptr) {
        end = file->signature->dataoff;
    } else {
        if (commands_size(file) + sizeof(*file->signature) > file->commands_limit) {
            return ENOSPC;
        }
        file->signature = (void *)((uint8_t *)file->header + commands_size(file));
        *file->signature = (struct linkedit_data_command){.cmd = LC_CODE_SIGNATURE, .cmdsize = 16};
        ++file->header->ncmds;
        file->header->sizeofcmds += sizeof(*file->signature);
    }
    if (end > file->file_size || end < file->data_end || end < file->linkedit->fileoff ||
        (file->info_plist != nullptr && end < file->info_plist->offset + file->info_plist->size)) {
        return ENOEXEC;
    }
    uint64_t limit = roundup(end, SIGNATURE_ALIGNMENT);
    size_t size = signature_size(limit);
    if (limit + size > UINT32_MAX) {
        return EFBIG;
    }
    file->signature->dataoff = (uint32_t)limit;
    file->signature->datasize = (uint32_t)size;
    file->linkedit->filesize = limit + size - file->linkedit->fileoff;
    file->linkedit->vmsize = DARWIN_PAGE_ROUND(file->linkedit->filesize);
    if (file->header->filetype == MH_EXECUTE) {
        file->header->filetype = MH_BUNDLE;
    }
    file->file_size = end;
    *code_limit = (uint32_t)limit;
    return 0;
}

// MARK: - Signature

static size_t directory_size(const macho_file *file, size_t code_limit, const char *identifier, const char *team) {
    size_t slots = howmany(code_limit, PAGE_SIZE_4K) + (file->info_plist != nullptr);
    return sizeof(code_directory) + strlen(identifier) + 1 + strlen(team) + 1 + slots * HASH_SIZE;
}

static int fill_directory(int fd, const macho_file *file, uint32_t code_limit, const char *identifier, const char *team,
                          const uint8_t *page_hashes, size_t page_hash_count, uint8_t *output, size_t size) {
    size_t identifier_offset = sizeof(code_directory);
    size_t team_offset = identifier_offset + strlen(identifier) + 1;
    size_t special_offset = team_offset + strlen(team) + 1;
    size_t special_slots = file->info_plist != nullptr;
    size_t hash_offset = special_offset + special_slots * HASH_SIZE;
    size_t total_pages = howmany((size_t)code_limit, PAGE_SIZE_4K);
    code_directory directory = {
        .magic = OSSwapHostToBigInt32(DARWIN_CSMAGIC_CODEDIRECTORY),
        .length = OSSwapHostToBigInt32((uint32_t)size),
        .version = OSSwapHostToBigInt32(CD_VERSION_EXEC_SEGMENT),
        .hash_offset = OSSwapHostToBigInt32((uint32_t)hash_offset),
        .identifier_offset = OSSwapHostToBigInt32((uint32_t)identifier_offset),
        .special_slots = OSSwapHostToBigInt32((uint32_t)special_slots),
        .code_slots = OSSwapHostToBigInt32((uint32_t)total_pages),
        .code_limit = OSSwapHostToBigInt32(code_limit),
        .hash_size = HASH_SIZE,
        .hash_type = CD_HASH_SHA256,
        .page_shift = PAGE_SHIFT_4K,
        .team_offset = OSSwapHostToBigInt32((uint32_t)team_offset),
        .exec_segment_base = OSSwapHostToBigInt64(file->text->fileoff),
        .exec_segment_limit = OSSwapHostToBigInt64(file->text->filesize),
    };
    memcpy(output, &directory, sizeof(directory));
    strcpy((char *)output + identifier_offset, identifier);
    strcpy((char *)output + team_offset, team);
    int error = file->info_plist == nullptr
                    ? 0
                    : darwin_hash_range(fd, file->info_plist->offset, file->info_plist->size, output + special_offset);
    if (error != 0) {
        return error;
    }
    uint8_t *code_hashes = output + hash_offset;
    if (page_hashes != nullptr && page_hash_count >= total_pages) {
        size_t head_pages = MIN(howmany(commands_size(file), PAGE_SIZE_4K), total_pages);
        error = hash_page_range(fd, 0, head_pages, code_limit, code_hashes);
        if (error == 0 && total_pages > head_pages) {
            size_t tail_page = total_pages - 1;
            if (tail_page > head_pages) {
                memcpy(code_hashes + head_pages * HASH_SIZE, page_hashes + head_pages * HASH_SIZE,
                       (tail_page - head_pages) * HASH_SIZE);
            }
            error = hash_page_range(fd, tail_page, total_pages, code_limit, code_hashes + tail_page * HASH_SIZE);
        }
        return error;
    }
    return hash_page_range(fd, 0, total_pages, code_limit, code_hashes);
}

static int write_signature(int fd, const macho_file *file, uint32_t code_limit, const darwin_signer *signer,
                           const char *identifier, const uint8_t *page_hashes, size_t page_hash_count,
                           char **error_message) {
    const char *team = darwin_signer_team(signer);
    size_t size = directory_size(file, code_limit, identifier, team);
    size_t cms_offset = sizeof(super_blob) + size;
    uint8_t *output = calloc(1, file->signature->datasize);
    der_buffer cms = {};
    int error = fill_directory(fd, file, code_limit, identifier, team, page_hashes, page_hash_count,
                               output + sizeof(super_blob), size);
    if (error == 0) {
        error = darwin_signer_sign(signer, output + sizeof(super_blob), size, &cms, error_message);
    }
    if (error == 0) {
        size_t length = cms_offset + sizeof(blob_header) + cms.size;
        super_blob super = {
            .magic = OSSwapHostToBigInt32(DARWIN_CSMAGIC_EMBEDDED_SIGNATURE),
            .length = OSSwapHostToBigInt32((uint32_t)length),
            .count = OSSwapHostToBigInt32(2),
            .slots = {{.offset = OSSwapHostToBigInt32(sizeof(super_blob))},
                      {.type = OSSwapHostToBigInt32(DARWIN_CSSLOT_CMS),
                       .offset = OSSwapHostToBigInt32((uint32_t)cms_offset)}},
        };
        blob_header wrapper = {.magic = OSSwapHostToBigInt32(DARWIN_CSMAGIC_BLOBWRAPPER),
                               .length = OSSwapHostToBigInt32((uint32_t)(sizeof(blob_header) + cms.size))};
        memcpy(output, &super, sizeof(super));
        memcpy(output + cms_offset, &wrapper, sizeof(wrapper));
        memcpy(output + cms_offset + sizeof(wrapper), cms.bytes, cms.size);
        error = write_exactly(fd, output, file->signature->datasize, code_limit);
    }
    free(cms.bytes);
    free(output);
    return error;
}

int darwin_macho_sign(int fd, const darwin_signer *signer, const char *identifier, const uint8_t *page_hashes,
                      size_t page_hash_count, char **error_message) {
    macho_file file = {};
    uint32_t code_limit;
    int error = read_macho(fd, &file);
    if (error == 0) {
        const macho_file *parsed = &file;
        error = prepare_commands(
            &file,
            ^size_t(size_t limit) {
                return roundup(sizeof(super_blob) +
                                   directory_size(parsed, limit, identifier, darwin_signer_team(signer)) +
                                   sizeof(blob_header) + darwin_signer_maximum_cms_size(signer),
                               SIGNATURE_ALIGNMENT);
            },
            &code_limit);
    }
    if (error == 0) {
        error = write_exactly(fd, file.header, commands_size(&file), 0);
    }
    // Truncating to the final size before writing prevents APFS speculative preallocation beyond EOF.
    if (error == 0 && (ftruncate(fd, (off_t)file.file_size) != 0 ||
                       ftruncate(fd, (off_t)code_limit + file.signature->datasize) != 0)) {
        error = errno;
    }
    if (error == 0) {
        error = write_signature(fd, &file, code_limit, signer, identifier, page_hashes, page_hash_count, error_message);
    }
    free(file.header);
    return error;
}

int darwin_macho_register(int fd, char **error_message) {
    macho_file file = {};
    int error = read_macho(fd, &file);
    if (error == 0 && file.signature == nullptr) {
        error = ENOEXEC;
        darwin_set_error(error_message, "the file has no signature");
    }
    if (error == 0 && (file.signature->dataoff > file.file_size ||
                       file.signature->datasize > file.file_size - file.signature->dataoff)) {
        error = EBADMACHO;
        darwin_set_error(error_message, "the signature extends past the end of the file");
    }
    if (error == 0) {
        fsignatures_t request = {.fs_blob_start = (void *)(uintptr_t)file.signature->dataoff,
                                 .fs_blob_size = file.signature->datasize};
        if (fcntl(fd, F_ADDFILESIGS_RETURN, &request) != 0) {
            error = errno;
            darwin_set_error(error_message, "the kernel rejected the signature (F_ADDFILESIGS_RETURN): %s",
                             strerror(error));
        } else if (request.fs_file_start < (off_t)file.signature->dataoff) {
            error = EBADMACHO;
            darwin_set_error(error_message, "the signature covers 0x%llx instead of 0x%x bytes", request.fs_file_start,
                             file.signature->dataoff);
        }
    }
    free(file.header);
    if (error != 0) {
        return error;
    }
    char message[1024] = "";
    fchecklv_t check = {.lv_error_message_size = sizeof(message), .lv_error_message = message};
    if (fcntl(fd, F_CHECK_LV, &check) != 0) {
        error = errno;
        darwin_set_error(error_message, "library validation failed (F_CHECK_LV): %s",
                         *message ? message : strerror(error));
    }
    return error;
}
