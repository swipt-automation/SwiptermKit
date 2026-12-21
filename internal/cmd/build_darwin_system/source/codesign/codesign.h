#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <Security/CSCommon.h>
#include <mach/machine.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>

// Values of XNU's cs_blobs.h.
enum : uint32_t {
    CSMAGIC_REQUIREMENT = 0xfade0c00,
    CSMAGIC_REQUIREMENTS = 0xfade0c01,
    CSMAGIC_CODEDIRECTORY = 0xfade0c02,
    CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0,
    CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xfade7171,
    CSMAGIC_EMBEDDED_DER_ENTITLEMENTS = 0xfade7172,
    CSMAGIC_BLOBWRAPPER = 0xfade0b01,

    CSSLOT_CODEDIRECTORY = 0,
    CSSLOT_INFOSLOT = 1,
    CSSLOT_REQUIREMENTS = 2,
    CSSLOT_RESOURCEDIR = 3,
    CSSLOT_APPLICATION = 4,
    CSSLOT_ENTITLEMENTS = 5,
    CSSLOT_REP_SPECIFIC = 6,
    CSSLOT_DER_ENTITLEMENTS = 7,
    CSSLOT_LAUNCH_CONSTRAINT_SELF = 8,
    CSSLOT_LAUNCH_CONSTRAINT_PARENT = 9,
    CSSLOT_LAUNCH_CONSTRAINT_RESPONSIBLE = 10,
    CSSLOT_LIBRARY_CONSTRAINT = 11,
    CSSLOT_MAX = 11,
    CSSLOT_ALTERNATE_CODEDIRECTORIES = 0x1000,
    CSSLOT_ALTERNATE_CODEDIRECTORY_LIMIT = 0x1005,
    CSSLOT_SIGNATURESLOT = 0x10000,

    CS_HASHTYPE_SHA1 = 1,
    CS_HASHTYPE_SHA256 = 2,
    CS_HASHTYPE_SHA256_TRUNCATED = 3,
    CS_HASHTYPE_SHA384 = 4,

    CS_SUPPORTSSCATTER = 0x20100,
    CS_SUPPORTSTEAMID = 0x20200,
    CS_SUPPORTSCODELIMIT64 = 0x20300,
    CS_SUPPORTSEXECSEG = 0x20400,
    CS_SUPPORTSRUNTIME = 0x20500,
    CS_SUPPORTSLINKAGE = 0x20600,
    CS_VERSION_EARLIEST = 0x20001,
    CS_VERSION_COMPATIBILITY_LIMIT = 0x2f000,

    CS_ADHOC = 0x2,
    CS_RUNTIME = 0x10000,
    CS_LINKER_SIGNED = 0x20000,

    CS_EXECSEG_MAIN_BINARY = 0x1,
    CS_EXECSEG_ALLOW_UNSIGNED = 0x10,
    CS_EXECSEG_DEBUGGER = 0x20,
    CS_EXECSEG_JIT = 0x40,
    CS_EXECSEG_SKIP_LV = 0x80,
    CS_EXECSEG_CAN_LOAD_CDHASH = 0x100,
    CS_EXECSEG_CAN_EXEC_CDHASH = 0x200,

    // The fixed header of a code directory of version CS_SUPPORTSRUNTIME; earlier versions end sooner.
    CD_HEADER_SCATTER = 48,
    CD_HEADER_TEAMID = 52,
    CD_HEADER_CODELIMIT64 = 64,
    CD_HEADER_EXECSEG = 88,
    CD_HEADER_RUNTIME = 96,
};

typedef struct buffer {
    uint8_t *data;
    size_t size;
    size_t capacity;
} buffer;

void buffer_append(buffer *buffer, const void *data, size_t size);
void buffer_u8(buffer *buffer, uint8_t value);
void buffer_u32(buffer *buffer, uint32_t value);
void buffer_u64(buffer *buffer, uint64_t value);
void buffer_zero(buffer *buffer, size_t size);
void buffer_free(buffer *buffer);

