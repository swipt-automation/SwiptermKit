#include "codesign.h"

#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <mach-o/arch.h>
#include <mach-o/utils.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// codesign's option table: names, argument kinds and values as the host tool defines them.
enum {
    OPTION_ALL_ARCHITECTURES = 1,
    OPTION_BUNDLE_VERSION = 2,
    OPTION_CHECK_EXPIRATION = 3,
    OPTION_CHECK_REVOCATION = 4,
    OPTION_CODEDIRECTORY = 5,
    OPTION_CONTINUE = 6,
    OPTION_DEEP = 7,
    OPTION_DETACHED_DATABASE = 8,
    OPTION_DIGEST_ALGORITHM = 9,
    OPTION_DRYRUN = 10,
    OPTION_DUMP_CMS = 11,
    OPTION_EDIT_ARCH = 12,
    OPTION_EDIT_CMS = 13,
    OPTION_EXTRACT_CERTIFICATES = 14,
    OPTION_ENTITLEMENTS = 15,
    OPTION_DESIGNATED_LWCR = 16,
    OPTION_FEATURES = 17,
    OPTION_FULL_METAL_JACKET = 18,
    OPTION_FILE_LIST = 19,
    OPTION_GENERATE_PRE_ENCRYPT_HASHES = 20,
    OPTION_GENERATE_ENTITLEMENT_DER = 21,
    OPTION_PREFIX = 22,
    OPTION_IGNORE_RESOURCES = 23,
    OPTION_KEYCHAIN = 24,
    OPTION_LEGACY_SIGNING = 25,
    OPTION_NO_LEGACY_SIGNING = 26,
    OPTION_NO_MACHO = 27,
    OPTION_NO_STRICT = 28,
    OPTION_NUMERIC_ERRORS = 29,
    OPTION_OMIT_ADHOC_FLAG = 30,
    OPTION_PLATFORM_IDENTIFIER = 31,
    OPTION_PRESERVE_AFSC = 32,
    OPTION_PRESERVE_METADATA = '!',
    OPTION_PROCINFO = '"',
    OPTION_PROCACTION = '#',
    OPTION_REMOVE_SIGNATURE = '$',
    OPTION_RESOURCE_RULES = '%',
    OPTION_SDKROOT = '&',
    OPTION_SEAL_ROOT = '\'',
    OPTION_SIGNING_DATA = '(',
    OPTION_SIGNING_DYLIB = ')',
    OPTION_SIGNING_TIME = '*',
    OPTION_SIGNATURE_SIZE = '+',
    OPTION_STRICT = ',',
    OPTION_TEAM_IDENTIFIER = '-',
    OPTION_TIMESTAMP = '.',
    OPTION_NO_TSA_CERTS = '/',
    OPTION_VALIDATE_PRE_ENCRYPT_HASHES = '0',
    OPTION_RUNTIME_VERSION = '1',
    OPTION_CHECK_NOTARIZATION = '2',
    OPTION_SKIP_ROOT_EXCEPTION = '3',
    OPTION_VERIFY_RESOURCE = '4',
    OPTION_XML = '5',
    OPTION_DER = '6',
    OPTION_LAUNCH_CONSTRAINT_SELF = '7',
    OPTION_LAUNCH_CONSTRAINT_PARENT = '8',
    OPTION_LAUNCH_CONSTRAINT_RESPONSIBLE = '9',
    OPTION_CONSTRAINT_CATEGORY = ':',
    OPTION_LIBRARY_CONSTRAINT = ';',
    OPTION_STRIP_DISALLOWED_XATTRS = '<',
    OPTION_SINGLE_THREADED_SIGNING = '=',
    OPTION_REMOTE_SIGNING = '>',
    OPTION_VALIDATE_CONSTRAINT = '?',
    OPTION_HELP = '@',
    OPTION_ENFORCE_CONSTRAINT_VALIDITY = 'A',
    OPTION_FORCE_LIBRARY_ENTITLEMENTS = 'B',
    OPTION_SKIP_VALIDATION = 'C',
    OPTION_ALLOW_TEST_EXTENSIONS = 'E',
    OPTION_SIGNATURE_SLOT = 'F',
    OPTION_INPUT_DETACHED_CERTIFICATES = 'G',
    OPTION_OUTPUT_DETACHED_CERTIFICATES = 'H',
    OPTION_KEEP_ROOT_DETACHED_CERTIFICATES = 'I',
    OPTION_MERGE_DETACHED_CERTIFICATES = 'J',
    OPTION_USE_SOFTWARE_SIGNING_CERT = 'K',
};

