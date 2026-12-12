#include "codesign.h"

#include <stdlib.h>
#include <string.h>

// MARK: - Reading

int superblob_parse(const uint8_t *data, size_t size, superblob *blob, failure *failure) {
    *blob = (superblob){};
    if (size < 12 || read_be32(data) != CSMAGIC_EMBEDDED_SIGNATURE) {
        return fail(failure, errSecCSSignatureInvalid);
    }
    uint32_t length = read_be32(data + 4);
    uint32_t count = read_be32(data + 8);
    if (length < 12 || length > size || count > (length - 12) / 8) {
        return fail(failure, errSecCSSignatureInvalid);
    }
    blob->data = data;
    blob->size = length;
    blob->count = count;
    blob->entries = calloc(count == 0 ? 1 : count, sizeof(blob_entry));
    size_t index_limit = 12 + (size_t)count * 8;
    for (uint32_t index = 0; index < count; ++index) {
        uint32_t type = read_be32(data + 12 + index * 8);
        uint32_t offset = read_be32(data + 16 + index * 8);
        blob->entries[index].type = type;
        if (offset == 0) {
            continue;
        }
        if (offset < index_limit || (uint64_t)offset + 8 > length ||
            (uint64_t)offset + read_be32(data + offset + 4) > length || read_be32(data + offset + 4) < 8) {
            superblob_free(blob);
            return fail(failure, errSecCSSignatureInvalid);
        }
        blob->entries[index].data = data + offset;
        blob->entries[index].size = read_be32(data + offset + 4);
    }
    return 0;
}

const blob_entry *superblob_find(const superblob *blob, uint32_t type) {
    for (size_t index = 0; index < blob->count; ++index) {
        if (blob->entries[index].type == type) {
            return blob->entries[index].data == nullptr ? nullptr : &blob->entries[index];
        }
    }
    return nullptr;
}

void superblob_free(superblob *blob) {
    free(blob->entries);
    *blob = (superblob){};
}

static bool directory_contains(const code_directory *directory, int64_t offset, int64_t length) {
    return offset >= 0 && length >= 0 && (uint64_t)offset + (uint64_t)length <= directory->size;
}

static const char *directory_string(const code_directory *directory, uint32_t offset) {
    if (offset == 0 || offset >= directory->size) {
        return nullptr;
    }
    const char *text = (const char *)directory->data + offset;
    return memchr(text, '\0', directory->size - offset) == nullptr ? nullptr : text;
}

// CodeDirectory::validateBlob and checkIntegrity.
int code_directory_parse(const uint8_t *data, size_t size, code_directory *directory) {
    *directory = (code_directory){};
    if (size < CD_HEADER_SCATTER || read_be32(data) != CSMAGIC_CODEDIRECTORY || read_be32(data + 4) > size ||
        read_be32(data + 4) < CD_HEADER_SCATTER) {
        return errSecCSSignatureInvalid;
    }
    directory->data = data;
    directory->size = read_be32(data + 4);
    directory->version = read_be32(data + 8);
    directory->flags = read_be32(data + 12);
    directory->hash_offset = read_be32(data + 16);
    directory->ident_offset = read_be32(data + 20);
    directory->special_slots = read_be32(data + 24);
    directory->code_slots = read_be32(data + 28);
    directory->code_limit = read_be32(data + 32);
    directory->hash_size = data[36];
    directory->hash_type = data[37];
    directory->platform = data[38];
    directory->page_size = data[39];
    if (directory->version > CS_VERSION_COMPATIBILITY_LIMIT || directory->version < CS_VERSION_EARLIEST) {
        return errSecCSSignatureUnsupported;
    }
    size_t header = directory->version >= CS_SUPPORTSRUNTIME     ? CD_HEADER_RUNTIME
                    : directory->version >= CS_SUPPORTSEXECSEG   ? CD_HEADER_EXECSEG
                    : directory->version >= CS_SUPPORTSCODELIMIT64 ? CD_HEADER_CODELIMIT64
                    : directory->version >= CS_SUPPORTSTEAMID    ? CD_HEADER_TEAMID
                                                                 : CD_HEADER_SCATTER;
    if (directory->size < header) {
        return errSecCSSignatureInvalid;
    }
    if (directory->version >= CS_SUPPORTSSCATTER) {
        directory->scatter_offset = read_be32(data + 44);
    }
    if (directory->version >= CS_SUPPORTSTEAMID) {
        directory->team_offset = read_be32(data + 48);
    }
    if (directory->version >= CS_SUPPORTSCODELIMIT64) {
        uint64_t limit64 = read_be64(data + 56);
        if (limit64 != 0) {
            directory->code_limit = limit64;
        }
    }
    if (directory->version >= CS_SUPPORTSEXECSEG) {
        directory->exec_seg_base = read_be64(data + 64);
        directory->exec_seg_limit = read_be64(data + 72);
        directory->exec_seg_flags = read_be64(data + 80);
    }
    if (directory->version >= CS_SUPPORTSRUNTIME) {
        directory->runtime = read_be32(data + 88);
        directory->pre_encrypt_offset = read_be32(data + 92);
    }
    if (digest_size(directory->hash_type) == 0) {
        return errSecCSSignatureUnsupported;
    }
    directory->identifier = directory_string(directory, directory->ident_offset);
    if (directory->identifier == nullptr) {
        return errSecCSSignatureFailed;
    }
    if (directory->version >= CS_SUPPORTSTEAMID && directory->team_offset != 0) {
        directory->team = directory_string(directory, directory->team_offset);
        if (directory->team == nullptr) {
            return errSecCSSignatureFailed;
        }
    }
    int64_t hash_size = directory->hash_size;
    if (!directory_contains(directory, (int64_t)directory->hash_offset - hash_size * directory->special_slots,
                            hash_size * ((int64_t)directory->special_slots + directory->code_slots))) {
        return errSecCSSignatureFailed;
    }
    if (directory->pre_encrypt_offset != 0 &&
        !directory_contains(directory, directory->pre_encrypt_offset, hash_size * directory->code_slots)) {
        return errSecCSSignatureFailed;
    }
    if (directory->scatter_offset != 0) {
        uint64_t pages = 0;
        for (uint64_t offset = directory->scatter_offset;; offset += 24) {
            if (!directory_contains(directory, (int64_t)offset, 24)) {
                return errSecCSSignatureFailed;
            }
            uint32_t count = read_be32(data + offset);
            if (count == 0) {
                break;
            }
            pages += count;
        }
        if (pages == 0 || pages > directory->code_slots) {
            return errSecCSSignatureFailed;
        }
    }
    uint64_t limit = directory->code_limit;
    if (directory->page_size != 0) {
        if (limit == 0 || directory->page_size >= 64 ||
            ((limit - 1) >> directory->page_size) + 1 != directory->code_slots) {
            return errSecCSSignatureFailed;
        }
    } else if ((limit > 0) != (directory->code_slots != 0)) {
        return errSecCSSignatureFailed;
    }
    return 0;
}