uint32_t read_be32(const uint8_t *data);
uint64_t read_be64(const uint8_t *data);
void write_be32(uint8_t *data, uint32_t value);

// Digests of the hash types of code directories. `size` is 0 for an unknown type.
size_t digest_size(uint32_t type);
const char *digest_name(uint32_t type);
void digest(uint32_t type, const void *data, size_t size, uint8_t *out);
// The order codesign prefers digests in, best last; 0 for unknown types.
int digest_rank(uint32_t type);

char *hex_string(const uint8_t *data, size_t size);

// A failure: the status determines the message, and `detail` overrides it.
typedef struct failure {
    int status;
    char *detail;
    char *architecture;
} failure;

int fail(failure *failure, int status);
int fail_detail(failure *failure, int status, const char *format, ...) __attribute__((format(printf, 3, 4)));
const char *status_message(int status);
void failure_clear(failure *failure);

// MARK: - Mach-O

typedef struct {
    size_t offset;
    size_t size;
    cpu_type_t cpu_type;
    cpu_subtype_t cpu_subtype;
    bool is64;
    bool swap;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    size_t header_size;
    bool has_signature;
    uint32_t signature_offset;
    uint32_t signature_size;
    bool has_text;
    uint64_t text_offset;
    uint64_t text_size;
    bool has_version;
    uint32_t platform;
    uint32_t min_version;
    uint32_t sdk_version;
    bool has_info_plist;
    uint64_t info_plist_offset;
    uint64_t info_plist_size;
    bool has_uuid;
    uint8_t uuid[16];
    bool has_library_dependencies;
} macho_slice;

typedef struct {
    char *path;
    uint8_t *data;
    size_t size;
    bool universal;
    size_t count;
    macho_slice *slices;
} macho_file;

typedef enum {
    FILE_MACHO,
    FILE_OTHER,
} file_kind;

// Reads the file at `path` and parses it as a thin or universal Mach-O. Returns 0 and sets `kind` to FILE_OTHER for
// files that are no Mach-O codesign signs as such.
int macho_open(const char *path, macho_file *file, file_kind *kind, failure *failure);
// Parses `data`, which the file then owns.
int macho_parse(uint8_t *data, size_t size, macho_file *file, file_kind *kind, failure *failure);
void macho_close(macho_file *file);
const uint8_t *slice_data(const macho_file *file, const macho_slice *slice);
uint32_t slice_u32(const macho_slice *slice, uint32_t value);
// The code the signature covers: up to the signature, or the whole slice when unsigned.
size_t slice_signing_limit(const macho_slice *slice);
const char *architecture_name(cpu_type_t type, cpu_subtype_t subtype, char *buffer, size_t size);
// The slice codesign picks for single-architecture views: the best match for its own architecture.
size_t macho_native_slice(const macho_file *file);
// The slices in codesign's order, sorted by CPU type and subtype.
void macho_sorted(const macho_file *file, size_t *order);

typedef struct {
    // 0 removes the signature.
    uint32_t space;
} allocation;

// Builds the file with room for a signature of `allocations[i].space` bytes in slice i, as codesign_allocate does.
int macho_allocate(const macho_file *file, const allocation *allocations, buffer *output, char **error);

// DiskRep::bestGuess's view of a path as a bundle: a directory, or the main executable of one.
bool path_is_bundle(const char *path);
CFDictionaryRef slice_info_plist(const macho_file *file, const macho_slice *slice, CFDataRef *raw);
// "Mach-O thin (arm64)" or "Mach-O universal (x86_64 arm64)".
char *file_format(const macho_file *file);
void slice_identification(const macho_file *file, const macho_slice *slice, uint8_t out[20]);
char *canonical_identifier(const char *path);

// MARK: - Signatures

typedef struct {
    uint32_t type;
    const uint8_t *data;
    size_t size;
} blob_entry;

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t count;
    blob_entry *entries;
} superblob;