static const struct option options[] = {
    {"architecture", required_argument, nullptr, 'a'},
    {"dump", no_argument, nullptr, 'd'},
    {"display", no_argument, nullptr, 'd'},
    {"detached", required_argument, nullptr, 'D'},
    {"edit", no_argument, nullptr, 'e'},
    {"force", no_argument, nullptr, 'f'},
    {"help", no_argument, nullptr, OPTION_HELP},
    {"hosting", no_argument, nullptr, 'h'},
    {"identifier", required_argument, nullptr, 'i'},
    {"list", no_argument, nullptr, 'l'},
    {"options", required_argument, nullptr, 'o'},
    {"pagesize", required_argument, nullptr, 'P'},
    {"requirements", required_argument, nullptr, 'r'},
    {"test-requirement", required_argument, nullptr, 'R'},
    {"sign", required_argument, nullptr, 's'},
    {"verbose", optional_argument, nullptr, 'v'},
    {"verify", no_argument, nullptr, 'v'},
    {"verify-resource", no_argument, nullptr, OPTION_VERIFY_RESOURCE},
    {"constraint-category", required_argument, nullptr, OPTION_CONSTRAINT_CATEGORY},
    {"launch-constraint-self", required_argument, nullptr, OPTION_LAUNCH_CONSTRAINT_SELF},
    {"launch-constraint-parent", required_argument, nullptr, OPTION_LAUNCH_CONSTRAINT_PARENT},
    {"launch-constraint-responsible", required_argument, nullptr, OPTION_LAUNCH_CONSTRAINT_RESPONSIBLE},
    {"library-constraint", required_argument, nullptr, OPTION_LIBRARY_CONSTRAINT},
    {"all-architectures", no_argument, nullptr, OPTION_ALL_ARCHITECTURES},
    {"bundle-version", required_argument, nullptr, OPTION_BUNDLE_VERSION},
    {"check-expiration", no_argument, nullptr, OPTION_CHECK_EXPIRATION},
    {"check-notarization", no_argument, nullptr, OPTION_CHECK_NOTARIZATION},
    {"check-revocation", no_argument, nullptr, OPTION_CHECK_REVOCATION},
    {"enforce-constraint-validity", no_argument, nullptr, OPTION_ENFORCE_CONSTRAINT_VALIDITY},
    {"validate-constraint", no_argument, nullptr, OPTION_VALIDATE_CONSTRAINT},
    {"codedirectory", required_argument, nullptr, OPTION_CODEDIRECTORY},
    {"continue", no_argument, nullptr, OPTION_CONTINUE},
    {"deep", no_argument, nullptr, OPTION_DEEP},
    {"deep-verify", no_argument, nullptr, OPTION_DEEP},
    {"detached-database", optional_argument, nullptr, OPTION_DETACHED_DATABASE},
    {"der", no_argument, nullptr, OPTION_DER},
    {"digest-algorithm", required_argument, nullptr, OPTION_DIGEST_ALGORITHM},
    {"dryrun", no_argument, nullptr, OPTION_DRYRUN},
    {"dump-cms", required_argument, nullptr, OPTION_DUMP_CMS},
    {"edit-arch", required_argument, nullptr, OPTION_EDIT_ARCH},
    {"edit-cms", required_argument, nullptr, OPTION_EDIT_CMS},
    {"entitlements", required_argument, nullptr, OPTION_ENTITLEMENTS},
    {"expired", no_argument, nullptr, OPTION_CHECK_EXPIRATION},
    {"extract-certificates", optional_argument, nullptr, OPTION_EXTRACT_CERTIFICATES},
    {"designated-lwcr", no_argument, nullptr, OPTION_DESIGNATED_LWCR},
    {"features", optional_argument, nullptr, OPTION_FEATURES},
    {"file-list", required_argument, nullptr, OPTION_FILE_LIST},
    {"force-library-entitlements", no_argument, nullptr, OPTION_FORCE_LIBRARY_ENTITLEMENTS},
    {"full-metal-jacket", no_argument, nullptr, OPTION_FULL_METAL_JACKET},
    {"generate-pre-encrypt-hashes", no_argument, nullptr, OPTION_GENERATE_PRE_ENCRYPT_HASHES},
    {"generate-entitlement-der", no_argument, nullptr, OPTION_GENERATE_ENTITLEMENT_DER},
    {"ignore-resources", no_argument, nullptr, OPTION_IGNORE_RESOURCES},
    {"keychain", required_argument, nullptr, OPTION_KEYCHAIN},
    {"legacy-signing", no_argument, nullptr, OPTION_LEGACY_SIGNING},
    {"no-legacy-signing", no_argument, nullptr, OPTION_NO_LEGACY_SIGNING},
    {"no-macho", no_argument, nullptr, OPTION_NO_MACHO},
    {"no-strict", no_argument, nullptr, OPTION_NO_STRICT},
    {"no-tsa-certs", no_argument, nullptr, OPTION_NO_TSA_CERTS},
    {"numeric-errors", no_argument, nullptr, OPTION_NUMERIC_ERRORS},
    {"omit-adhoc-flag", no_argument, nullptr, OPTION_OMIT_ADHOC_FLAG},
    {"platform-identifier", required_argument, nullptr, OPTION_PLATFORM_IDENTIFIER},
    {"prefix", required_argument, nullptr, OPTION_PREFIX},
    {"preserve-afsc", optional_argument, nullptr, OPTION_PRESERVE_AFSC},
    {"preserve-metadata", optional_argument, nullptr, OPTION_PRESERVE_METADATA},
    {"procaction", required_argument, nullptr, OPTION_PROCACTION},
    {"procinfo", no_argument, nullptr, OPTION_PROCINFO},
    {"remove-signature", no_argument, nullptr, OPTION_REMOVE_SIGNATURE},
    {"remote-signing", no_argument, nullptr, OPTION_REMOTE_SIGNING},
    {"resource-rules", required_argument, nullptr, OPTION_RESOURCE_RULES},
    {"strict", optional_argument, nullptr, OPTION_STRICT},
    {"revoked", no_argument, nullptr, OPTION_CHECK_REVOCATION},
    {"sdkroot", required_argument, nullptr, OPTION_SDKROOT},
    {"seal-root", no_argument, nullptr, OPTION_SEAL_ROOT},
    {"signing-data", required_argument, nullptr, OPTION_SIGNING_DATA},
    {"signing-dylib", required_argument, nullptr, OPTION_SIGNING_DYLIB},
    {"signature-size", required_argument, nullptr, OPTION_SIGNATURE_SIZE},
    {"signing-time", required_argument, nullptr, OPTION_SIGNING_TIME},
    {"skip-root-exception", no_argument, nullptr, OPTION_SKIP_ROOT_EXCEPTION},
    {"skip-validation", no_argument, nullptr, OPTION_SKIP_VALIDATION},
    {"team-identifier", required_argument, nullptr, OPTION_TEAM_IDENTIFIER},
    {"timestamp", optional_argument, nullptr, OPTION_TIMESTAMP},
    {"validate-pre-encrypt-hashes", no_argument, nullptr, OPTION_VALIDATE_PRE_ENCRYPT_HASHES},
    {"runtime-version", required_argument, nullptr, OPTION_RUNTIME_VERSION},
    {"xml", no_argument, nullptr, OPTION_XML},
    {"strip-disallowed-xattrs", no_argument, nullptr, OPTION_STRIP_DISALLOWED_XATTRS},
    {"single-threaded-signing", no_argument, nullptr, OPTION_SINGLE_THREADED_SIGNING},
    {"allow-test-extensions", no_argument, nullptr, OPTION_ALLOW_TEST_EXTENSIONS},
    {"signature-slot", required_argument, nullptr, OPTION_SIGNATURE_SLOT},
    {"input-detached-certificates", required_argument, nullptr, OPTION_INPUT_DETACHED_CERTIFICATES},
    {"output-detached-certificates", required_argument, nullptr, OPTION_OUTPUT_DETACHED_CERTIFICATES},
    {"keep-root-detached-certificates", no_argument, nullptr, OPTION_KEEP_ROOT_DETACHED_CERTIFICATES},
    {"merge-detached-certificates", no_argument, nullptr, OPTION_MERGE_DETACHED_CERTIFICATES},
    {"use-software-signing-cert", no_argument, nullptr, OPTION_USE_SOFTWARE_SIGNING_CERT},
    {nullptr, 0, nullptr, 0},
};