const uint8_t *code_directory_slot(const code_directory *directory, int slot) {
    return directory->data + (int64_t)directory->hash_offset + (int64_t)slot * directory->hash_size;
}

bool code_directory_slot_present(const code_directory *directory, int slot) {
    if (slot < -(int64_t)directory->special_slots || slot >= (int64_t)directory->code_slots) {
        return false;
    }
    const uint8_t *hash = code_directory_slot(directory, slot);
    for (size_t index = 0; index < directory->hash_size; ++index) {
        if (hash[index] != 0) {
            return true;
        }
    }
    return false;
}

void code_directory_hash(const code_directory *directory, uint8_t *out) {
    digest(directory->hash_type, directory->data, directory->size, out);
}

int slice_signature_read(const macho_file *file, const macho_slice *slice, slice_signature *signature,
                         failure *failure) {
    *signature = (slice_signature){};
    if (!slice->has_signature) {
        return fail(failure, errSecCSUnsigned);
    }
    if ((uint64_t)slice->signature_offset + slice->signature_size > slice->size) {
        return fail(failure, errSecCSSignatureInvalid);
    }
    int status = superblob_parse(slice_data(file, slice) + slice->signature_offset, slice->signature_size,
                                 &signature->blob, failure);
    if (status != 0) {
        return status;
    }
    const blob_entry *primary = superblob_find(&signature->blob, CSSLOT_CODEDIRECTORY);
    if (primary == nullptr) {
        slice_signature_free(signature);
        return fail(failure, errSecCSUnsigned);
    }
    for (uint32_t slot = CSSLOT_CODEDIRECTORY; slot < CSSLOT_ALTERNATE_CODEDIRECTORY_LIMIT;
         slot = slot == CSSLOT_CODEDIRECTORY ? CSSLOT_ALTERNATE_CODEDIRECTORIES : slot + 1) {
        const blob_entry *entry = superblob_find(&signature->blob, slot);
        if (entry == nullptr) {
            if (slot == CSSLOT_CODEDIRECTORY) {
                break;
            }
            break;
        }
        code_directory directory;
        status = code_directory_parse(entry->data, entry->size, &directory);
        if (status != 0) {
            slice_signature_free(signature);
            return fail(failure, status == errSecCSSignatureInvalid ? errSecCSSignatureFailed : status);
        }
        for (size_t index = 0; index < signature->directory_count; ++index) {
            if (signature->directories[index].hash_type == directory.hash_type) {
                slice_signature_free(signature);
                return fail(failure, errSecCSSignatureInvalid);
            }
        }
        signature->directories[signature->directory_count++] = directory;
    }
    for (size_t index = 0; index < signature->directory_count; ++index) {
        if (signature->best == nullptr ||
            digest_rank(signature->directories[index].hash_type) > digest_rank(signature->best->hash_type)) {
            signature->best = &signature->directories[index];
        }
    }
    signature->cms = superblob_find(&signature->blob, CSSLOT_SIGNATURESLOT);
    return 0;
}

void slice_signature_free(slice_signature *signature) {
    superblob_free(&signature->blob);
    *signature = (slice_signature){};
}