// Parses the embedded signature of a slice; returns errSecCSUnsigned without one.
int superblob_parse(const uint8_t *data, size_t size, superblob *blob, failure *failure);
const blob_entry *superblob_find(const superblob *blob, uint32_t type);
void superblob_free(superblob *blob);

typedef struct {
    const uint8_t *data;
    size_t size;
    uint32_t version;
    uint32_t flags;
    uint32_t hash_offset;
    uint32_t ident_offset;
    uint32_t special_slots;
    uint32_t code_slots;
    uint64_t code_limit;
    uint8_t hash_size;
    uint8_t hash_type;
    uint8_t platform;
    uint8_t page_size;
    uint32_t scatter_offset;
    uint32_t team_offset;
    uint64_t exec_seg_base;
    uint64_t exec_seg_limit;
    uint64_t exec_seg_flags;
    uint32_t runtime;
    uint32_t pre_encrypt_offset;
    const char *identifier;
    const char *team;
} code_directory;

int code_directory_parse(const uint8_t *data, size_t size, code_directory *directory);
const uint8_t *code_directory_slot(const code_directory *directory, int slot);
bool code_directory_slot_present(const code_directory *directory, int slot);
void code_directory_hash(const code_directory *directory, uint8_t *out);

// The signature of one slice, as read from the file.
typedef struct {
    superblob blob;
    size_t directory_count;
    code_directory directories[6];
    size_t best;
    const blob_entry *cms;
} slice_signature;

static inline const code_directory *signature_best(const slice_signature *signature) {
    return &signature->directories[signature->best];
}

int slice_signature_read(const macho_file *file, const macho_slice *slice, slice_signature *signature,
                         failure *failure);
void slice_signature_free(slice_signature *signature);

// MARK: - Entitlements

// Parses entitlements XML the way codesign accepts them for signing.
CFDictionaryRef entitlements_parse_xml(const uint8_t *data, size_t size, char **error);
// Serializes entitlements to the DER form of CoreEntitlements, or fails for values it has no form for.
bool entitlements_der(CFDictionaryRef entitlements, buffer *output);
// The values of an entitlements blob (CSMAGIC_EMBEDDED_ENTITLEMENTS).
CFDictionaryRef entitlements_values(const uint8_t *blob, size_t size);
// Decodes CoreEntitlements DER.
CFDictionaryRef entitlements_from_der(const uint8_t *data, size_t size);
enum : uint8_t {
    DER_DICTIONARY_V0 = 0x31,
    DER_DICTIONARY_V1 = 0xb0,
    DER_ENTITLEMENTS_V1 = 0x70,
};
CFTypeRef der_parse(const uint8_t *data, size_t size, bool raw);
bool der_encode(buffer *output, CFTypeRef value, uint8_t dictionary_tag);
void entitlements_print_brackets(CFTypeRef value, int depth, FILE *output);
void entitlements_print_xml(CFDictionaryRef entitlements, FILE *output);

// MARK: - Requirements

// The text of a requirement set (or of a single requirement), as codesign displays it.
char *requirements_text(const uint8_t *data, size_t size);
char *requirement_text(const uint8_t *data, size_t size);

// MARK: - CMS

typedef struct {
    // The certificate chain, leaf first.
    CFArrayRef certificates;
    CFAbsoluteTime signing_time;
    bool has_signing_time;
    // The time a timestamp authority certified.
    CFAbsoluteTime timestamp;
    bool has_timestamp;
} cms_info;

// Verifies the CMS signature over the primary code directory the way SecStaticCode::verifySignature does.
int cms_verify(const slice_signature *signature, const code_directory *primary, cms_info *info, failure *failure);
void cms_info_free(cms_info *info);

// Evaluates a requirement program against signed code.
typedef struct {
    const code_directory *directory;
    CFArrayRef certificates;
    CFDictionaryRef info;
    CFDictionaryRef entitlements;
} requirement_context;

int requirement_evaluate(const uint8_t *data, size_t size, const requirement_context *context, failure *failure);
// The designated requirement SecStaticCode would compute when the signature has none.
int designated_requirement(const requirement_context *context, buffer *output);