typedef enum {
    OPERATION_NONE,
    OPERATION_SIGN,
    OPERATION_REMOVE,
    OPERATION_VERIFY,
    OPERATION_DISPLAY,
    OPERATION_HOSTING,
    OPERATION_EDIT,
    OPERATION_VALIDATE_CONSTRAINT,
} operation;

static bool numeric_errors;

[[noreturn]] static void usage(void) {
    fputs("Usage: codesign -s identity [-fv*] [-o flags] [-r reqs] [-i ident] path ... # sign\n"
          "       codesign -v [-v*] [-R=<req string>|-R <req file path>] path|[+]pid ... # verify\n"
          "       codesign -d [options] path ... # display contents\n"
          "       codesign -h pid ... # display hosting paths\n"
          "       codesign --validate-constraint path ... # check the supplied constraint plist\n"
          "       codesign --merge-detached-certificates --input-detached-certificates path ... "
          "--output-detached-certificates path # merge detached certificate files\n",
          stderr);
    exit(2);
}

[[noreturn]] static void fatal(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void fatal(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fputc('\n', stderr);
    exit(1);
}

[[noreturn]] static void unsupported(const char *option) {
    fatal("codesign: --%s: not supported on this system", option);
}

static const char *option_name(int value) {
    for (const struct option *item = options; item->name != nullptr; ++item) {
        if (item->val == value) {
            return item->name;
        }
    }
    return "?";
}

static void report(const char *path, failure *failure) {
    const char *message = failure->detail != nullptr ? failure->detail : status_message(failure->status);
    fprintf(stderr, "%s: %s\n", path, message);
    if (failure->architecture != nullptr) {
        fprintf(stderr, "In architecture: %s\n", failure->architecture);
    }
    if (numeric_errors && failure->status < 0) {
        fprintf(stderr, "%d\n", failure->status);
    }
}

static bool read_file(const char *path, buffer *contents) {
    FILE *file = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (file == nullptr) {
        return false;
    }
    *contents = (buffer){};
    uint8_t chunk[16384];
    size_t count;
    while ((count = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        buffer_append(contents, chunk, count);
    }
    if (file != stdin) {
        fclose(file);
    }
    return true;
}

static uint32_t parse_flags(const char *text) {
    if (isdigit((unsigned char)text[0])) {
        char *end;
        unsigned long number = strtoul(text, &end, 0);
        if (*end != '\0') {
            fatal("invalid argument \"%s\"", text);
        }
        return (uint32_t)number;
    }
    uint32_t flags = 0;
    char *copy = strdup(text);
    char *rest = copy;
    for (char *word = strsep(&rest, ","); word != nullptr; word = strsep(&rest, ",")) {
        bool known = false;
        for (const flag_name *item = flag_names; item->name != nullptr; ++item) {
            if (item->signable && strncmp(item->name, word, strlen(word)) == 0) {
                flags |= item->value;
                known = true;
                break;
            }
        }
        if (!known) {
            fatal("invalid argument \"%s\"", word);
        }
    }
    free(copy);
    return flags;
}

static const struct {
    const char *name;
    uint32_t type;
} digest_names[] = {
    {"sha1", CS_HASHTYPE_SHA1},
    {"sha256", CS_HASHTYPE_SHA256},
    {"sha256T", CS_HASHTYPE_SHA256_TRUNCATED},
    {"sha384", CS_HASHTYPE_SHA384},
};

static uint32_t parse_digests(const char *text) {
    uint32_t digests = 0;
    char *copy = strdup(text);
    char *rest = copy;
    for (char *word = strsep(&rest, ","); word != nullptr; word = strsep(&rest, ",")) {
        int found = -1;
        for (size_t index = 0; index < sizeof(digest_names) / sizeof(digest_names[0]); ++index) {
            if (strcmp(digest_names[index].name, word) == 0) {
                found = (int)index;
                break;
            }
        }
        for (size_t index = 0; found < 0 && index < sizeof(digest_names) / sizeof(digest_names[0]); ++index) {
            if (strncmp(digest_names[index].name, word, strlen(word)) != 0) {
                continue;
            }
            for (size_t other = index + 1; other < sizeof(digest_names) / sizeof(digest_names[0]); ++other) {
                if (strncmp(digest_names[other].name, word, strlen(word)) == 0) {
                    fatal("%s: ambiguous hash specification (%s or %s)", word, digest_names[index].name,
                          digest_names[other].name);
                }
            }
            found = (int)index;
        }
        if (found < 0) {
            fatal("%s: unknown hash specification", word);
        }
        digests |= 1u << digest_names[found].type;
    }
    free(copy);
    if (digests == 1u << CS_HASHTYPE_SHA1) {
        fatal("error: signing with only SHA1 not allowed. Please remove `sha1` from the `--digest-algorithm` code "
              "signing flag.");
    }
    if (digests & (1u << CS_HASHTYPE_SHA1)) {
        fputs("warning: signing with SHA1 will be deprecated soon. Please remove `sha1` from the "
              "`--digest-algorithm=sha1` code signing flag.\n",
              stderr);
    }
    return digests;
}

static const struct {
    const char *name;
    uint32_t value;
} preserve_names[] = {
    {"identifier", PRESERVE_IDENTIFIER},
    {"requirements", PRESERVE_REQUIREMENTS},
    {"entitlements", PRESERVE_ENTITLEMENTS},
    {"resource-rules", PRESERVE_RESOURCE_RULES},
    {"flags", PRESERVE_FLAGS},
    {"team-identifier", PRESERVE_TEAM_IDENTIFIER},
    {"pre-encrypt-hashes", PRESERVE_PRE_ENCRYPT_HASHES},
    {"runtime", PRESERVE_RUNTIME},
    {"launch-constraints", PRESERVE_LAUNCH_CONSTRAINTS},
    {"library-constraints", PRESERVE_LIBRARY_CONSTRAINTS},
};

static uint32_t parse_preserve(const char *text) {
    if (text == nullptr) {
        fputs("warning: default usage of --preserve-metadata implies \"resource-rules\" (deprecated in Mac OS X >= "
              "10.10)!\n",
              stderr);
        return PRESERVE_IDENTIFIER | PRESERVE_REQUIREMENTS | PRESERVE_ENTITLEMENTS | PRESERVE_RESOURCE_RULES |
               PRESERVE_FLAGS;
    }
    uint32_t preserve = 0;
    char *copy = strdup(text);
    char *rest = copy;
    for (char *word = strsep(&rest, ","); word != nullptr; word = strsep(&rest, ",")) {
        if (word[0] == '\0') {
            continue;
        }
        bool known = false;
        for (size_t index = 0; index < sizeof(preserve_names) / sizeof(preserve_names[0]); ++index) {
            if (strcmp(preserve_names[index].name, word) == 0) {
                preserve |= preserve_names[index].value;
                known = true;
            }
        }
        if (!known) {
            fatal("invalid argument \"%s\"", word);
        }
        if (strcmp(word, "resource-rules") == 0) {
            fputs("warning: usage of --preserve-metadata with option \"resource-rules\" (deprecated in Mac OS X >= "
                  "10.10)!\n",
                  stderr);
        }
    }
    free(copy);
    return preserve;
}

static bool parse_architecture(const char *name, cpu_type_t *type, cpu_subtype_t *subtype) {
    if (__builtin_available(macOS 13.0, iOS 16.0, *)) {
        return macho_cpu_type_for_arch_name(name, type, subtype);
    }
    const NXArchInfo *info = NXGetArchInfoFromName(name);
    if (info == nullptr) {
        return false;
    }
    *type = info->cputype;
    *subtype = info->cpusubtype;
    return true;
}

// The entitlements file, turned into the blob codesign embeds.
static void read_entitlements(const char *path, buffer *blob) {
    buffer contents;
    if (!read_file(path, &contents)) {
        fatal("%s: cannot read entitlement data", path);
    }
    if (contents.size == 0) {
        fatal("The entitlements file is empty");
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, contents.data, (CFIndex)contents.size);
    CFPropertyListRef list =
        CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(data);
    *blob = (buffer){};
    if (list == nullptr) {
        if (contents.size < 8 || read_be32(contents.data) != CSMAGIC_EMBEDDED_ENTITLEMENTS) {
            fprintf(stderr, "%s: unrecognized blob type (accepting blindly)\n", path);
        }
        if (contents.size < 8 || read_be32(contents.data + 4) != contents.size) {
            fatal("%s: invalid length in entitlement blob", path);
        }
        buffer_append(blob, contents.data, contents.size);
        buffer_free(&contents);
        return;
    }
    CFRelease(list);
    char *error = nullptr;
    CFDictionaryRef values = entitlements_parse_xml(contents.data, contents.size, &error);
    if (values == nullptr) {
        if (error != nullptr) {
            fputs(error, stderr);
        }
        exit(1);
    }
    buffer der = {};
    bool encodable = CFGetTypeID(values) == CFDictionaryGetTypeID() && entitlements_der(values, &der);
    buffer_free(&der);
    CFRelease(values);
    if (!encodable) {
        fatal("unknown exception");
    }
    buffer_u32(blob, CSMAGIC_EMBEDDED_ENTITLEMENTS);
    buffer_u32(blob, (uint32_t)(contents.size + 8));
    buffer_append(blob, contents.data, contents.size);
    buffer_free(&contents);
}

// A compiled requirement (or requirement set) file; the requirement language itself is not compiled here.
static void read_requirement(const char *argument, uint32_t magic, buffer *blob) {
    if (argument[0] == '=') {
        fatal("codesign: requirement language text is not supported on this system; use a compiled requirement");
    }
    if (!read_file(argument, blob)) {
        fatal("%s: %s", argument, strerror(errno));
    }
    if (blob->size < 8 || read_be32(blob->data) != magic || read_be32(blob->data + 4) != blob->size) {
        fatal("codesign: %s: requirement language text is not supported on this system; use a compiled requirement",
              argument);
    }
}

static bool all_digits(const char *text) {
    if (text[0] == '+') {
        text++;
    }
    if (text[0] == '\0') {
        return false;
    }
    for (; *text != '\0'; ++text) {
        if (!isdigit((unsigned char)*text)) {
            return false;
        }
    }
    return true;
}

// codesign names running code by process ID; the guest offers no code signing state for processes.
static bool report_process(const char *target, int *result) {
    if (!all_digits(target)) {
        return false;
    }
    pid_t pid = (pid_t)strtol(target[0] == '+' ? target + 1 : target, nullptr, 10);
    if (kill(pid, 0) != 0 && errno == ESRCH) {
        fprintf(stderr, "%s: No such process\n", target);
    } else {
        fprintf(stderr, "%s: code signing state of running processes is not available on this system\n", target);
    }
    *result = 1;
    return true;
}

static void list_file(const char *list, const char *path) {
    if (list == nullptr) {
        return;
    }
    char resolved[PATH_MAX];
    const char *name = realpath(path, resolved) != nullptr ? resolved : path;
    if (strcmp(list, "-") == 0) {
        printf("%s\n", name);
        return;
    }
    FILE *file = fopen(list, "a");
    if (file != nullptr) {
        fprintf(file, "%s\n", name);
        fclose(file);
    }
}

static void dump_cms(const char *path, const char *target) {
    macho_file file;
    file_kind kind;
    struct failure ignored = {};
    if (macho_open(path, &file, &kind, &ignored) == 0 && kind == FILE_MACHO) {
        slice_signature signature;
        if (slice_signature_read(&file, &file.slices[macho_native_slice(&file)], &signature, &ignored) == 0) {
            if (signature.cms != nullptr && signature.cms->size > 8) {
                FILE *output = fopen(target, "wb");
                if (output != nullptr) {
                    fwrite(signature.cms->data + 8, 1, signature.cms->size - 8, output);
                    fclose(output);
                }
            }
            slice_signature_free(&signature);
        }
    }
    macho_close(&file);
    failure_clear(&ignored);
}

int main(int argc, char **argv) {
    operation operation = OPERATION_NONE;
    const char *identity = nullptr;
    int verbose = 0;
    bool continue_on_error = false;
    const char *file_list = nullptr;
    const char *requirements = nullptr;
    const char *test_requirement = nullptr;
    const char *entitlements = nullptr;
    const char *cms_target = nullptr;
    const char *certificates = nullptr;
    bool has_architecture = false;
    cpu_type_t cpu_type = 0;
    cpu_subtype_t cpu_subtype = 0;
    sign_options sign = {};
    verify_options verify = {.strict = true};
    display_options display = {};
    bool features = false;

    int option;
    while ((option = getopt_long(argc, argv, "a:dD:efhi:lo:P:r:R:s:v", options, nullptr)) != -1) {
        switch (option) {
        case 'a':
            if (!parse_architecture(optarg, &cpu_type, &cpu_subtype)) {
                fatal("%s: unknown architecture name", optarg);
            }
            has_architecture = true;
            break;
        case 'd':
            operation = OPERATION_DISPLAY;
            break;
        case 'e':
            operation = OPERATION_EDIT;
            break;
        case 'f':
            sign.force = true;
            break;
        case 'h':
            operation = OPERATION_HOSTING;
            break;
        case 'i':
            sign.identifier = optarg;
            break;
        case 'o':
            sign.flags = parse_flags(optarg);
            sign.flags_given = true;
            break;
        case 'P': {
            long size = atol(optarg);
            if (size != 0 && (size & (size - 1)) != 0) {
                fatal("page size must be a power of two");
            }
            sign.page_size = (size_t)size;
            sign.page_size_given = true;
            break;
        }
        case 'r':
            requirements = optarg;
            break;
        case 'R':
            test_requirement = optarg;
            break;
        case 's':
            operation = OPERATION_SIGN;
            identity = optarg;
            break;
        case 'v':
            if (optarg != nullptr) {
                verbose = atoi(optarg);
            } else {
                verbose++;
            }
            break;
        case OPTION_HELP:
            usage();
        case OPTION_VALIDATE_CONSTRAINT:
            operation = OPERATION_VALIDATE_CONSTRAINT;
            break;
        case OPTION_REMOVE_SIGNATURE:
            operation = OPERATION_REMOVE;
            break;
        case OPTION_ALL_ARCHITECTURES:
            verify.all_architectures = true;
            break;
        case OPTION_CONTINUE:
            continue_on_error = true;
            break;
        case OPTION_DEEP:
        case OPTION_IGNORE_RESOURCES:
        case OPTION_GENERATE_ENTITLEMENT_DER:
        case OPTION_SINGLE_THREADED_SIGNING:
        case OPTION_KEYCHAIN:
        case OPTION_NO_TSA_CERTS:
            // Mach-O files have no nested code or resources, signatures always carry DER entitlements, signing
            // runs on one thread, and ad-hoc signatures use no keychain or time stamp authority.
            break;
        case OPTION_DIGEST_ALGORITHM:
            sign.digests = parse_digests(optarg);
            break;
        case OPTION_DRYRUN:
            sign.dryrun = true;
            break;
        case OPTION_DUMP_CMS:
            cms_target = optarg;
            break;
        case OPTION_ENTITLEMENTS:
            entitlements = optarg;
            break;
        case OPTION_EXTRACT_CERTIFICATES:
            certificates = optarg != nullptr ? optarg : "codesign";
            break;
        case OPTION_FEATURES:
            features = true;
            break;
        case OPTION_FILE_LIST:
            file_list = optarg;
            break;
        case OPTION_FORCE_LIBRARY_ENTITLEMENTS:
            sign.force_library_entitlements = true;
            break;
        case OPTION_GENERATE_PRE_ENCRYPT_HASHES:
            sign.generate_pre_encrypt = true;
            break;
        case OPTION_NO_STRICT:
            verify.strict = false;
            verify.sideband = false;
            break;
        case OPTION_STRICT:
            verify.strict = true;
            if (optarg == nullptr || strcmp(optarg, "all") == 0 || strcmp(optarg, "sideband") == 0) {
                verify.sideband = true;
            } else if (strcmp(optarg, "symlinks") != 0) {
                fatal("invalid strict option - %s", optarg);
            }
            break;
        case OPTION_NUMERIC_ERRORS:
            numeric_errors = true;
            break;
        case OPTION_OMIT_ADHOC_FLAG:
            sign.omit_adhoc_flag = true;
            break;
        case OPTION_PLATFORM_IDENTIFIER: {
            int platform = atoi(optarg);
            if (platform < 0 || platform > 255) {
                fatal("error: %s", status_message(-67005));
            }
            sign.platform = (uint8_t)platform;
            break;
        }
        case OPTION_PREFIX:
            sign.prefix = optarg;
            break;
        case OPTION_PRESERVE_METADATA:
            sign.preserve = parse_preserve(optarg);
            break;
        case OPTION_RESOURCE_RULES:
            fputs("warning: --resource-rules has been deprecated in Mac OS X >= 10.10!\n", stderr);
            break;
        case OPTION_SIGNATURE_SIZE: {
            long size = atol(optarg);
            if (size > 0) {
                sign.signature_size = (size_t)size;
                sign.signature_size_given = true;
            }
            break;
        }
        case OPTION_SIGNING_TIME:
            if (strcmp(optarg, "none") != 0) {
                unsupported("signing-time");
            }
            break;
        case OPTION_TEAM_IDENTIFIER: {
            size_t length = strlen(optarg);
            bool good = length >= 1 && length <= 100;
            for (size_t index = 0; index < length && good; ++index) {
                good = isalnum((unsigned char)optarg[index]);
            }
            if (!good) {
                fatal("TeamIdentifier must be at least 1 and no more than %d alphanumeric characters", 100);
            }
            sign.team = optarg;
            break;
        }
        case OPTION_TIMESTAMP:
            if (optarg != nullptr && strcmp(optarg, "none") != 0 && strncmp(optarg, "http://", 7) != 0 &&
                strncmp(optarg, "https://", 8) != 0) {
                fatal("Only HTTP timestamp URLs are supported");
            }
            break;
        case OPTION_VALIDATE_PRE_ENCRYPT_HASHES:
            verify.pre_encrypt = true;
            break;
        case OPTION_RUNTIME_VERSION: {
            unsigned major = 0;
            unsigned minor = 0;
            unsigned patch = 0;
            int count = sscanf(optarg, "%u.%u.%u", &major, &minor, &patch);
            if (count < 1 || major > 0xffff || minor > 0xff || patch > 0xff) {
                fatal("error: an invalid runtime version was explicitly set");
            }
            sign.runtime_version = major << 16 | minor << 8 | patch;
            break;
        }
        case OPTION_XML:
            display.entitlements_xml = true;
            break;
        case OPTION_DER:
            display.entitlements_der = true;
            break;
        case OPTION_STRIP_DISALLOWED_XATTRS:
            sign.strip_xattrs = true;
            break;
        case OPTION_PRESERVE_AFSC:
            unsupported("preserve-afsc");
        case 'D':
        case OPTION_DETACHED_DATABASE:
            unsupported(option == 'D' ? "detached" : "detached-database");
        case 'l':
        case OPTION_BUNDLE_VERSION:
        case OPTION_CHECK_EXPIRATION:
        case OPTION_CHECK_REVOCATION:
        case OPTION_CODEDIRECTORY:
        case OPTION_EDIT_ARCH:
        case OPTION_EDIT_CMS:
        case OPTION_DESIGNATED_LWCR:
        case OPTION_FULL_METAL_JACKET:
        case OPTION_LEGACY_SIGNING:
        case OPTION_NO_LEGACY_SIGNING:
        case OPTION_NO_MACHO:
        case OPTION_PROCACTION:
        case OPTION_PROCINFO:
        case OPTION_REMOTE_SIGNING:
        case OPTION_SDKROOT:
        case OPTION_SEAL_ROOT:
        case OPTION_SIGNING_DATA:
        case OPTION_SIGNING_DYLIB:
        case OPTION_SKIP_ROOT_EXCEPTION:
        case OPTION_SKIP_VALIDATION:
        case OPTION_CHECK_NOTARIZATION:
        case OPTION_VERIFY_RESOURCE:
        case OPTION_LAUNCH_CONSTRAINT_SELF:
        case OPTION_LAUNCH_CONSTRAINT_PARENT:
        case OPTION_LAUNCH_CONSTRAINT_RESPONSIBLE:
        case OPTION_CONSTRAINT_CATEGORY:
        case OPTION_LIBRARY_CONSTRAINT:
        case OPTION_ENFORCE_CONSTRAINT_VALIDITY:
        case OPTION_SIGNATURE_SLOT:
        case OPTION_INPUT_DETACHED_CERTIFICATES:
        case OPTION_OUTPUT_DETACHED_CERTIFICATES:
        case OPTION_KEEP_ROOT_DETACHED_CERTIFICATES:
        case OPTION_MERGE_DETACHED_CERTIFICATES:
        case OPTION_USE_SOFTWARE_SIGNING_CERT:
            unsupported(option == 'l' ? "list" : option_name(option));
        case OPTION_ALLOW_TEST_EXTENSIONS:
            fprintf(stderr, "%s: unrecognized option `--allow-test-extensions'\n", getprogname());
            usage();
        default:
            usage();
        }
    }
    argc -= optind;
    argv += optind;

    if (features) {
        puts("numeric-errors");
        return 0;
    }
    if (operation == OPERATION_NONE && verbose > 0) {
        operation = OPERATION_VERIFY;
    }
    if (operation == OPERATION_NONE || argc == 0) {
        usage();
    }
    if (operation == OPERATION_SIGN && strcmp(identity, "-") != 0) {
        fatal("%s: no identity found", identity);
    }
    if ((operation == OPERATION_SIGN || operation == OPERATION_REMOVE) && has_architecture) {
        unsupported("architecture");
    }
    if (operation == OPERATION_EDIT) {
        unsupported("edit");
    }

    buffer entitlement_blob = {};
    buffer requirement_blob = {};
    buffer test_blob = {};
    if (operation == OPERATION_SIGN) {
        if (entitlements != nullptr) {
            read_entitlements(entitlements, &entitlement_blob);
            sign.entitlements = entitlement_blob.data;
            sign.entitlements_size = entitlement_blob.size;
        }
        if (requirements != nullptr) {
            read_requirement(requirements, CSMAGIC_REQUIREMENTS, &requirement_blob);
            sign.requirements = requirement_blob.data;
            sign.requirements_size = requirement_blob.size;
        }
    }
    if (test_requirement != nullptr && (operation == OPERATION_VERIFY || operation == OPERATION_DISPLAY)) {
        read_requirement(test_requirement, CSMAGIC_REQUIREMENT, &test_blob);
        verify.requirement = test_blob.data;
        verify.requirement_size = test_blob.size;
    }
    sign.verbose = verbose;
    sign.remove = operation == OPERATION_REMOVE;
    verify.verbose = verbose;
    verify.has_architecture = has_architecture;
    verify.cpu_type = cpu_type;
    verify.cpu_subtype = cpu_subtype;
    display.verbose = verbose;
    display.has_architecture = has_architecture;
    display.cpu_type = cpu_type;
    display.cpu_subtype = cpu_subtype;
    display.requirements = requirements;
    display.entitlements = entitlements;
    display.certificates = certificates;

    int result = 0;
    for (int index = 0; index < argc; ++index) {
        const char *path = argv[index];
        failure failure = {};
        int status = 0;
        bool requirement_failed = false;
        switch (operation) {
        case OPERATION_SIGN:
        case OPERATION_REMOVE:
            status = sign_path(path, &sign, &failure);
            if (status == 0) {
                list_file(file_list, path);
            }
            break;
        case OPERATION_VERIFY:
            if (report_process(path, &status)) {
                result = 1;
                if (!continue_on_error) {
                    return result;
                }
                continue;
            }
            status = verify_path(path, &verify, &failure, &requirement_failed);
            if (status == 0) {
                list_file(file_list, path);
            }
            break;
        case OPERATION_DISPLAY:
            if (report_process(path, &status)) {
                result = 1;
                if (!continue_on_error) {
                    return result;
                }
                continue;
            }
            status = display_path(path, &display, &failure);
            if (status == 0) {
                if (cms_target != nullptr) {
                    dump_cms(path, cms_target);
                }
                list_file(file_list, path);
            }
            break;
        case OPERATION_HOSTING:
            if (!report_process(path, &status)) {
                fprintf(stderr, "%s: not a dynamic code specification\n", path);
            }
            result = 1;
            if (!continue_on_error) {
                return result;
            }
            continue;
        case OPERATION_VALIDATE_CONSTRAINT: {
            buffer contents;
            CFPropertyListRef list = nullptr;
            if (read_file(path, &contents)) {
                CFDataRef data = CFDataCreate(kCFAllocatorDefault, contents.data, (CFIndex)contents.size);
                list = CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr,
                                                    nullptr);
                CFRelease(data);
                buffer_free(&contents);
            }
            if (list == nullptr || CFGetTypeID(list) != CFDictionaryGetTypeID()) {
                fprintf(stderr, "Error reading constraint from %s\n", path);
            } else {
                fprintf(stderr, "%s: validating lightweight code requirements is not supported on this system\n",
                        path);
            }
            if (list != nullptr) {
                CFRelease(list);
            }
            result = 1;
            if (!continue_on_error) {
                return result;
            }
            continue;
        }
        default:
            usage();
        }
        if (status != 0) {
            report(path, &failure);
            result = 1;
        } else if (requirement_failed && result == 0) {
            result = 3;
        }
        failure_clear(&failure);
        if (result != 0 && !continue_on_error) {
            break;
        }
    }
    buffer_free(&entitlement_blob);
    buffer_free(&requirement_blob);
    buffer_free(&test_blob);
    return result;
}