// MARK: - Operations

// kSecCodeSignerPreserve* of SecCodeSigner.h.
enum : uint32_t {
    PRESERVE_IDENTIFIER = 1 << 0,
    PRESERVE_REQUIREMENTS = 1 << 1,
    PRESERVE_ENTITLEMENTS = 1 << 2,
    PRESERVE_RESOURCE_RULES = 1 << 3,
    PRESERVE_FLAGS = 1 << 4,
    PRESERVE_TEAM_IDENTIFIER = 1 << 5,
    PRESERVE_PRE_ENCRYPT_HASHES = 1 << 7,
    PRESERVE_RUNTIME = 1 << 8,
    PRESERVE_LAUNCH_CONSTRAINTS = 1 << 9,
    PRESERVE_LIBRARY_CONSTRAINTS = 1 << 10,
};

typedef struct {
    bool remove;
    bool force;
    bool dryrun;
    int verbose;
    const char *identifier;
    const char *prefix;
    bool flags_given;
    uint32_t flags;
    // An entitlements blob (CSMAGIC_EMBEDDED_ENTITLEMENTS).
    const uint8_t *entitlements;
    size_t entitlements_size;
    // A requirement set (CSMAGIC_REQUIREMENTS).
    const uint8_t *requirements;
    size_t requirements_size;
    // Bit (1 << hash type) for each requested digest; 0 for the default.
    uint32_t digests;
    bool page_size_given;
    size_t page_size;
    const char *team;
    uint8_t platform;
    bool omit_adhoc_flag;
    bool signature_size_given;
    size_t signature_size;
    uint32_t runtime_version;
    bool force_library_entitlements;
    uint32_t preserve;
    bool generate_pre_encrypt;
    bool strip_xattrs;
} sign_options;

int sign_path(const char *path, const sign_options *options, failure *failure);

typedef struct {
    int contents;
    bool signed_before;
    char *identifier;
    CFDataRef info;
    CFDataRef resources;
} resource_bundle;

int resource_bundle_open(resource_bundle *bundle, const char *path, const sign_options *options, failure *failure);
int resource_bundle_write(const resource_bundle *bundle, const buffer *directory, const uint8_t *requirements,
                          size_t requirements_size, failure *failure);
void resource_bundle_close(resource_bundle *bundle);

typedef struct {
    int verbose;
    bool strict;
    bool deep;
    bool all_architectures;
    bool has_architecture;
    cpu_type_t cpu_type;
    cpu_subtype_t cpu_subtype;
    bool sideband;
    bool pre_encrypt;
    // A requirement the code must satisfy in addition to its designated requirement.
    const uint8_t *requirement;
    size_t requirement_size;
} verify_options;

// Returns the status of the signature check; requirement failures are reported and flagged separately.
int verify_path(const char *path, const verify_options *options, failure *failure, bool *requirement_failed);

// The state of one validated slice.
typedef struct {
    slice_signature signature;
    cms_info cms;
    CFDictionaryRef info;
    CFDictionaryRef entitlements;
} slice_state;

void slice_state_free(slice_state *state);
int select_slice(macho_file *file, bool has_architecture, cpu_type_t type, cpu_subtype_t subtype, size_t *index,
                 failure *failure);
int designated_requirement_of(const macho_file *file, size_t native, const slice_state *state, buffer *output,
                              bool *explicit, failure *failure);

typedef struct {
    int verbose;
    bool has_architecture;
    cpu_type_t cpu_type;
    cpu_subtype_t cpu_subtype;
    const char *requirements;
    const char *entitlements;
    bool entitlements_xml;
    bool entitlements_der;
    const char *certificates;
    const char *cms;
} display_options;

int display_path(const char *path, const display_options *options, failure *failure);

// The flag names codesign displays and accepts for -o.
typedef struct {
    const char *name;
    uint32_t value;
    bool signable;
} flag_name;

extern const flag_name flag_names[];
char *flags_text(uint32_t flags);

