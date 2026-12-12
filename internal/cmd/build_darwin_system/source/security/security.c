#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>

#define SHOW_USAGE_MESSAGE 2
#define MAX_LINE_LEN 4096
#define MAX_ARGS 32

#define ANSI_RED "\x1b[31m"
#define ANSI_GREEN "\x1b[32m"
#define ANSI_RESET "\x1b[0m"

typedef int (*command_function)(int argc, char **argv);

typedef struct {
    const char *name;
    command_function function;
    const char *usage;
    const char *help;
} command;

static const char *prompt_string = "security> ";
static bool do_quiet = false;
static bool do_verbose = false;

static void sec_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void sec_error(const char *format, ...) {
    fprintf(stderr, "%s: ", getprogname());
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fputc('\n', stderr);
}

static int unsupported(const char *name, const char *mode) {
    sec_error("%s%s%s: not supported on this system", name, mode != nullptr ? " " : "", mode != nullptr ? mode : "");
    return EX_UNAVAILABLE;
}

/* Policy check names reported by SecTrust and the CSSM result codes the macOS
   SecTrustGetCssmResultCode bridge maps them to (SecPolicyChecks.list). */
static const struct {
    const char *check;
    OSStatus code;
} policy_check_codes[] = {
    {"SSLHostname", (OSStatus)0x80012400},
    {"Email", (OSStatus)0x80012418},
    {"TemporalValidity", (OSStatus)0x8001210A},
    {"ValidLeaf", (OSStatus)0x8001210A},
    {"WeakKeySize", (OSStatus)0x80012115},
    {"WeakSignature", (OSStatus)0x80010955},
    {"KeyUsage", (OSStatus)0x80012406},
    {"ExtendedKeyUsage", (OSStatus)0x80012407},
    {"SubjectCommonName", (OSStatus)0x8001243B},
    {"SubjectCommonNamePrefix", (OSStatus)0x8001243B},
    {"SubjectCommonNameTEST", (OSStatus)0x8001243B},
    {"SubjectOrganization", (OSStatus)0x8001243B},
    {"SubjectOrganizationalUnit", (OSStatus)0x8001243B},
    {"NotValidBefore", (OSStatus)0x8001210B},
    {"EAPTrustedServerNames", (OSStatus)0x80012400},
    {"LeafMarkerOid", (OSStatus)0x80012439},
    {"LeafMarkerOidWithoutValueCheck", (OSStatus)0x80012439},
    {"LeafMarkersProdAndQA", (OSStatus)0x80012439},
    {"BlackListedLeaf", (OSStatus)0x8001210C},
    {"GrayListedLeaf", (OSStatus)0x8001212A},
    {"LeafSPKISHA256", (OSStatus)0x8001243D},
    {"NotCA", (OSStatus)0x80012116},
    {"MarkRepresentation", (OSStatus)0x80010846},
    {"URI", (OSStatus)0x80012400},
    {"IssuerCommonName", (OSStatus)0x8001243B},
    {"IssuerCommonNamePrefix", (OSStatus)0x8001243B},
    {"BasicConstraints", (OSStatus)0x80012402},
    {"BasicConstraintsCA", (OSStatus)0x80012403},
    {"BasicConstraintsPathLen", (OSStatus)0x80012409},
    {"IntermediateSPKISHA256", (OSStatus)0x8001243B},
    {"IntermediateEKU", (OSStatus)0x80012407},
    {"IntermediateMarkerOid", (OSStatus)0x80012439},
    {"IntermediateMarkerOidWithoutValueCheck", (OSStatus)0x80012439},
    {"IntermediateOrganization", (OSStatus)0x8001243B},
    {"IntermediateCountry", (OSStatus)0x8001243B},
    {"AnchorSHA256", (OSStatus)0x8001243C},
    {"AnchorTrusted", (OSStatus)0x8001212A},
    {"MissingIntermediate", (OSStatus)0x8001212A},
    {"AnchorApple", (OSStatus)0x8001243C},
    {"CAspkiSHA256", (OSStatus)0x8001243C},
    {"RootMarkerOid", (OSStatus)0x80012439},
    {"NonEmptySubject", (OSStatus)0x80012437},
    {"IdLinkage", (OSStatus)0x80012404},
    {"KeySize", (OSStatus)0x80010918},
    {"SignatureHashAlgorithms", (OSStatus)0x80010913},
    {"CertificatePolicy", (OSStatus)0x80012439},
    {"ValidRoot", (OSStatus)0x8001210A},
    {"CriticalExtensions", (OSStatus)0x80012401},
    {"ChainLength", (OSStatus)0x80012409},
    {"BasicCertificateProcessing", (OSStatus)0x80012115},
    {"NameConstraints", (OSStatus)0x80012115},
    {"PolicyConstraints", (OSStatus)0x80012115},
    {"GrayListedKey", (OSStatus)0x8001212A},
    {"BlackListedKey", (OSStatus)0x8001210C},
    {"UsageConstraints", (OSStatus)0x80012436},
    {"SystemTrustedWeakHash", (OSStatus)0x80010955},
    {"SystemTrustedWeakKey", (OSStatus)0x80010918},
    {"PinningRequired", (OSStatus)0x8001243C},
    {"Revocation", (OSStatus)0x8001210C},
    {"RevocationResponseRequired", (OSStatus)0x80012423},
    {"CTRequired", (OSStatus)0x8001212A},
    {"SystemTrustedCTRequired", (OSStatus)0x80012114},
    {"IssuerPolicyConstraints", (OSStatus)0x80012120},
    {"IssuerNameConstraints", (OSStatus)0x8001211F},
    {"ValidityPeriodMaximums", (OSStatus)0x8001210D},
    {"SystemTrustValidityPeriod", (OSStatus)0x8001210D},
    {"OtherTrustValidityPeriod", (OSStatus)0x8001210D},
    {"ServerAuthEKU", (OSStatus)0x80012407},
    {"EmailProtectionEKU", (OSStatus)0x80012407},
    {"SinglePurposeChainEKU", (OSStatus)0x80012407},
    {"UnparseableExtension", (OSStatus)0x80012410},
    {"NonTlsCTRequired", (OSStatus)0x80012114},
    {"DuplicateExtension", (OSStatus)0x80012410},
    {"QWAC", (OSStatus)0x8001243B},
};

/* macOS cssmErrorString text for those codes; iOS ships no strings for them. */
static const struct {
    OSStatus code;
    const char *message;
} cssm_messages[] = {
    {(OSStatus)0x80010846, "CSSMERR_CSP_INVALID_DATA"},
    {(OSStatus)0x80010913, "CSSMERR_CSP_ALGID_MISMATCH"},
    {(OSStatus)0x80010918, "CSSMERR_CSP_UNSUPPORTED_KEY_SIZE"},
    {(OSStatus)0x80010955, "CSSMERR_CSP_INVALID_DIGEST_ALGORITHM"},
    {(OSStatus)0x8001210A, "CSSMERR_TP_CERT_EXPIRED"},
    {(OSStatus)0x8001210B, "CSSMERR_TP_CERT_NOT_VALID_YET"},
    {(OSStatus)0x8001210C, "CSSMERR_TP_CERT_REVOKED"},
    {(OSStatus)0x8001210D, "CSSMERR_TP_CERT_SUSPENDED"},
    {(OSStatus)0x80012114, "CSSMERR_TP_VERIFY_ACTION_FAILED"},
    {(OSStatus)0x80012115, "CSSMERR_TP_INVALID_CERTIFICATE"},
    {(OSStatus)0x80012116, "CSSMERR_TP_INVALID_CERT_AUTHORITY"},
    {(OSStatus)0x8001211F, "CSSMERR_TP_INVALID_NAME"},
    {(OSStatus)0x80012120, "CSSMERR_TP_INVALID_POLICY_IDENTIFIERS"},
    {(OSStatus)0x8001212A, "CSSMERR_TP_NOT_TRUSTED"},
    {(OSStatus)0x80012400, "Host name mismatch"},
    {(OSStatus)0x80012401, "Non-understood extension with Critical flag true"},
    {(OSStatus)0x80012402, "Basic Constraints extension required per policy, but not present"},
    {(OSStatus)0x80012403, "Invalid BasicConstraints.CA"},
    {(OSStatus)0x80012404, "Invalid Authority Key ID"},
    {(OSStatus)0x80012406, "Invalid Key Usage for policy"},
    {(OSStatus)0x80012407, "Invalid Extended Key Usage for policy"},
    {(OSStatus)0x80012409, "PathLengthConstraint exceeded"},
    {(OSStatus)0x80012410, "Unknown critical cert extension"},
    {(OSStatus)0x80012418, "S/MIME Email address mismatch"},
    {(OSStatus)0x80012423, "revocation check not successful for each cert"},
    {(OSStatus)0x80012436, "Trust Setting: deny"},
    {(OSStatus)0x80012437, "Invalid empty SubjectName"},
    {(OSStatus)0x80012439, "Missing required extension"},
    {(OSStatus)0x8001243B, "Required name or identifier not present"},
    {(OSStatus)0x8001243C, "Certificate authority pinning mismatch"},
    {(OSStatus)0x8001243D, "Leaf pinning mismatch"},
};

static const char *error_string(OSStatus status) {
    for (size_t index = 0; index < sizeof(cssm_messages) / sizeof(cssm_messages[0]); index++) {
        if (cssm_messages[index].code == status) {
            return cssm_messages[index].message;
        }
    }
    static char text[1024];
    CFStringRef message = SecCopyErrorMessageString(status, nullptr);
    if (message == nullptr || !CFStringGetCString(message, text, sizeof(text), kCFStringEncodingUTF8)) {
        snprintf(text, sizeof(text), "unknown error %ld=%lx", (long)status, (long)status);
    }
    if (message != nullptr) {
        CFRelease(message);
    }
    return text;
}

static void sec_perror(const char *message, OSStatus status) {
    sec_error("%s: %s", message, error_string(status));
}

static void cssm_perror(const char *how, OSStatus status) {
    fprintf(stderr, "%s: %s\n", how, error_string(status));
}

static int read_file(const char *path, unsigned char **bytes, size_t *length) {
    *bytes = nullptr;
    *length = 0;
    int descriptor = open(path, O_RDONLY);
    if (descriptor == -1) {
        return errno;
    }
    struct stat status;
    int result = fstat(descriptor, &status);
    if (result == 0 && status.st_size > (off_t)((UINT32_MAX >> 1) - 1)) {
        result = EFBIG;
    } else if (result == 0) {
        size_t size = (size_t)status.st_size;
        unsigned char *buffer = malloc(size);
        if (read(descriptor, buffer, size) != (ssize_t)size) {
            free(buffer);
            fputs("readFile: short read\n", stderr);
            result = EIO;
        } else {
            *bytes = buffer;
            *length = size;
        }
    }
    close(descriptor);
    return result;
}

static unsigned char base64_value(unsigned char character) {
    if (character >= 'A' && character <= 'Z') {
        return (unsigned char)(character - 'A');
    }
    if (character >= 'a' && character <= 'z') {
        return (unsigned char)(character - 'a' + 26);
    }
    if (character >= '0' && character <= '9') {
        return (unsigned char)(character - '0' + 52);
    }
    if (character == '+') {
        return 62;
    }
    if (character == '/') {
        return 63;
    }
    return 0x80;
}

static unsigned char *base64_decode(const unsigned char *input, size_t length, size_t *output_length) {
    unsigned char *clean = malloc(length + 1);
    size_t count = 0;
    for (size_t index = 0; index < length; index++) {
        unsigned char character = input[index];
        if (character != '\n' && character != '\r' && character != ' ' && character != '\t' && character != '\0') {
            clean[count++] = character;
        }
    }
    if ((count & 3) != 0 || count == 0) {
        free(clean);
        return nullptr;
    }
    clean[count] = '\0';
    unsigned char *output = malloc(count / 4 * 3);
    size_t produced = 0;
    const unsigned char *cursor = clean;
    size_t remaining = count;
    while (remaining > 0) {
        unsigned char c1, c2, c3 = 0, c4 = 0;
        unsigned produce;
        if (*cursor & 0x80 || (c1 = base64_value(*cursor)) & 0x80) {
            goto fail;
        }
        cursor++;
        remaining--;
        if (*cursor & 0x80 || (c2 = base64_value(*cursor)) & 0x80) {
            goto fail;
        }
        cursor++;
        remaining--;
        if (*cursor == '=') {
            produce = 1;
            if (c2 & 0xf) {
                goto fail;
            }
            cursor++;
            remaining--;
            if (*cursor != '=') {
                goto fail;
            }
            cursor++;
            remaining--;
            if (remaining > 0) {
                goto fail;
            }
        } else if (*cursor & 0x80 || (c3 = base64_value(*cursor)) & 0x80) {
            goto fail;
        } else {
            cursor++;
            remaining--;
            if (*cursor == '=') {
                produce = 2;
                if (c3 & 3) {
                    goto fail;
                }
            } else if (*cursor & 0x80 || (c4 = base64_value(*cursor)) & 0x80) {
                goto fail;
            } else {
                produce = 3;
            }
            cursor++;
            remaining--;
        }
        output[produced++] = (unsigned char)(c1 << 2 | c2 >> 4);
        if (produce > 1) {
            output[produced++] = (unsigned char)(c2 << 4 | c3 >> 2);
            if (produce == 3) {
                output[produced++] = (unsigned char)(c3 << 6 | c4);
            }
        }
    }
    free(clean);
    *output_length = produced;
    return output;
fail:
    free(clean);
    free(output);
    return nullptr;
}

/* PEM detection and decoding of the macOS tool (security_cdsa_utils cuPem). */
static bool is_pem(const unsigned char *data, size_t length) {
    enum { scan_length = 8192 };
    for (size_t index = 0; index < length; index++) {
        if (!isprint(data[index]) && !isspace(data[index])) {
            return false;
        }
    }
    char buffer[scan_length + 1];
    size_t head = length > scan_length ? scan_length : length;
    memcpy(buffer, data, head);
    buffer[head] = '\0';
    if (strstr(buffer, "-----BEGIN ") == nullptr) {
        return false;
    }
    if (length > scan_length) {
        memcpy(buffer, data + length - scan_length, scan_length);
        buffer[scan_length] = '\0';
    }
    return strstr(buffer, "-----END ") != nullptr;
}

static int pem_decode(const unsigned char *data, size_t length, unsigned char **output, size_t *output_length) {
    char *text = malloc(length + 1);
    memcpy(text, data, length);
    text[length] = '\0';
    int result = -1;
    char *start = strstr(text, "-----");
    if (start == nullptr) {
        printf("***pemDecode: no terminator found\n");
        goto done;
    }
    char *newline = strchr(start, '\n');
    char *carriage = strchr(start, '\r');
    if (newline == nullptr && carriage == nullptr) {
        printf("***pemDecode: Bad PEM format (1)\n");
        goto done;
    }
    char *body = newline != nullptr ? newline : carriage;
    char *end = strstr(body, "-----");
    if (end == nullptr) {
        printf("***pemDecode: Bad PEM format (2)\n");
        goto done;
    }
    *output = base64_decode((const unsigned char *)body, (size_t)(end - body), output_length);
    if (*output == nullptr) {
        printf("Bad PEM format (3)\n");
        goto done;
    }
    result = 0;
done:
    free(text);
    return result;
}

static OSStatus certificate_create(const unsigned char *bytes, size_t length, SecCertificateRef *certificate) {
    *certificate = nullptr;
    if (bytes == nullptr || length == 0) {
        return errSecParam;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, bytes, (CFIndex)(length & 0xffffffffUL));
    *certificate = SecCertificateCreateWithData(kCFAllocatorDefault, data);
    CFRelease(data);
    return *certificate != nullptr ? errSecSuccess : errSecUnknownFormat;
}

static int read_cert_file(const char *path, SecCertificateRef *certificate) {
    unsigned char *bytes;
    size_t length;
    if (read_file(path, &bytes, &length) != 0) {
        printf("***Error reading file %s\n", path);
        return -1;
    }
    unsigned char *decoded = nullptr;
    size_t decoded_length = 0;
    OSStatus status;
    if (is_pem(bytes, length)) {
        if (pem_decode(bytes, length, &decoded, &decoded_length) != 0) {
            fprintf(stderr, "Error decoding cert file %s\n", path);
            free(bytes);
            return -1;
        }
        status = certificate_create(decoded, decoded_length, certificate);
    } else {
        status = certificate_create(bytes, length, certificate);
    }
    free(bytes);
    free(decoded);
    if (status != errSecSuccess) {
        cssm_perror("SecCertificateCreateFromData", status);
        return -1;
    }
    return 0;
}

static size_t base64_encoded_length(size_t length) {
    size_t characters = (length + 2) / 3 * 4;
    size_t lines = (characters + 63) / 64;
    return characters + (lines > 1 ? 2 * (lines - 1) : 0);
}

static void base64_encode(const unsigned char *input, size_t length, char *output) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t column = 0;
    for (size_t index = 0; index < length; index += 3) {
        if (column == 64) {
            *output++ = '\r';
            *output++ = '\n';
            column = 0;
        }
        uint32_t group = (uint32_t)input[index] << 16;
        if (index + 1 < length) {
            group |= (uint32_t)input[index + 1] << 8;
        }
        if (index + 2 < length) {
            group |= input[index + 2];
        }
        *output++ = alphabet[group >> 18 & 0x3f];
        *output++ = alphabet[group >> 12 & 0x3f];
        *output++ = index + 1 < length ? alphabet[group >> 6 & 0x3f] : '=';
        *output++ = index + 2 < length ? alphabet[group & 0x3f] : '=';
        column += 4;
    }
}

static void print_buffer_pem(FILE *stream, const char *name, CFDataRef data) {
    size_t length = (size_t)CFDataGetLength(data);
    size_t encoded_length = base64_encoded_length(length);
    /* The macOS tool sizes this buffer one byte short, so its output ends in
       "-----END <name>-----" followed by a NUL byte instead of a newline. */
    size_t buffer_length = 33 + 2 * strlen(name) + encoded_length;
    char *buffer = malloc(buffer_length);
    char *cursor = buffer + snprintf(buffer, buffer_length, "-----BEGIN %s-----\n", name);
    base64_encode(CFDataGetBytePtr(data), length, cursor);
    cursor += encoded_length;
    cursor += snprintf(cursor, buffer_length - (size_t)(cursor - buffer), "\n-----END %s-----\n", name);
    fwrite(buffer, 1, (size_t)(cursor - buffer), stream);
    fflush(stream);
    free(buffer);
}

static bool der_element(const unsigned char **cursor, const unsigned char *end, unsigned char *tag,
                        const unsigned char **content, size_t *length) {
    const unsigned char *position = *cursor;
    if (end - position < 2) {
        return false;
    }
    *tag = *position++;
    size_t size = *position++;
    if (size & 0x80) {
        size_t octets = size & 0x7f;
        if (octets == 0 || octets > sizeof(size_t) || (size_t)(end - position) < octets) {
            return false;
        }
        size = 0;
        while (octets-- > 0) {
            size = size << 8 | *position++;
        }
    }
    if ((size_t)(end - position) < size) {
        return false;
    }
    *content = position;
    *length = size;
    *cursor = position + size;
    return true;
}

static bool der_digits(const unsigned char *text, size_t count, int *value) {
    *value = 0;
    for (size_t index = 0; index < count; index++) {
        if (!isdigit(text[index])) {
            return false;
        }
        *value = *value * 10 + (text[index] - '0');
    }
    return true;
}

static bool der_time(unsigned char tag, const unsigned char *text, size_t length, CFAbsoluteTime *time) {
    struct tm parts = {};
    size_t year_digits = tag == 0x17 ? 2 : 4;
    if ((tag != 0x17 && tag != 0x18) || length < year_digits + 11 || text[length - 1] != 'Z') {
        return false;
    }
    int year, month, day, hour, minute, second;
    if (!der_digits(text, year_digits, &year) || !der_digits(text + year_digits, 2, &month) ||
        !der_digits(text + year_digits + 2, 2, &day) || !der_digits(text + year_digits + 4, 2, &hour) ||
        !der_digits(text + year_digits + 6, 2, &minute) || !der_digits(text + year_digits + 8, 2, &second)) {
        return false;
    }
    if (tag == 0x17) {
        year += year < 50 ? 2000 : 1900;
    }
    parts.tm_year = year - 1900;
    parts.tm_mon = month - 1;
    parts.tm_mday = day;
    parts.tm_hour = hour;
    parts.tm_min = minute;
    parts.tm_sec = second;
    *time = (CFAbsoluteTime)timegm(&parts) - kCFAbsoluteTimeIntervalSince1970;
    return true;
}

static bool certificate_validity(SecCertificateRef certificate, CFAbsoluteTime *not_before, CFAbsoluteTime *not_after) {
    CFDataRef data = SecCertificateCopyData(certificate);
    const unsigned char *cursor = CFDataGetBytePtr(data);
    const unsigned char *end = cursor + CFDataGetLength(data);
    const unsigned char *content;
    size_t length;
    unsigned char tag;
    bool found = false;
    if (der_element(&cursor, end, &tag, &content, &length) && tag == 0x30) {
        cursor = content;
        end = content + length;
        if (der_element(&cursor, end, &tag, &content, &length) && tag == 0x30) {
            cursor = content;
            end = content + length;
            const unsigned char *next = cursor;
            if (der_element(&next, end, &tag, &content, &length) && tag == 0xa0) {
                cursor = next;
            }
            int skipped = 0;
            while (skipped < 3 && der_element(&cursor, end, &tag, &content, &length)) {
                skipped++;
            }
            const unsigned char *times;
            size_t times_length;
            if (skipped == 3 && der_element(&cursor, end, &tag, &times, &times_length) && tag == 0x30) {
                const unsigned char *time_end = times + times_length;
                found = der_element(&times, time_end, &tag, &content, &length) &&
                        der_time(tag, content, length, not_before) &&
                        der_element(&times, time_end, &tag, &content, &length) &&
                        der_time(tag, content, length, not_after);
            }
        }
    }
    CFRelease(data);
    return found;
}

static void print_date(CFAbsoluteTime time) {
    static const char *const months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                           "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (time == 0.0) {
        printf("<<Malformed CFDateRef>>\n");
        return;
    }
    time_t seconds = (time_t)floor(time + kCFAbsoluteTimeIntervalSince1970);
    struct tm parts;
    gmtime_r(&seconds, &parts);
    printf("%s %d, %d %02d:%02d", months[parts.tm_mon], parts.tm_mday, parts.tm_year + 1900, parts.tm_hour,
           parts.tm_min);
}

static void print_cf_string(CFStringRef string) {
    if (string == nullptr) {
        printf("<NULL>");
        return;
    }
    CFDataRef data = CFStringCreateExternalRepresentation(kCFAllocatorDefault, string, kCFStringEncodingUTF8, true);
    if (data == nullptr) {
        printf("<<string decode error>>");
        return;
    }
    const UInt8 *bytes = CFDataGetBytePtr(data);
    for (CFIndex index = 0; index < CFDataGetLength(data); index++) {
        putchar(bytes[index] == '\r' ? '\n' : bytes[index]);
    }
    CFRelease(data);
}

static char *copy_c_string(CFStringRef string) {
    if (string == nullptr) {
        return nullptr;
    }
    CFIndex size = CFStringGetMaximumSizeForEncoding(CFStringGetLength(string), kCFStringEncodingUTF8) + 1;
    char *text = malloc((size_t)size);
    if (!CFStringGetCString(string, text, size, kCFStringEncodingUTF8)) {
        text[0] = '\0';
    }
    return text;
}

static void check_obsolete_keychain(const char *name) {
    if (name == nullptr) {
        return;
    }
    if (strcmp(name, "/System/Library/Keychains/X509Anchors") == 0) {
        fprintf(stderr, "***************************************************************\n");
        fprintf(stderr, "                         WARNING\n");
        fprintf(stderr, "\n");
        fprintf(stderr, "The keychain you are accessing, X509Anchors, is no longer\n");
        fprintf(stderr, "used by Mac OS X as the system root certificate store.\n");
        fprintf(stderr, "Please read the security man page for information on the \n");
        fprintf(stderr, "add-trusted-cert command. New system root certificates should\n");
        fprintf(stderr, "be added to the Admin Trust Settings domain and to the \n");
        fprintf(stderr, "System keychain in /Library/Keychains.\n");
        fprintf(stderr, "***************************************************************\n");
    } else if (strcmp(name, "/System/Library/Keychains/X509Certificates") == 0) {
        fprintf(stderr, "***************************************************************\n");
        fprintf(stderr, "                         WARNING\n");
        fprintf(stderr, "\n");
        fprintf(stderr, "The keychain you are accessing, X509Certificates, is no longer\n");
        fprintf(stderr, "used by Mac OS X as the system intermediate certificate\n");
        fprintf(stderr, "store. New system intermediate certificates should be added\n");
        fprintf(stderr, "to the System keychain in /Library/Keychains.\n");
        fprintf(stderr, "***************************************************************\n");
    }
}

typedef enum {
    domain_user,
    domain_system,
    domain_common,
    domain_dynamic,
} preferences_domain;

static const char *const domain_names[] = {"user", "system", "common", "dynamic"};

/* SecKeychainOpen succeeds for any path; a missing file only surfaces when the
   keychain is used. Relative names are first looked up in the dynamic search list. */
static void keychain_open(const char *name) {
    check_obsolete_keychain(name);
}

static void keychain_open_all(int argc, char **argv) {
    for (int index = 0; index < argc; index++) {
        keychain_open(argv[index]);
    }
}

/* Operations on a keychain reference: a NULL reference means the default
   keychain (Keychain::optional), a named one must exist on disk. */
static OSStatus keychain_status(const char *name) {
    return name != nullptr ? errSecNoSuchKeychain : errSecNoDefaultKeychain;
}

static OSStatus default_keychain_status(preferences_domain domain) {
    return domain == domain_dynamic ? errSecInvalidPrefsDomain : errSecNoDefaultKeychain;
}

static int parse_domain(const char *name, preferences_domain *domain) {
    size_t length = strlen(name);
    for (size_t index = 0; index < sizeof(domain_names) / sizeof(domain_names[0]); index++) {
        if (strncmp(domain_names[index], name, length) == 0) {
            *domain = (preferences_domain)index;
            return 0;
        }
    }
    sec_error("Invalid domain: %s", name);
    return SHOW_USAGE_MESSAGE;
}

static int parse_fourcharcode(const char *name) {
    size_t length = name != nullptr ? strlen(name) : 0;
    if (length != 4) {
        fprintf(stderr, "Error: four-character types must be exactly 4 characters long.\n");
        if (length == 3) {
            fprintf(stderr, "(Try \"%s \" instead of \"%s\")\n", name, name);
        }
        return 1;
    }
    return 0;
}

static int parse_domain_options(int argc, char **argv, preferences_domain *domain, bool *use_domain, bool *set) {
    int option;
    while ((option = getopt(argc, argv, "d:hs")) != -1) {
        switch (option) {
        case 'd': {
            int result = parse_domain(optarg, domain);
            if (result != 0) {
                return result;
            }
            *use_domain = true;
            break;
        }
        case 's':
            *set = true;
            break;
        default:
            return SHOW_USAGE_MESSAGE;
        }
    }
    return 0;
}

static int keychain_list(int argc, char **argv) {
    preferences_domain domain = domain_user;
    bool use_domain = false;
    bool set = false;
    int result = parse_domain_options(argc, argv, &domain, &use_domain, &set);
    if (result != 0) {
        return result;
    }
    argc -= optind;
    argv += optind;
    if (set) {
        return unsupported("list-keychains", "-s");
    }
    if (argc > 0) {
        return SHOW_USAGE_MESSAGE;
    }
    return 0;
}

static int keychain_default(int argc, char **argv) {
    preferences_domain domain = domain_user;
    bool use_domain = false;
    bool set = false;
    int result = parse_domain_options(argc, argv, &domain, &use_domain, &set);
    if (result != 0) {
        return result;
    }
    argc -= optind;
    argv += optind;
    if (set) {
        if (argc > 1) {
            return SHOW_USAGE_MESSAGE;
        }
        return unsupported("default-keychain", "-s");
    }
    if (argc > 0) {
        return SHOW_USAGE_MESSAGE;
    }
    if (use_domain) {
        sec_error("SecKeychainCopyDomainDefault %s: %s", domain_names[domain], error_string(default_keychain_status(domain)));
    } else {
        sec_perror("SecKeychainCopyDefault", default_keychain_status(domain_user));
    }
    return 1;
}

static int keychain_login(int argc, char **argv) {
    preferences_domain domain = domain_user;
    bool use_domain = false;
    bool set = false;
    int result = parse_domain_options(argc, argv, &domain, &use_domain, &set);
    if (result != 0) {
        return result;
    }
    argc -= optind;
    argv += optind;
    if (set) {
        if (argc == 1) {
            keychain_open(argv[0]);
        } else if (argc > 0) {
            return SHOW_USAGE_MESSAGE;
        }
        return 1;
    }
    if (argc > 0) {
        return SHOW_USAGE_MESSAGE;
    }
    if (!use_domain) {
        sec_perror("SecKeychainCopyLogin", errSecNoSuchKeychain);
    }
    return 1;
}

static int single_keychain_argument(int argc, char **argv, const char **name) {
    if (argc == 1) {
        if (argv[0][0] == '\0') {
            return SHOW_USAGE_MESSAGE;
        }
        *name = argv[0];
    } else if (argc != 0) {
        return SHOW_USAGE_MESSAGE;
    }
    return 0;
}

static int keychain_operation(const char *operation, const char *name) {
    keychain_open(name);
    OSStatus status = keychain_status(name);
    sec_error("%s %s: %s", operation, name != nullptr ? name : "<NULL>", error_string(status));
    return status;
}

static int keychain_show_info(int argc, char **argv) {
    int option;
    while ((option = getopt(argc, argv, "s")) != -1) {
        if (option != 's') {
            return SHOW_USAGE_MESSAGE;
        }
    }
    const char *name = nullptr;
    int result = single_keychain_argument(argc - optind, argv + optind, &name);
    if (result != 0) {
        return result;
    }
    return keychain_operation("SecKeychainCopySettings", name);
}

static int keychain_lock(int argc, char **argv) {
    bool all = false;
    int option;
    while ((option = getopt(argc, argv, "ah")) != -1) {
        if (option != 'a') {
            return SHOW_USAGE_MESSAGE;
        }
        all = true;
    }
    argc -= optind;
    argv += optind;
    const char *name = nullptr;
    if (argc == 1 && !all) {
        if (argv[0][0] == '\0') {
            return SHOW_USAGE_MESSAGE;
        }
        name = argv[0];
    } else if (argc != 0) {
        return SHOW_USAGE_MESSAGE;
    }
    if (all) {
        return unsupported("lock-keychain", "-a");
    }
    return keychain_operation("SecKeychainLock", name);
}

static int keychain_unlock(int argc, char **argv) {
    char *password = nullptr;
    bool use_password = true;
    int option;
    while ((option = getopt(argc, argv, "hp:u")) != -1) {
        switch (option) {
        case 'p':
            password = optarg;
            break;
        case 'u':
            use_password = false;
            break;
        default:
            return SHOW_USAGE_MESSAGE;
        }
    }
    const char *name = nullptr;
    int result = single_keychain_argument(argc - optind, argv + optind, &name);
    if (result != 0) {
        return result;
    }
    bool prompted = false;
    if (password == nullptr && use_password) {
        char *prompt;
        asprintf(&prompt, "password to unlock %s: ", name != nullptr ? name : "default");
        password = getpass(prompt);
        free(prompt);
        if (password == nullptr) {
            return -1;
        }
        prompted = true;
    }
    result = keychain_operation("SecKeychainUnlock", name);
    if (prompted) {
        memset(password, 0, strlen(password));
    }
    return result;
}

static int keychain_set_settings(int argc, char **argv) {
    int option;
    while ((option = getopt(argc, argv, "hlt:u")) != -1) {
        if (option != 'l' && option != 't' && option != 'u') {
            return SHOW_USAGE_MESSAGE;
        }
    }
    const char *name = nullptr;
    int result = single_keychain_argument(argc - optind, argv + optind, &name);
    if (result != 0) {
        return result;
    }
    return keychain_operation("SecKeychainSetSettings", name);
}

static char *copy_password(const char *prompt) {
    char *password = getpass(prompt);
    if (password == nullptr) {
        return nullptr;
    }
    char *copy = strdup(password);
    memset(password, 0, strlen(password));
    return copy;
}

static void free_password(char *password) {
    if (password != nullptr) {
        memset(password, 0, strlen(password));
        free(password);
    }
}

static int keychain_set_password(int argc, char **argv) {
    const char *old_password = nullptr;
    const char *new_password = nullptr;
    int option;
    while ((option = getopt(argc, argv, "ho:p:")) != -1) {
        switch (option) {
        case 'o':
            old_password = optarg;
            break;
        case 'p':
            new_password = optarg;
            break;
        default:
            return SHOW_USAGE_MESSAGE;
        }
    }
    const char *name = nullptr;
    int result = single_keychain_argument(argc - optind, argv + optind, &name);
    if (result != 0) {
        return result;
    }
    keychain_open(name);
    char *old_buffer = nullptr;
    char *new_buffer = nullptr;
    if (old_password == nullptr) {
        old_buffer = copy_password("Old Password: ");
        old_password = old_buffer;
    }
    if (new_password == nullptr) {
        new_buffer = copy_password("New Password: ");
        char *confirm = copy_password("Retype New Password: ");
        if (confirm != nullptr && new_buffer != nullptr && strcmp(confirm, new_buffer) == 0) {
            new_password = new_buffer;
        }
        free_password(confirm);
    }
    if (old_password == nullptr || new_password == nullptr) {
        sec_error("try again");
        result = 1;
    } else {
        result = keychain_status(name);
        sec_error("error changing password for \"%s\": %s", name != nullptr ? name : "<NULL>", error_string(result));
    }
    free_password(old_buffer);
    free_password(new_buffer);
    return result;
}

static int keychain_dump(int argc, char **argv) {
    const char *output_name = nullptr;
    int option;
    while ((option = getopt(argc, argv, "adhiro:")) != -1) {
        switch (option) {
        case 'a':
        case 'd':
        case 'i':
        case 'r':
            break;
        case 'o':
            output_name = optarg;
            break;
        default:
            return SHOW_USAGE_MESSAGE;
        }
    }
    keychain_open_all(argc - optind, argv + optind);
    if (output_name != nullptr) {
        FILE *output = fopen(output_name, "w");
        if (output == nullptr) {
            sec_error("%s: %s", output_name, strerror(errno));
            return 1;
        }
        fclose(output);
    }
    return 0;
}

static int keychain_add_certificates(int argc, char **argv) {
    const char *name = nullptr;
    int option;
    while ((option = getopt(argc, argv, "hk:")) != -1) {
        if (option != 'k' || optarg[0] == '\0') {
            return SHOW_USAGE_MESSAGE;
        }
        name = optarg;
    }
    argc -= optind;
    argv += optind;
    if (argc == 0) {
        return SHOW_USAGE_MESSAGE;
    }
    if (name != nullptr) {
        keychain_open(name);
    }
    for (int index = 0; index < argc; index++) {
        SecCertificateRef certificate;
        if (read_cert_file(argv[index], &certificate) != 0) {
            continue;
        }
        sec_perror("SecCertificateAddToKeychain", keychain_status(name));
        CFRelease(certificate);
    }
    return 1;
}

static int item_not_found(void) {
    sec_perror("SecKeychainSearchCopyNext", errSecItemNotFound);
    return errSecItemNotFound;
}

static int password_options(int argc, char **argv, const char *options, bool delete) {
    bool have_attribute = false;
    int option;
    while ((option = getopt(argc, argv, options)) != -1) {
        switch (option) {
        case 'c':
        case 'C':
        case 'r':
        case 't':
            if (parse_fourcharcode(optarg) != 0) {
                return 1;
            }
            have_attribute = true;
            break;
        case 'P':
            have_attribute = have_attribute || (uint16_t)atoi(optarg) != 0;
            break;
        case 'g':
        case 'w':
            break;
        case 'a':
        case 'd':
        case 'D':
        case 'G':
        case 'j':
        case 'l':
        case 'p':
        case 's':
            have_attribute = true;
            break;
        default:
            return SHOW_USAGE_MESSAGE;
        }
    }
    keychain_open_all(argc - optind, argv + optind);
    if (delete && !have_attribute) {
        return SHOW_USAGE_MESSAGE;
    }
    return item_not_found();
}

static int keychain_find_generic_password(int argc, char **argv) {
    return password_options(argc, argv, "ha:c:C:D:G:j:l:s:wg", false);
}

static int keychain_delete_generic_password(int argc, char **argv) {
    return password_options(argc, argv, "ha:c:C:D:G:j:l:s:g", true);
}

static int keychain_find_internet_password(int argc, char **argv) {
    return password_options(argc, argv, "ha:c:C:d:D:hgj:l:p:P:r:s:wt:", false);
}

static int keychain_delete_internet_password(int argc, char **argv) {
    return password_options(argc, argv, "ha:c:C:d:D:hgj:l:p:P:r:s:t:", true);
}

static int keychain_find_certificate(int argc, char **argv) {
    const char *email = nullptr;
    bool find_all = false;
    int option;
    while ((option = getopt(argc, argv, "hac:e:mpZ")) != -1) {
        switch (option) {
        case 'a':
            find_all = true;
            break;
        case 'e':
            email = optarg;
            break;
        case 'c':
        case 'm':
        case 'p':
        case 'Z':
            break;
        default:
            return SHOW_USAGE_MESSAGE;
        }
    }
    keychain_open_all(argc - optind, argv + optind);
    if (find_all) {
        return 0;
    }
    if (email != nullptr) {
        sec_perror("SecCertificateFindByEmail", errSecItemNotFound);
        return errSecItemNotFound;
    }
    return item_not_found();
}

static int delete_certificate(int argc, char **argv) {
    const char *name = nullptr;
    const char *hash = nullptr;
    int option;
    while ((option = getopt(argc, argv, "hc:Z:t")) != -1) {
        switch (option) {
        case 'c':
            name = optarg;
            break;
        case 'Z':
            hash = optarg;
            break;
        case 't':
            break;
        default:
            return SHOW_USAGE_MESSAGE;
        }
    }
    keychain_open_all(argc - optind, argv + optind);
    if (name == nullptr && hash == nullptr) {
        return SHOW_USAGE_MESSAGE;
    }
    fprintf(stderr, "Unable to delete certificate matching \"%s\"", name != nullptr ? name : hash);
    return 1;
}

static const struct {
    const char *option;
    const char *title;
    bool system;
} identity_policies[] = {
    {"ssl-client", "SSL (client)", false},
    {"ssl-server", "SSL (server)", false},
    {"smime", "S/MIME", false},
    {"eap", "EAP", false},
    {"ipsec", "IPsec", false},
    {"ichat", "iChat", false},
    {"codesigning", "Code Signing", false},
    {"basic", "X.509 Basic", false},
    {"sys-default", "System default identity", true},
    {"sys-kerberos-kdc", "System Kerberos KDC identity", true},
    {"appleID", "AppleID Sharing", false},
    {"macappstore", "Mac App Store Receipt", false},
};

enum { identity_policy_basic = 7 };

static int keychain_find_identity(int argc, char **argv) {
    unsigned policies = 0;
    const char *name = nullptr;
    bool valid_only = false;
    int option;
    while ((option = getopt(argc, argv, "hp:s:v")) != -1) {
        switch (option) {
        case 'p': {
            size_t index = 0;
            size_t count = sizeof(identity_policies) / sizeof(identity_policies[0]);
            while (index < count && strcmp(optarg, identity_policies[index].option) != 0) {
                index++;
            }
            if (index == count) {
                return SHOW_USAGE_MESSAGE;
            }
            policies |= 1U << index;
            break;
        }
        case 's':
            name = optarg;
            break;
        case 'v':
            valid_only = true;
            break;
        default:
            return SHOW_USAGE_MESSAGE;
        }
    }
    if (policies == 0) {
        policies = 1U << identity_policy_basic;
    }
    keychain_open_all(argc - optind, argv + optind);
    if (name != nullptr) {
        printf("Looking for identities matching \"%s\"\n", name);
    }
    for (size_t index = 0; index < sizeof(identity_policies) / sizeof(identity_policies[0]); index++) {
        if ((policies & 1U << index) == 0) {
            continue;
        }
        if (identity_policies[index].system) {
            printf("\n  %s\n", identity_policies[index].title);
            continue;
        }
        if (!valid_only) {
            printf("\nPolicy: %s\n", identity_policies[index].title);
            printf("  Matching identities\n");
            printf("     0 identities found\n\n");
            printf("  Valid identities only\n");
        }
        printf("     0 valid identities found\n");
    }
    return 0;
}

static const struct {
    const char *name;
    const char *oid;
    bool properties;
    bool tls;
} trust_policies[] = {
    {"ssl", "1.2.840.113635.100.1.3", true, true},
    {"smime", "1.2.840.113635.100.1.8", true, false},
    {"codeSign", "1.2.840.113635.100.1.16", false, false},
    {"IPSec", "1.2.840.113635.100.1.11", false, true},
    {"basic", "1.2.840.113635.100.1.2", false, false},
    {"swUpdate", "1.2.840.113635.100.1.10", false, false},
    {"pkgSign", "1.2.840.113635.100.1.17", false, false},
    {"eap", "1.2.840.113635.100.1.9", true, true},
    {"macappstore", "1.2.840.113635.100.1.19", false, false},
    {"appleID", "1.2.840.113635.100.1.18", true, false},
    {"timestamping", "1.2.840.113635.100.1.20", false, false},
};

enum { trust_policy_basic = 4 };

static CFOptionFlags revocation_flags(const char *option) {
    if (strcmp(option, "ocsp") == 0) {
        return kSecRevocationOCSPMethod;
    }
    if (strcmp(option, "crl") == 0) {
        fprintf(stderr, "Warning: crl option is deprecated, use ocsp\n");
        return kSecRevocationCRLMethod;
    }
    if (strcmp(option, "require") == 0) {
        return kSecRevocationRequirePositiveResponse;
    }
    if (strcmp(option, "offline") == 0) {
        return kSecRevocationNetworkAccessDisabled;
    }
    if (strcmp(option, "online") == 0) {
        /* kSecRevocationOnlineCheck from SecPolicyPriv.h. */
        return 1 << 5;
    }
    return 0;
}

static int add_cert_file(const char *path, CFMutableArrayRef *array) {
    SecCertificateRef certificate;
    if (read_cert_file(path, &certificate) != 0) {
        return -1;
    }
    if (*array == nullptr) {
        *array = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
    }
    CFArrayAppendValue(*array, certificate);
    CFRelease(certificate);
    return 0;
}

static OSStatus policy_check_code(CFStringRef check) {
    char name[64];
    if (!CFStringGetCString(check, name, sizeof(name), kCFStringEncodingUTF8)) {
        return 0;
    }
    for (size_t index = 0; index < sizeof(policy_check_codes) / sizeof(policy_check_codes[0]); index++) {
        if (strcmp(policy_check_codes[index].check, name) == 0) {
            return policy_check_codes[index].code;
        }
    }
    return 0;
}

static CFArrayRef copy_trust_details(SecTrustRef trust) {
    CFDictionaryRef result = SecTrustCopyResult(trust);
    if (result == nullptr) {
        return nullptr;
    }
    CFArrayRef details = CFDictionaryGetValue(result, CFSTR("TrustResultDetails"));
    if (details != nullptr) {
        CFRetain(details);
    }
    CFRelease(result);
    return details;
}

/* Status codes of one certificate as macOS SecTrustCopyStatusCodes reports them;
   macOS also publishes that list under the StatusCodes key of each detail. */
static CFIndex copy_status_codes(CFDictionaryRef detail, OSStatus **codes) {
    CFArrayRef published = CFDictionaryGetValue(detail, CFSTR("StatusCodes"));
    if (published != nullptr) {
        CFIndex count = CFArrayGetCount(published);
        *codes = calloc((size_t)count + 1, sizeof(OSStatus));
        for (CFIndex index = 0; index < count; index++) {
            CFNumberGetValue(CFArrayGetValueAtIndex(published, index), kCFNumberSInt32Type, &(*codes)[index]);
        }
        return count;
    }
    CFIndex count = CFDictionaryGetCount(detail);
    const void **keys = calloc((size_t)count + 1, sizeof(void *));
    CFDictionaryGetKeysAndValues(detail, keys, nullptr);
    *codes = calloc((size_t)count + 1, sizeof(OSStatus));
    for (CFIndex index = 0; index < count; index++) {
        (*codes)[index] = policy_check_code(keys[index]);
    }
    free(keys);
    return count;
}

static int cssm_result_priority(OSStatus code) {
    switch ((uint32_t)code) {
    case 0x8001210C: // CSSMERR_TP_CERT_REVOKED
    case 0x80012436: // CSSMERR_APPLETP_TRUST_SETTING_DENY
        return 1;
    case 0x80012402: // CSSMERR_APPLETP_NO_BASIC_CONSTRAINTS
    case 0x80012438: // CSSMERR_APPLETP_UNKNOWN_QUAL_CERT_STATEMENT
    case 0x80012437: // CSSMERR_APPLETP_INVALID_EMPTY_SUBJECT
    case 0x80012404: // CSSMERR_APPLETP_INVALID_AUTHORITY_ID
    case 0x80012115: // CSSMERR_TP_INVALID_CERTIFICATE
    case 0x80012401: // CSSMERR_APPLETP_UNKNOWN_CRITICAL_EXTEN
        return 2;
    case 0x8001210A: // CSSMERR_TP_CERT_EXPIRED
        return 3;
    case 0x8001212A: // CSSMERR_TP_NOT_TRUSTED
    case 0x8001242F: // CSSMERR_APPLETP_CS_BAD_CERT_CHAIN_LENGTH
        return 4;
    default:
        return 5;
    }
}

/* The single CSSM code macOS SecTrustGetCssmResultCode derives from the details:
   the first code of the most severe class, scanning the chain from the leaf. */
static OSStatus trust_cssm_result_code(SecTrustRef trust) {
    SecTrustResultType result = kSecTrustResultInvalid;
    SecTrustGetTrustResult(trust, &result);
    if (result == kSecTrustResultProceed || result == kSecTrustResultUnspecified) {
        return 0;
    }
    CFArrayRef details = copy_trust_details(trust);
    CFIndex detail_count = details != nullptr ? CFArrayGetCount(details) : 0;
    CFIndex count = SecTrustGetCertificateCount(trust);
    OSStatus code = 0;
    int priority = 0xFF;
    for (CFIndex index = 0; index < count && index < detail_count; index++) {
        OSStatus *codes;
        CFIndex code_count = copy_status_codes(CFArrayGetValueAtIndex(details, index), &codes);
        for (CFIndex code_index = 0; code_index < code_count; code_index++) {
            int current = cssm_result_priority(codes[code_index]);
            if (priority > current) {
                code = codes[code_index];
                priority = current;
            }
        }
        free(codes);
        if (priority == 1) {
            break;
        }
    }
    if (details != nullptr) {
        CFRelease(details);
    }
    return code;
}

/* The per-certificate array macOS SecTrustCopyProperties returns. */
static CFArrayRef copy_trust_properties(SecTrustRef trust) {
    CFArrayRef chain = SecTrustCopyCertificateChain(trust);
    CFIndex count = chain != nullptr ? CFArrayGetCount(chain) : 0;
    CFArrayRef details = copy_trust_details(trust);
    CFIndex detail_count = details != nullptr ? CFArrayGetCount(details) : 0;
    CFMutableArrayRef properties = CFArrayCreateMutable(kCFAllocatorDefault, count, &kCFTypeArrayCallBacks);
    for (CFIndex index = 0; index < count; index++) {
        CFMutableDictionaryRef dictionary = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFStringRef title = SecCertificateCopySubjectSummary((SecCertificateRef)CFArrayGetValueAtIndex(chain, index));
        if (title != nullptr) {
            CFDictionaryAddValue(dictionary, kSecPropertyTypeTitle, title);
            CFRelease(title);
        }
        if (index < detail_count) {
            CFDictionaryRef detail = CFArrayGetValueAtIndex(details, index);
            CFIndex key_count = CFDictionaryGetCount(detail);
            const void **keys = calloc((size_t)key_count + 1, sizeof(void *));
            const void **values = calloc((size_t)key_count + 1, sizeof(void *));
            CFDictionaryGetKeysAndValues(detail, keys, values);
            int32_t reason = 0;
            for (CFIndex key_index = 0; key_index < key_count; key_index++) {
                if (policy_check_code(keys[key_index]) == (OSStatus)0x8001210C &&
                    CFGetTypeID(values[key_index]) == CFNumberGetTypeID()) {
                    CFNumberGetValue(values[key_index], kCFNumberSInt32Type, &reason);
                }
            }
            free(keys);
            free(values);
            if (reason > 0) {
                CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &reason);
                CFDictionarySetValue(dictionary, CFSTR("TrustRevocationReason"), number);
                CFRelease(number);
            }
        }
        if (index == 0) {
            CFStringRef error = CFStringCreateWithCString(kCFAllocatorDefault, error_string(trust_cssm_result_code(trust)),
                                                          kCFStringEncodingUTF8);
            CFDictionarySetValue(dictionary, kSecPropertyTypeError, error);
            CFRelease(error);
        }
        CFArrayAppendValue(properties, dictionary);
        CFRelease(dictionary);
    }
    if (details != nullptr) {
        CFRelease(details);
    }
    if (chain != nullptr) {
        CFRelease(chain);
    }
    return properties;
}

static void print_cert_chain(SecTrustRef trust, bool print_pem) {
    CFArrayRef chain = SecTrustCopyCertificateChain(trust);
    if (chain == nullptr) {
        return;
    }
    for (CFIndex index = 0; index < CFArrayGetCount(chain); index++) {
        SecCertificateRef certificate = (SecCertificateRef)CFArrayGetValueAtIndex(chain, index);
        printf(" %ld: ", (long)index);
        CFStringRef summary = SecCertificateCopySubjectSummary(certificate);
        print_cf_string(summary);
        if (summary != nullptr) {
            CFRelease(summary);
        }
        printf("\n    ");
        CFStringRef description = CFCopyDescription(certificate);
        print_cf_string(description);
        if (description != nullptr) {
            CFRelease(description);
        }
        printf("\n");
        CFAbsoluteTime not_before;
        CFAbsoluteTime not_after;
        bool validity = certificate_validity(certificate, &not_before, &not_after);
        printf("    Not Before: ");
        if (validity) {
            print_date(not_before);
        } else {
            printf("<unknown>");
        }
        printf("\n    Not After : ");
        if (validity) {
            print_date(not_after);
        } else {
            printf("<unknown>");
        }
        printf("\n");
        if (print_pem) {
            CFDataRef data = SecCertificateCopyData(certificate);
            print_buffer_pem(stdout, "CERTIFICATE", data);
            CFRelease(data);
        }
    }
    CFRelease(chain);
}

static const struct {
    const char *key;
    const char *message;
} trust_detail_messages[] = {
    {"SSLHostname", "Host name not found in Subject Alternative Name extension"},
    {"TemporalValidity", "Certificate has expired, or is not yet valid (check date)"},
    {"KeySize", "Certificate uses a key size which is considered too weak"},
    {"SignatureHashAlgorithms", "Certificate uses a signing algorithm which is considered too weak"},
    {"KeyUsage", "The Key Usage extension does not permit this use for the certificate"},
    {"ExtendedKeyUsage", "The Extended Key Usage extension does not permit this use for the certificate"},
    {"Revocation", "Certificate has been revoked and cannot be used"},
    {"BlackListedLeaf", "Certificate has been blocked and cannot be used"},
    {"AnchorTrusted", "The root of the certificate chain is not trusted"},
    {"MissingIntermediate", "Unable to find next certificate in the chain"},
    {"NonEmptySubject", "Certificate has no subject, and SAN is missing or not marked critical"},
    {"BasicCertificateProcessing", "Certificate not standards compliant (RFC 5280|CABF Baseline Requirements)"},
    {"NameConstraints", "Certificate violates name constraints placed on issuing CA"},
    {"PolicyConstraints", "Certificate violates policy constraints placed on issuing CA"},
    {"CTRequired", "Certificate Transparency validation is required but missing"},
    {"ValidityPeriodMaximums", "Certificate exceeds maximum allowable validity period (normally 825 days)"},
    {"ServerAuthEKU", "The Extended Key Usage extension does not permit server authentication"},
    {"UnparseableExtension", "Unable to parse a standard extension (corrupt or invalid format detected)"},
};

static void print_detail_error(CFStringRef key) {
    char *name = copy_c_string(key);
    if (name[0] == '\0' || strcmp(name, "StatusCodes") == 0) {
        free(name);
        return;
    }
    const char *message = nullptr;
    for (size_t index = 0; index < sizeof(trust_detail_messages) / sizeof(trust_detail_messages[0]); index++) {
        if (strcmp(trust_detail_messages[index].key, name) == 0) {
            message = trust_detail_messages[index].message;
            break;
        }
    }
    if (message != nullptr) {
        printf(ANSI_RED "    %s [%s]" ANSI_RESET "\n", message, name);
    } else {
        printf(ANSI_RED "    [%s]" ANSI_RESET "\n", name);
    }
    free(name);
}

static void print_error_details(SecTrustRef trust) {
    CFArrayRef details = copy_trust_details(trust);
    if (details == nullptr) {
        return;
    }
    CFArrayRef properties = copy_trust_properties(trust);
    CFIndex chain_length = CFArrayGetCount(details);
    CFIndex error_count = 0;
    for (CFIndex index = 0; index < chain_length; index++) {
        error_count += CFDictionaryGetCount(CFArrayGetValueAtIndex(details, index));
    }
    if (error_count > 0) {
        printf("---\nCertificate errors\n");
        for (CFIndex index = 0; index < chain_length; index++) {
            CFDictionaryRef certificate_properties = CFArrayGetValueAtIndex(properties, index);
            char *title = copy_c_string(CFDictionaryGetValue(certificate_properties, kSecPropertyTypeTitle));
            printf(" %ld: %s\n", (long)index, title != nullptr ? title : "(null)");
            free(title);
            CFDictionaryRef detail = CFArrayGetValueAtIndex(details, index);
            CFIndex key_count = CFDictionaryGetCount(detail);
            const void **keys = calloc((size_t)key_count + 1, sizeof(void *));
            CFDictionaryGetKeysAndValues(detail, keys, nullptr);
            for (CFIndex key_index = 0; key_index < key_count; key_index++) {
                print_detail_error(keys[key_index]);
            }
            free(keys);
        }
        fflush(stdout);
    }
    CFRelease(properties);
    CFRelease(details);
}

static void print_extended_results(SecTrustRef trust) {
    CFDictionaryRef results = SecTrustCopyResult(trust);
    if (results == nullptr) {
        return;
    }
    printf("---\n");
    if (CFDictionaryGetValue(results, kSecTrustExtendedValidation) == kCFBooleanTrue) {
        char *organization = copy_c_string(CFDictionaryGetValue(results, kSecTrustOrganizationName));
        printf("Extended Validation (EV) confirmed for \"" ANSI_GREEN "%s" ANSI_RESET "\"\n",
               organization != nullptr ? organization : "(null)");
        free(organization);
    } else {
        printf("No extended validation result found\n");
    }
    if (CFDictionaryGetValue(results, kSecTrustCertificateTransparency) == kCFBooleanTrue) {
        printf("Certificate Transparency (CT) status: " ANSI_GREEN "verified" ANSI_RESET "\n");
    } else {
        printf("Certificate Transparency (CT) status: " ANSI_RED "not verified" ANSI_RESET "\n");
        printf("Unable to find at least 2 signed certificate timestamps (SCTs) from approved logs\n");
    }
    fflush(stdout);
    CFRelease(results);
}

/* The macOS tool connects over TLS when the last argument parses as an https or
   ldaps URL; a URL without a host never connects and leaves no trust to report. */
static bool network_url(const char *text, bool *has_host) {
    *has_host = false;
    if (strncmp(text, "https:", 6) != 0 && strncmp(text, "ldaps:", 6) != 0) {
        return false;
    }
    CFURLRef url = CFURLCreateWithBytes(kCFAllocatorDefault, (const UInt8 *)text, (CFIndex)strlen(text),
                                        kCFStringEncodingUTF8, nullptr);
    if (url == nullptr) {
        *has_host = true;
        return true;
    }
    CFStringRef host = CFURLCopyHostName(url);
    if (host != nullptr) {
        *has_host = true;
        CFRelease(host);
    }
    CFRelease(url);
    return true;
}

static int verify_cert(int argc, char **argv) {
    static const struct option no_long_options[] = {{}};
    CFMutableArrayRef certs = nullptr;
    CFMutableArrayRef roots = nullptr;
    CFMutableArrayRef policies = nullptr;
    CFMutableDictionaryRef properties = nullptr;
    CFStringRef policy_oid_string = nullptr;
    CFDateRef date = nullptr;
    CFErrorRef error = nullptr;
    SecPolicyRef policy_ref = nullptr;
    SecPolicyRef revocation_policy = nullptr;
    SecTrustRef trust = nullptr;
    const char *email = nullptr;
    const char *ssl_host = nullptr;
    const char *name = nullptr;
    int policy = trust_policy_basic;
    bool have_keychains = false;
    bool quiet = false;
    bool client = false;
    bool use_tls = false;
    bool print_pem = false;
    bool network_fetch = true;
    int verbose = 0;
    CFOptionFlags revocation = 0;
    int result = 0;
    OSStatus status;
    struct tm time;
    int option;

    if (argc < 2) {
        return SHOW_USAGE_MESSAGE;
    }
    optind = 1;
    while ((option = getopt_long(argc, argv, "Cc:r:p:k:e:s:d:LlNnPqR:tv", no_long_options, nullptr)) != -1) {
        switch (option) {
        case 'C':
            client = true;
            break;
        case 'c':
            if (add_cert_file(optarg, &certs) != 0) {
                result = 1;
                goto done;
            }
            break;
        case 'r':
            if (add_cert_file(optarg, &roots) != 0) {
                result = 1;
                goto done;
            }
            break;
        case 'p': {
            size_t count = sizeof(trust_policies) / sizeof(trust_policies[0]);
            policy = 0;
            while (policy < (int)count && strcmp(optarg, trust_policies[policy].name) != 0) {
                policy++;
            }
            if (policy < (int)count) {
                use_tls = use_tls || trust_policies[policy].tls;
                break;
            }
            policy = -1;
            if (policy_oid_string != nullptr) {
                CFRelease(policy_oid_string);
            }
            policy_oid_string = CFStringCreateWithCString(kCFAllocatorDefault, optarg, kCFStringEncodingUTF8);
            if (policy_oid_string == nullptr) {
                fprintf(stderr, "***unknown policy spec (%s)\n", optarg);
                result = 2;
                goto done;
            }
            break;
        }
        case 'k':
            have_keychains = true;
            break;
        case 'L':
            network_fetch = false;
            break;
        case 'l':
            break;
        case 'n': {
            char *next = argv[optind];
            if (next != nullptr && next[0] != '-') {
                name = next;
                optind++;
                break;
            }
            [[fallthrough]];
        }
        case 'N':
            if (have_keychains) {
                fprintf(stderr, "-k and -%c are mutually exclusive\n", option);
                result = 2;
                goto done;
            }
            have_keychains = true;
            break;
        case 'e':
            email = optarg;
            break;
        case 's':
            ssl_host = optarg;
            break;
        case 'q':
            quiet = true;
            break;
        case 'd':
            memset(&time, 0, sizeof(time));
            if (strptime(optarg, "%Y-%m-%d-%H:%M:%S", &time) == nullptr && strptime(optarg, "%Y-%m-%d", &time) == nullptr) {
                fprintf(stderr, "Date processing error\n");
                result = 2;
                goto done;
            }
            if (date == nullptr) {
                date = CFDateCreate(kCFAllocatorDefault, (CFAbsoluteTime)timegm(&time) - kCFAbsoluteTimeIntervalSince1970);
            }
            break;
        case 'R':
            revocation |= revocation_flags(optarg);
            break;
        case 'P':
            print_pem = true;
            break;
        case 't':
            result = unsupported("verify-cert", "-t");
            goto done;
        case 'v':
            verbose++;
            break;
        default:
            result = 2;
            goto done;
        }
    }
    if (optind != argc) {
        const char *url = argv[argc - 1];
        if (url[0] == '\0') {
            result = 2;
            goto done;
        }
        bool has_host;
        if (network_url(url, &has_host)) {
            if (has_host) {
                result = unsupported("verify-cert", url);
                goto done;
            }
            if (verbose > 0) {
                fprintf(stderr, "Unable to continue without a hostname (is URL valid?)\n");
            }
        }
        cssm_perror("SecTrustEvaluate", errSecParam);
        result = 1;
        goto done;
    }

    if (certs == nullptr) {
        if (roots == nullptr) {
            fprintf(stderr, "***No certs specified.\n");
            result = 2;
            goto done;
        }
        if (CFArrayGetCount(roots) != 1) {
            fprintf(stderr, "***Multiple roots and no certs not allowed.\n");
            result = 2;
            goto done;
        }
        certs = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
        CFArrayAppendValue(certs, CFArrayGetValueAtIndex(roots, 0));
    }

    properties = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                           &kCFTypeDictionaryValueCallBacks);
    const char *policy_name = name;
    if (policy_name == nullptr) {
        policy_name = ssl_host != nullptr ? ssl_host : email;
    }
    if (policy_name != nullptr) {
        CFStringRef string = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8 *)policy_name,
                                                     (CFIndex)strlen(policy_name), kCFStringEncodingUTF8, false);
        if (string != nullptr) {
            CFDictionarySetValue(properties, kSecPolicyName, string);
            CFRelease(string);
        }
    }
    if (client) {
        CFDictionarySetValue(properties, kSecPolicyClient, kCFBooleanTrue);
    }
    CFStringRef policy_id = policy_oid_string;
    if (policy >= 0 && trust_policies[policy].properties) {
        policy_id = CFStringCreateWithCString(kCFAllocatorDefault, trust_policies[policy].oid, kCFStringEncodingUTF8);
    } else if (policy_id != nullptr) {
        CFRetain(policy_id);
    }
    if (policy_id != nullptr) {
        policy_ref = SecPolicyCreateWithProperties(policy_id, properties);
        if (policy_ref == nullptr) {
            fprintf(stderr, "*** policy creation failed for ");
            CFShow(policy_id);
        }
        CFRelease(policy_id);
    }
    if (policy_ref == nullptr) {
        CFStringRef oid = CFStringCreateWithCString(
            kCFAllocatorDefault, trust_policies[policy >= 0 ? policy : trust_policy_basic].oid, kCFStringEncodingUTF8);
        policy_ref = SecPolicyCreateWithProperties(oid, nullptr);
        CFRelease(oid);
        if (policy_ref == nullptr) {
            cssm_perror("SecPolicySearchCopyNext", errSecPolicyNotFound);
            result = 1;
            goto done;
        }
    }

    policies = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
    CFArrayAppendValue(policies, policy_ref);
    if (revocation != 0) {
        revocation_policy = SecPolicyCreateRevocation(revocation);
        CFArrayAppendValue(policies, revocation_policy);
    }
    status = SecTrustCreateWithCertificates(certs, policies, &trust);
    if (status != errSecSuccess) {
        cssm_perror("SecTrustCreateWithCertificates", status);
        result = 1;
        goto done;
    }
    if (roots != nullptr) {
        status = SecTrustSetAnchorCertificates(trust, roots);
        if (status != errSecSuccess) {
            cssm_perror("SecTrustSetAnchorCertificates", status);
            result = 1;
            goto done;
        }
    }
    if (!network_fetch) {
        status = SecTrustSetNetworkFetchAllowed(trust, false);
        if (status != errSecSuccess) {
            cssm_perror("SecTrustSetNetworkFetchAllowed", status);
            result = 1;
            goto done;
        }
    }
    if (date != nullptr) {
        status = SecTrustSetVerifyDate(trust, date);
        if (status != errSecSuccess) {
            cssm_perror("SecTrustSetVerifyDate", status);
            result = 1;
            goto done;
        }
    }

    (void)SecTrustEvaluateWithError(trust, &error);
    SecTrustResultType trust_result;
    status = SecTrustGetTrustResult(trust, &trust_result);
    if (status != errSecSuccess) {
        cssm_perror("SecTrustEvaluate", status);
        result = 1;
        goto done;
    }
    switch (trust_result) {
    case kSecTrustResultUnspecified:
    case kSecTrustResultProceed:
        break;
    case kSecTrustResultDeny:
        if (!quiet) {
            fprintf(stderr, "SecTrustEvaluate result: kSecTrustResultDeny\n");
        }
        result = 1;
        break;
    default:
        result = 1;
        if (!quiet) {
            cssm_perror("Cert Verify Result", trust_cssm_result_code(trust));
        }
        break;
    }
    if (result == 0 && !quiet) {
        printf("...certificate verification successful.\n");
    }
    if (print_pem || verbose > 0) {
        printf("---\nCertificate chain\n");
        print_cert_chain(trust, print_pem);
    }
    if (verbose > 0) {
        print_error_details(trust);
    }
    if (use_tls) {
        print_extended_results(trust);
    }
    if (verbose > 0) {
        if (verbose > 1) {
            CFArrayRef chain_properties = copy_trust_properties(trust);
            fprintf(stderr, "---\nCertificate chain properties\n");
            CFShow(chain_properties);
            CFRelease(chain_properties);
        }
        CFDictionaryRef trust_results = SecTrustCopyResult(trust);
        if (trust_results != nullptr) {
            fprintf(stderr, "---\nTrust evaluation results\n");
            CFShow(trust_results);
            CFRelease(trust_results);
        }
        if (error != nullptr) {
            printf("---\nTrust evaluation errors\n");
            CFShow(error);
        }
    }

done:
    if (certs != nullptr) {
        CFRelease(certs);
    }
    if (roots != nullptr) {
        CFRelease(roots);
    }
    if (properties != nullptr) {
        CFRelease(properties);
    }
    if (policies != nullptr) {
        CFRelease(policies);
    }
    if (policy_oid_string != nullptr) {
        CFRelease(policy_oid_string);
    }
    if (revocation_policy != nullptr) {
        CFRelease(revocation_policy);
    }
    if (date != nullptr) {
        CFRelease(date);
    }
    if (policy_ref != nullptr) {
        CFRelease(policy_ref);
    }
    if (trust != nullptr) {
        CFRelease(trust);
    }
    if (error != nullptr) {
        CFRelease(error);
    }
    return result;
}

/* Returns 1 even when leaks succeeds, as the macOS tool does. */
static int leaks(int argc, char **argv) {
    int result = 1;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child == -1) {
        sec_error("fork: %s", strerror(errno));
        return result;
    }
    if (child == 0) {
        char **arguments = calloc((size_t)argc + 2, sizeof(char *));
        char pid_string[8];
        snprintf(pid_string, sizeof(pid_string), "%d", parent);
        arguments[0] = "/usr/bin/leaks";
        int index;
        for (index = 1; index < argc; index++) {
            arguments[index] = argv[index];
        }
        arguments[index] = pid_string;
        execv(arguments[0], arguments);
        sec_error("exec: %s", strerror(errno));
        _exit(1);
    }
    for (;;) {
        int status = 0;
        if (waitpid(child, &status, 0) == -1) {
            if (errno == EINTR) {
                continue;
            }
            sec_error("waitpid %d: %s", status, strerror(errno));
            break;
        }
        if (WIFEXITED(status)) {
            if (WEXITSTATUS(status) != 0) {
                result = 2;
                sec_error("leaks exited: %d", result);
            }
            break;
        }
        if (WIFSIGNALED(status)) {
            sec_error("leaks terminated by signal: %d", WTERMSIG(status));
            break;
        }
    }
    return result;
}

static int help(int argc, char **argv);

static const command commands[] = {
    {
        .name = "help",
        .function = help,
        .usage = "[command ...]",
        .help = "Show all commands, or show usage for a command.",
    },
    {
        .name = "list-keychains",
        .function = keychain_list,
        .usage = "[-h] [-d user|system|common|dynamic] [-s [keychain...]]\n"
                 "    -d  Use the specified preference domain\n"
                 "    -s  Set the search list to the specified keychains\n"
                 "With no parameters, display the search list.",
        .help = "Display or manipulate the keychain search list.",
    },
    {
        .name = "list-smartcards",
        .function = nullptr,
        .usage = "Display IDs of available smartcards.",
        .help = "Display available smartcards.",
    },
    {
        .name = "default-keychain",
        .function = keychain_default,
        .usage = "[-h] [-d user|system|common|dynamic] [-s [keychain]]\n"
                 "    -d  Use the specified preference domain\n"
                 "    -s  Set the default keychain to the specified keychain\n"
                 "With no parameters, display the default keychain.",
        .help = "Display or set the default keychain.",
    },
    {
        .name = "login-keychain",
        .function = keychain_login,
        .usage = "[-h] [-d user|system|common|dynamic] [-s [keychain]]\n"
                 "    -d  Use the specified preference domain\n"
                 "    -s  Set the login keychain to the specified keychain\n"
                 "With no parameters, display the login keychain.",
        .help = "Display or set the login keychain.",
    },
    {
        .name = "create-keychain",
        .function = nullptr,
        .usage = "[-hP] [-p password] [keychain...]\n"
                 "    -p  Use \"password\" as the password for the keychains being created\n"
                 "    -P  Prompt the user for a password using the SecurityAgent\n"
                 "Use of the -p option is insecure",
        .help = "Create keychains and add them to the search list.",
    },
    {
        .name = "delete-keychain",
        .function = nullptr,
        .usage = "[-h] [keychain...]",
        .help = "Delete keychains and remove them from the search list.",
    },
    {
        .name = "lock-keychain",
        .function = keychain_lock,
        .usage = "[-h] [-a|keychain]\n"
                 "    -a  Lock all keychains",
        .help = "Lock the specified keychain.",
    },
    {
        .name = "unlock-keychain",
        .function = keychain_unlock,
        .usage = "[-hu] [-p password] [keychain]\n"
                 "    -p  Use \"password\" as the password to unlock the keychain\n"
                 "    -u  Prompt for the password via GUI.\n"
                 "Use of the -p option is insecure",
        .help = "Unlock the specified keychain. Unlocking the login keychain might succeed even if an incorrect password is presented, if other unlock factors are available.",
    },
    {
        .name = "set-keychain-settings",
        .function = keychain_set_settings,
        .usage = "[-hlu] [-t timeout] [keychain]\n"
                 "    -l  Lock keychain when the system sleeps\n"
                 "    -u  Lock keychain after timeout interval\n"
                 "    -t  Timeout in seconds (omitting this option specifies \"no timeout\")\n",
        .help = "Set settings for a keychain.",
    },
    {
        .name = "set-keychain-password",
        .function = keychain_set_password,
        .usage = "[-h] [-o oldPassword] [-p newPassword] [keychain]\n"
                 "    -o  Old keychain password (if not provided, will prompt)\n"
                 "    -p  New keychain password (if not provided, will prompt)\n"
                 "Use of either the -o or -p options is insecure\n",
        .help = "Set password for a keychain.",
    },
    {
        .name = "show-keychain-info",
        .function = keychain_show_info,
        .usage = "[keychain]",
        .help = "Show the settings for keychain.",
    },
    {
        .name = "dump-keychain",
        .function = keychain_dump,
        .usage = "[-adhir] [keychain...]\n"
                 "    -a  Dump access control list of items\n"
                 "    -d  Dump (decrypted) data of items\n"
                 "    -i  Interactive access control list editing mode\n"
                 "    -r  Dump the raw (encrypted) data of items",
        .help = "Dump the contents of one or more keychains.",
    },
    {
        .name = "create-keypair",
        .function = nullptr,
        .usage = "[-h] [-a alg] [-s size] [-f date] [-t date] [-d days] [-k keychain] [-A|-T appPath] [description]\n"
                 "    -a  Use alg as the algorithm, can be rsa, dh, dsa or fee (default rsa)\n"
                 "    -s  Specify the keysize in bits (default 512)\n"
                 "    -f  Make a key valid from the specified date\n"
                 "    -t  Make a key valid to the specified date\n"
                 "    -d  Make a key valid for the number of days specified from today\n"
                 "    -k  Use the specified keychain rather than the default\n"
                 "    -A  Allow any application to access this key without warning (insecure, not recommended!)\n"
                 "    -T  Specify an application which may access this key (multiple -T options are allowed)\n"
                 "If no options are provided, ask the user interactively.",
        .help = "Create an asymmetric key pair.",
    },
    {
        .name = "add-generic-password",
        .function = nullptr,
        .usage = "[-h] [-a account] [-s service] [-w password] [options...] [-A|-T appPath] [keychain]\n"
                 "    -a  Specify account name (required)\n"
                 "    -c  Specify item creator (optional four-character code)\n"
                 "    -C  Specify item type (optional four-character code)\n"
                 "    -D  Specify kind (default is \"application password\")\n"
                 "    -G  Specify generic attribute (optional)\n"
                 "    -j  Specify comment string (optional)\n"
                 "    -l  Specify label (if omitted, service name is used as default label)\n"
                 "    -s  Specify service name (required)\n"
                 "    -p  Specify password to be added (legacy option, equivalent to -w)\n"
                 "    -w  Specify password to be added\n"
                 "    -X  Specify password data to be added as a hexadecimal string\n"
                 "    -A  Allow any application to access this item without warning (insecure, not recommended!)\n"
                 "    -T  Specify an application which may access this item (multiple -T options are allowed)\n"
                 "    -U  Update item if it already exists (if omitted, the item cannot already exist)\n"
                 "\n"
                 "By default, the application which creates an item is trusted to access its data without warning.\n"
                 "You can remove this default access by explicitly specifying an empty app pathname: -T \"\"\n"
                 "If no keychain is specified, the password is added to the default keychain.\n"
                 "Use of the -p or -w options is insecure. Specify -w as the last option to be prompted.\n",
        .help = "Add a generic password item.",
    },
    {
        .name = "add-internet-password",
        .function = nullptr,
        .usage = "[-h] [-a account] [-s server] [-w password] [options...] [-A|-T appPath] [keychain]\n"
                 "    -a  Specify account name (required)\n"
                 "    -c  Specify item creator (optional four-character code)\n"
                 "    -C  Specify item type (optional four-character code)\n"
                 "    -d  Specify security domain string (optional)\n"
                 "    -D  Specify kind (default is \"Internet password\")\n"
                 "    -j  Specify comment string (optional)\n"
                 "    -l  Specify label (if omitted, server name is used as default label)\n"
                 "    -p  Specify path string (optional)\n"
                 "    -P  Specify port number (optional)\n"
                 "    -r  Specify protocol (optional four-character SecProtocolType, e.g. \"http\", \"ftp \")\n"
                 "    -s  Specify server name (required)\n"
                 "    -t  Specify authentication type (as a four-character SecAuthenticationType, default is \"dflt\")\n"
                 "    -w  Specify password to be added\n"
                 "    -X  Specify password data to be added as a hexadecimal string\n"
                 "    -A  Allow any application to access this item without warning (insecure, not recommended!)\n"
                 "    -T  Specify an application which may access this item (multiple -T options are allowed)\n"
                 "    -U  Update item if it already exists (if omitted, the item cannot already exist)\n"
                 "\n"
                 "By default, the application which creates an item is trusted to access its data without warning.\n"
                 "You can remove this default access by explicitly specifying an empty app pathname: -T \"\"\n"
                 "If no keychain is specified, the password is added to the default keychain.\n"
                 "Use of the -p or -w options is insecure. Specify -w as the last option to be prompted.\n",
        .help = "Add an internet password item.",
    },
    {
        .name = "add-certificates",
        .function = keychain_add_certificates,
        .usage = "[-h] [-k keychain] file...\n"
                 "If no keychain is specified, the certificates are added to the default keychain.",
        .help = "Add certificates to a keychain.",
    },
    {
        .name = "find-generic-password",
        .function = keychain_find_generic_password,
        .usage = "[-h] [-a account] [-s service] [options...] [-g] [keychain...]\n"
                 "    -a  Match \"account\" string\n"
                 "    -c  Match \"creator\" (four-character code)\n"
                 "    -C  Match \"type\" (four-character code)\n"
                 "    -D  Match \"kind\" string\n"
                 "    -G  Match \"value\" string (generic attribute)\n"
                 "    -j  Match \"comment\" string\n"
                 "    -l  Match \"label\" string\n"
                 "    -s  Match \"service\" string\n"
                 "    -g  Display the password for the item found\n"
                 "    -w  Display only the password on stdout\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Find a generic password item.",
    },
    {
        .name = "delete-generic-password",
        .function = keychain_delete_generic_password,
        .usage = "[-h] [-a account] [-s service] [options...] [keychain...]\n"
                 "    -a  Match \"account\" string\n"
                 "    -c  Match \"creator\" (four-character code)\n"
                 "    -C  Match \"type\" (four-character code)\n"
                 "    -D  Match \"kind\" string\n"
                 "    -G  Match \"value\" string (generic attribute)\n"
                 "    -j  Match \"comment\" string\n"
                 "    -l  Match \"label\" string\n"
                 "    -s  Match \"service\" string\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Delete a generic password item.",
    },
    {
        .name = "set-generic-password-partition-list",
        .function = nullptr,
        .usage = "[-a account] [-s service] [-S partition-list] [-k password] [options...] [keychain]\n"
                 "    -a  Match \"account\" string\n"
                 "    -c  Match \"creator\" (four-character code)\n"
                 "    -C  Match \"type\" (four-character code)\n"
                 "    -D  Match \"kind\" string\n"
                 "    -G  Match \"value\" string (generic attribute)\n"
                 "    -j  Match \"comment\" string\n"
                 "    -l  Match \"label\" string\n"
                 "    -s  Match \"service\" string\n"
                 "    -S  Comma-separated list of allowed partition IDs\n"
                 "    -k  The password for the keychain (deprecated)\n"
                 "If no keychains are specified to search, the default search list is used.\n"
                 "Use of the -k option is insecure. Omit it to be prompted.\n",
        .help = "Set the partition list of a generic password item.",
    },
    {
        .name = "find-internet-password",
        .function = keychain_find_internet_password,
        .usage = "[-h] [-a account] [-s server] [options...] [-g] [keychain...]\n"
                 "    -a  Match \"account\" string\n"
                 "    -c  Match \"creator\" (four-character code)\n"
                 "    -C  Match \"type\" (four-character code)\n"
                 "    -d  Match \"securityDomain\" string\n"
                 "    -D  Match \"kind\" string\n"
                 "    -j  Match \"comment\" string\n"
                 "    -l  Match \"label\" string\n"
                 "    -p  Match \"path\" string\n"
                 "    -P  Match port number\n"
                 "    -r  Match \"protocol\" (four-character code)\n"
                 "    -s  Match \"server\" string\n"
                 "    -t  Match \"authenticationType\" (four-character code)\n"
                 "    -g  Display the password for the item found\n"
                 "    -w  Display only the password on stdout\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Find an internet password item.",
    },
    {
        .name = "delete-internet-password",
        .function = keychain_delete_internet_password,
        .usage = "[-h] [-a account] [-s server] [options...] [keychain...]\n"
                 "    -a  Match \"account\" string\n"
                 "    -c  Match \"creator\" (four-character code)\n"
                 "    -C  Match \"type\" (four-character code)\n"
                 "    -d  Match \"securityDomain\" string\n"
                 "    -D  Match \"kind\" string\n"
                 "    -j  Match \"comment\" string\n"
                 "    -l  Match \"label\" string\n"
                 "    -p  Match \"path\" string\n"
                 "    -P  Match port number\n"
                 "    -r  Match \"protocol\" (four-character code)\n"
                 "    -s  Match \"server\" string\n"
                 "    -t  Match \"authenticationType\" (four-character code)\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Delete an internet password item.",
    },
    {
        .name = "set-internet-password-partition-list",
        .function = nullptr,
        .usage = "[-a account] [-s server] [-S partition-list] [-k password] [options...] [keychain]\n"
                 "    -a  Match \"account\" string\n"
                 "    -c  Match \"creator\" (four-character code)\n"
                 "    -C  Match \"type\" (four-character code)\n"
                 "    -d  Match \"securityDomain\" string\n"
                 "    -D  Match \"kind\" string\n"
                 "    -j  Match \"comment\" string\n"
                 "    -l  Match \"label\" string\n"
                 "    -p  Match \"path\" string\n"
                 "    -P  Match port number\n"
                 "    -r  Match \"protocol\" (four-character code)\n"
                 "    -s  Match \"server\" string\n"
                 "    -t  Match \"authenticationType\" (four-character code)\n"
                 "    -S  Comma-separated list of allowed partition IDs\n"
                 "    -k  password for keychain (deprecated)\n"
                 "If no keychains are specified to search, the default search list is used.\n"
                 "Use of the -k option is insecure. Omit it to be prompted.\n",
        .help = "Set the partition list of a internet password item.",
    },
    {
        .name = "find-key",
        .function = nullptr,
        .usage = "[options...] [keychain...]\n"
                 "    -a  Match \"application label\" string\n"
                 "    -c  Match \"creator\" (four-character code)\n"
                 "    -d  Match keys that can decrypt\n"
                 "    -D  Match \"description\" string\n"
                 "    -e  Match keys that can encrypt\n"
                 "    -j  Match \"comment\" string\n"
                 "    -l  Match \"label\" string\n"
                 "    -r  Match keys that can derive\n"
                 "    -s  Match keys that can sign\n"
                 "    -t  Type of key to find: one of \"symmetric\", \"public\", or \"private\"\n"
                 "    -u  Match keys that can unwrap\n"
                 "    -v  Match keys that can verify\n"
                 "    -w  Match keys that can wrap\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Find keys in the keychain",
    },
    {
        .name = "set-key-partition-list",
        .function = nullptr,
        .usage = "[-S partition-list] [-k password] [options...] [keychain]\n"
                 "    -a  Match \"application label\" string\n"
                 "    -c  Match \"creator\" (four-character code)\n"
                 "    -d  Match keys that can decrypt\n"
                 "    -D  Match \"description\" string\n"
                 "    -e  Match keys that can encrypt\n"
                 "    -j  Match \"comment\" string\n"
                 "    -l  Match \"label\" string\n"
                 "    -r  Match keys that can derive\n"
                 "    -s  Match keys that can sign\n"
                 "    -t  Type of key to find: one of \"symmetric\", \"public\", or \"private\"\n"
                 "    -u  Match keys that can unwrap\n"
                 "    -v  Match keys that can verify\n"
                 "    -w  Match keys that can wrap\n"
                 "    -S  Comma-separated list of allowed partition IDs\n"
                 "    -k  password for keychain (deprecated)\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Set the partition list of a key.",
    },
    {
        .name = "find-certificate",
        .function = keychain_find_certificate,
        .usage = "[-h] [-a] [-c name] [-e emailAddress] [-m] [-p] [-Z] [keychain...]\n"
                 "    -a  Find all matching certificates, not just the first one\n"
                 "    -c  Match on \"name\" when searching (optional)\n"
                 "    -e  Match on \"emailAddress\" when searching (optional)\n"
                 "    -m  Show the email addresses in the certificate\n"
                 "    -p  Output certificate in pem format\n"
                 "    -Z  Print SHA-256 (and SHA-1) hash of the certificate\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Find a certificate item.",
    },
    {
        .name = "find-identity",
        .function = keychain_find_identity,
        .usage = "[-h] [-p policy] [-s string] [-v] [keychain...]\n"
                 "    -p  Specify policy to evaluate (multiple -p options are allowed)\n"
                 "        Supported policies: basic, ssl-client, ssl-server, smime, eap,\n"
                 "        ipsec, ichat, codesigning, sys-default, sys-kerberos-kdc, macappstore, appleID\n"
                 "    -s  Specify optional policy-specific string (e.g. DNS hostname for SSL,\n"
                 "        or RFC822 email address for S/MIME)\n"
                 "    -v  Show valid identities only (default is to show all identities)\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Find an identity (certificate + private key).",
    },
    {
        .name = "delete-certificate",
        .function = delete_certificate,
        .usage = "[-h] [-c name] [-Z hash] [-t] [keychain...]\n"
                 "    -c  Specify certificate to delete by its common name\n"
                 "    -Z  Specify certificate to delete by its SHA-256 (or SHA-1) hash value\n"
                 "    -t  Also delete user trust settings for this certificate\n"
                 "The certificate to be deleted must be uniquely specified either by a\n"
                 "string found in its common name, or by its SHA-256 (or SHA-1) hash.\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Delete a certificate from a keychain.",
    },
    {
        .name = "delete-identity",
        .function = delete_certificate,
        .usage = "[-h] [-c name] [-Z hash] [-t] [keychain...]\n"
                 "    -c  Specify certificate to delete by its common name\n"
                 "    -Z  Specify certificate to delete by its SHA-256 (or SHA-1) hash value\n"
                 "    -t  Also delete user trust settings for this identity certificate\n"
                 "The identity to be deleted must be uniquely specified either by a\n"
                 "string found in its common name, or by its SHA-256 (or SHA-1) hash.\n"
                 "If no keychains are specified to search, the default search list is used.",
        .help = "Delete an identity (certificate + private key) from a keychain.",
    },
    {
        .name = "set-identity-preference",
        .function = nullptr,
        .usage = "[-h] [-n] [-c identity] [-s service] [-u keyUsage] [-Z hash] [keychain...]\n"
                 "    -n  Specify no identity (clears existing preference for service)\n"
                 "    -c  Specify identity by common name of the certificate\n"
                 "    -s  Specify service (may be a URL, RFC822 email address, DNS host, or\n"
                 "        other name) for which this identity is to be preferred\n"
                 "    -u  Specify key usage (optional) - see man page for values\n"
                 "    -Z  Specify identity by SHA-256 (or SHA-1) hash of certificate (optional)\n",
        .help = "Set the preferred identity to use for a service.",
    },
    {
        .name = "get-identity-preference",
        .function = nullptr,
        .usage = "[-h] [-s service] [-u keyUsage] [-p] [-c] [-Z]\n"
                 "    -s  Specify service (may be a URL, RFC822 email address, DNS host, or\n"
                 "        other name)\n"
                 "    -u  Specify key usage (optional) - see man page for values\n"
                 "    -p  Output identity certificate in pem format\n"
                 "    -c  Print common name of the preferred identity certificate\n"
                 "    -Z  Print SHA-256 (and SHA-1) hash of the preferred identity certificate\n",
        .help = "Get the preferred identity to use for a service.",
    },
    {
        .name = "create-db",
        .function = nullptr,
        .usage = "[-aho0] [-g dl|cspdl] [-m mode] [name]\n"
                 "    -a  Turn off autocommit\n"
                 "    -g  Attach to \"guid\" rather than the AppleFileDL\n"
                 "    -m  Set the inital mode of the created db to \"mode\"\n"
                 "    -o  Force using openparams argument\n"
                 "    -0  Force using version 0 openparams\n"
                 "If no name is provided, ask the user interactively.",
        .help = "Create a db using the DL.",
    },
    {
        .name = "export",
        .function = nullptr,
        .usage = "[-k keychain] [-t type] [-f format] [-w] [-p] [-P passphrase] [-o outfile]\n"
                 "    -k  keychain to export items from\n"
                 "    -t  Type = certs|allKeys|pubKeys|privKeys|identities|all  (Default: all)\n"
                 "    -f  Format = openssl|openssh1|openssh2|bsafe|pkcs7|pkcs8|pkcs12|pemseq|x509\n"
                 "        ...default format is pemseq for aggregate, openssl for single\n"
                 "    -w  Private keys are wrapped\n"
                 "    -p  PEM encode the output\n"
                 "    -P  Specify wrapping passphrase immediately (default is secure passphrase via GUI)\n"
                 "    -o  Specify output file (default is stdout)\n"
                 "Use of the -P option is insecure\n",
        .help = "Export items from a keychain.",
    },
    {
        .name = "import",
        .function = nullptr,
        .usage = "inputfile [-k keychain] [-t type] [-f format] [-w] [-P passphrase] [options...]\n"
                 "    -k  Target keychain to import into\n"
                 "    -t  Type = pub|priv|session|cert|agg\n"
                 "    -f  Format = openssl|openssh1|openssh2|bsafe|raw|pkcs7|pkcs8|pkcs12|netscape|pemseq\n"
                 "    -w  Specify that private keys are wrapped and must be unwrapped on import\n"
                 "    -x  Specify that private keys are non-extractable after being imported\n"
                 "    -P  Specify wrapping passphrase immediately (default is secure passphrase via GUI)\n"
                 "    -a  Specify name and value of extended attribute (can be used multiple times)\n"
                 "    -A  Allow any application to access the imported key without warning (insecure, not recommended!)\n"
                 "    -T  Specify an application which may access the imported key (multiple -T options are allowed)\n"
                 "Use of the -P option is insecure\n",
        .help = "Import items into a keychain.",
    },
    {
        .name = "export-smartcard",
        .function = nullptr,
        .usage = "token [-i id] [-t type] [-e exportPath]\n"
                 "    -i  id of the smartcard to export (available IDs can be listed by list-smartcards\n"
                 "        command, default: export/display all smartcards)\n"
                 "    -t  Type = certs|privKeys|identities|all  (Default: all)\n"
                 "    -e  Specify path to export certificates and public keys. This option cannot be combined with -t option.\n",
        .help = "Export items from a smartcard.",
    },
    {
        .name = "cms",
        .function = nullptr,
        .usage = "[-C|-D|-E|-S] [options...]\n"
                 "  -C           create a CMS encrypted message\n"
                 "  -D           decode a CMS message\n"
                 "  -E           create a CMS enveloped message\n"
                 "  -S           create a CMS signed message\n"
                 "\n"
                 "Decoding options:\n"
                 "  -c content   use this detached content file\n"
                 "  -h level     generate email headers with info about CMS message\n"
                 "                 (output level >= 0)\n"
                 "  -n           suppress output of content\n"
                 "\n"
                 "Encoding options:\n"
                 "  -r id,...    create envelope for these recipients,\n"
                 "               where id can be a certificate nickname or email address\n"
                 "  -G           include a signing time attribute\n"
                 "  -H hash      hash = MD2|MD4|MD5|SHA1|SHA256|SHA384|SHA512 (default: SHA1)\n"
                 "  -N nick      use certificate named \"nick\" for signing\n"
                 "  -P           include a SMIMECapabilities attribute\n"
                 "  -T           do not include content in CMS message\n"
                 "  -Y nick      include an EncryptionKeyPreference attribute with certificate\n"
                 "                 (use \"NONE\" to omit)\n"
                 "  -Z hash      find a certificate by subject key ID\n"
                 "\n"
                 "Common options:\n"
                 "  -e envelope  specify envelope file (valid with -D or -E)\n"
                 "  -k keychain  specify keychain to use\n"
                 "  -i infile    use infile as source of data (default: stdin)\n"
                 "  -o outfile   use outfile as destination of data (default: stdout)\n"
                 "  -p password  use password as key db password (default: prompt). Using -p is insecure\n"
                 "  -s           pass data a single byte at a time to CMS\n"
                 "  -u certusage set type of certificate usage (default: certUsageEmailSigner)\n"
                 "  -v           print debugging information\n"
                 "\n"
                 "Cert usage codes:\n"
                 "                  0 - certUsageSSLClient\n"
                 "                  1 - certUsageSSLServer\n"
                 "                  2 - certUsageSSLServerWithStepUp\n"
                 "                  3 - certUsageSSLCA\n"
                 "                  4 - certUsageEmailSigner\n"
                 "                  5 - certUsageEmailRecipient\n"
                 "                  6 - certUsageObjectSigner\n"
                 "                  7 - certUsageUserCertImport\n"
                 "                  8 - certUsageVerifyCA\n"
                 "                  9 - certUsageProtectedObjectSigner\n"
                 "                 10 - certUsageStatusResponder\n"
                 "                 11 - certUsageAnyCA",
        .help = "Encode or decode CMS messages.",
    },
    {
        .name = "install-mds",
        .function = nullptr,
        .usage = "",
        .help = "Install (or re-install) the MDS database.",
    },
    {
        .name = "add-trusted-cert",
        .function = nullptr,
        .usage = "[-d] [-r resultType] [-p policy] [-a appPath] [-s policyString] [-e allowedError] [-u keyUsage] [-k keychain] [-i settingsFileIn] [-o settingsFileOut] [certFile]\n"
                 "    -d                  Add to admin cert store; default is user\n"
                 "    -r resultType       resultType = trustRoot|trustAsRoot|deny|unspecified;\n"
                 "                              default is trustRoot\n"
                 "    -p policy           Specify policy constraint (ssl, smime, codeSign, IPSec, iChat,\n"
                 "                              basic, swUpdate, pkgSign, pkinitClient, pkinitServer, eap)\n"
                 "    -a appPath          Specify application constraint\n"
                 "    -s policyString     Specify policy-specific string\n"
                 "    -e allowedError     Specify allowed error (certExpired, hostnameMismatch) or integer\n"
                 "    -u keyUsage         Specify key usage, an integer\n"
                 "    -k keychain         Specify keychain to which cert is added\n"
                 "    -i settingsFileIn   Input trust settings file; default is user domain\n"
                 "    -o settingsFileOut  Output trust settings file; default is user domain\n"
                 "    certFile            Certificate(s)",
        .help = "Add trusted certificate(s).",
    },
    {
        .name = "remove-trusted-cert",
        .function = nullptr,
        .usage = "[-d] certFile\n"
                 "    -d                  Remove from admin cert store (default is user)\n"
                 "    certFile            Certificate(s)",
        .help = "Remove trusted certificate(s).",
    },
    {
        .name = "dump-trust-settings",
        .function = nullptr,
        .usage = "[-s] [-d]\n"
                 "    -s                  Display trusted system certs (default is user)\n"
                 "    -d                  Display trusted admin certs (default is user)\n",
        .help = "Display contents of trust settings.",
    },
    {
        .name = "user-trust-settings-enable",
        .function = nullptr,
        .usage = "[-d] [-e]\n"
                 "    -d                  Disable user-level trust Settings\n"
                 "    -e                  Enable user-level trust Settings\n"
                 "With no parameters, show current enable state of user-level trust settings.",
        .help = "Display or manipulate user-level trust settings.",
    },
    {
        .name = "trust-settings-export",
        .function = nullptr,
        .usage = "[-s] [-d] settings_file\n"
                 "    -s                  Export system trust settings (default is user)\n"
                 "    -d                  Export admin trust settings (default is user)\n",
        .help = "Export trust settings.",
    },
    {
        .name = "trust-settings-import",
        .function = nullptr,
        .usage = "[-d] settings_file\n"
                 "    -d                  Import admin trust settings (default is user)\n",
        .help = "Import trust settings.",
    },
    {
        .name = "verify-cert",
        .function = verify_cert,
        .usage = "[options...] [url]\n"
                 "    -c certFile         Certificate to verify. Can be specified multiple times, leaf first.\n"
                 "    -r rootCertFile     Root Certificate. Can be specified multiple times.\n"
                 "    -p policy           Verify Policy (basic, ssl, smime, codeSign, IPSec, swUpdate, pkgSign,\n"
                 "                        eap, appleID, macappstore, timestamping); default is basic.\n"
                 "    -C                  Set client policy to true. Default is server policy. (ssl, IPSec, eap)\n"
                 "    -d date             Set date and time to use when verifying certificate,\n"
                 "                        provided in the form of YYYY-MM-DD-hh:mm:ss (time optional) in GMT.\n"
                 "                        e.g: 2016-04-25-15:59:59 for April 25, 2016 at 3:59:59 pm in GMT\n"
                 "    -k keychain         Keychain. Can be specified multiple times. Default is default search list.\n"
                 "    -n name             Name to be verified. (ssl, IPSec, smime)\n"
                 "    -N                  No keychain search list. (For backward compatibility, -n without a\n"
                 "                        subsequent name argument is interpreted as equivalent to -N.)\n"
                 "    -L                  Local certificates only (do not try to fetch missing CA certs from net).\n"
                 "    -l                  Leaf cert is a CA (normally an error, unless this option is given).\n"
                 "    -e emailAddress     Email address for smime policy. (Deprecated; use -n instead.)\n"
                 "    -s sslHost          SSL host name for ssl policy. (Deprecated; use -n instead.)\n"
                 "    -q                  Quiet.\n"
                 "    -R revCheckOption   Perform revocation checking with one of the following options:\n"
                 "                            ocsp     Check revocation status using OCSP method.\n"
                 "                            require  Require a positive response for successful verification.\n"
                 "                            offline  Consult cached responses only (no network requests).\n"
                 "                        Can be specified multiple times; e.g. to enable revocation checking\n"
                 "                        via the OCSP method and require a positive response, use\n"
                 "                        \"-R ocsp -R require\".\n"
                 "    -P                  Output the constructed certificate chain in PEM format.\n"
                 "    -t                  Output certificate contents as text.\n"
                 "    -v                  Specify verbose output, including per-certificate trust results.\n"
                 "Note: if a direct URL argument is provided, standard SSL server evaluation policy is used\n"
                 "and other certificates or policy options will be ignored.\n",
        .help = "Verify certificate(s).",
    },
    {
        .name = "authorize",
        .function = nullptr,
        .usage = "[options...] right...\n"
                 "  -u        Allow user interaction.\n"
                 "  -c        Use login name and prompt for password.\n"
                 "  -C login  Use given login name and prompt for password.\n"
                 "  -x        Do NOT share -c/-C explicit credentials\n"
                 "  -p        Allow returning partial rights.\n"
                 "  -d        Destroy acquired rights.\n"
                 "  -P        Pre-authorize rights only.\n"
                 "  -l        Operate authorizations in least privileged mode.\n"
                 "  -i        Internalize authref passed on stdin.\n"
                 "  -e        Externalize authref to stdout.\n"
                 "  -w        Wait until stdout is closed (to allow reading authref from pipe).\n"
                 "Extend rights flag is passed per default.",
        .help = "Perform authorization operations.",
    },
    {
        .name = "authorizationdb",
        .function = nullptr,
        .usage = "read <right-name>\n"
                 "       authorizationdb remove <right-name>\n"
                 "       authorizationdb write <right-name> [allow|deny|<rulename>]\n"
                 "If no rulename is specified, write will read a plist from stdin.\n"
                 "       authorizationdb reset [data volume UUID]\n"
                 "Resets Authorization database to the default state, discarding any changes\n"
                 "When ran from Recovery, data volume UUID must be provided.\n",
        .help = "Make changes to the authorization policy database.",
    },
    {
        .name = "execute-with-privileges",
        .function = nullptr,
        .usage = "<program> [args...]\n"
                 "On success, stdin will be read and forwarded to the tool.",
        .help = "Execute tool with privileges.",
    },
    {
        .name = "leaks",
        .function = leaks,
        .usage = "[-cycles] [-nocontext] [-nostacks] [-exclude symbol]\n"
                 "    -cycles       Use a stricter algorithm (\"man leaks\" for details)\n"
                 "    -nocontext    Withhold hex dumps of the leaked memory\n"
                 "    -nostacks     Don't show stack traces of leaked memory\n"
                 "    -exclude      Ignore leaks called from \"symbol\"\n"
                 "(Set the environment variable MallocStackLogging to get symbolic traces.)",
        .help = "Run /usr/bin/leaks on this process.",
    },
    {
        .name = "error",
        .function = nullptr,
        .usage = "[error-code...]\n"
                 "Display an error string for the given security-related error code.\n"
                 "The error can be in decimal or hex, e.g. 1234 or 0x1234. Multiple errors can be separated by spaces.",
        .help = "Display a descriptive message for the given error code(s).",
    },
    {
        .name = "create-filevaultmaster-keychain",
        .function = nullptr,
        .usage = "[-p password] [keychain name]\n"
                 "    -p       Use \"password\" as the password for the keychain being created\n"
                 "    -s  Specify the keysize in bits (default 2048; 1024 & 4096 are allowed)\n"
                 "By default the keychain will be created in ~/Library/Keychains/.\n"
                 "Use of the -p option is insecure. Omit it to be prompted.\n",
        .help = "Create a keychain containing a key pair for FileVault recovery use.",
    },
    {
        .name = "smartcards",
        .function = nullptr,
        .usage = "token [-l] [-e token] [-d token]\n"
                 "  -l         List disabled smartcard tokens]\n"
                 "  -e token   Enable specified token\n"
                 "  -d token   Disable specified token\n",
        .help = "Enable, disable or list disabled smartcard tokens.",
    },
    {
        .name = "translocate-policy-check",
        .function = nullptr,
        .usage = "<path to check>\n"
                 "Displays \"Would translocate\" or \"Would not translocate\"\n"
                 "based on the current state of the path and system policy.",
        .help = "Check whether a path would be translocated.",
    },
    {
        .name = "translocate-status-check",
        .function = nullptr,
        .usage = "<path to check>\n"
                 "Displays \"TRANSLOCATED\" or \"NOT TRANSLOCATED\"\n"
                 "for the given path.",
        .help = "Check whether a path is translocated.",
    },
    {
        .name = "translocate-original-path",
        .function = nullptr,
        .usage = "<path to check>\n"
                 "If the provided path is translocated, display the original path\n"
                 "If the provided path is not translocated, display the passed in path",
        .help = "Find the original path for a translocated path.",
    },
    {
        .name = "requirement-evaluate",
        .function = nullptr,
        .usage = "<requirements> [<DER certificate file> ...]\n"
                 "Evaluates the given requirement string against the given cert chain.",
        .help = "Evaluate a requirement against a cert chain.",
    },
    {
        .name = "filevault",
        .function = nullptr,
        .usage = "skip-sc-enforcement <data volume UUID> <operation>\n"
                 "  data volume UUID can be obtained by running diskutil apfs list\n"
                 "  operation is one of the following:\n"
                 "     set        Sets SmartCard enforcement to be skipped for the next boot\n"
                 "     reset      Resets any SmartCard overrides\n"
                 "     status     Tells the current state of the SmartCard overrides\n",
        .help = "Handles FileVault specific settings and overrides.",
    },
    {
        .name = "platformsso",
        .function = nullptr,
        .usage = "bypass-login-policy [-u user] [-v volumeUUID]\n"
                 "  -u user name\n"
                 "  -v APFS volume UUID (case insensitive)\n"
                 "  If any argument is missing, the tool will prompt for it\n",
        .help = "Handles Platform SSO specific settings and overrides.",
    },
    {},
};

static const command *find_command(const char *name) {
    for (const command *entry = commands; entry->name != nullptr; entry++) {
        if (strncmp(entry->name, name, strlen(name)) == 0) {
            return entry;
        }
    }
    return nullptr;
}

static int help(int argc, char **argv) {
    if (argc > 1) {
        for (char **argument = argv + 1; *argument != nullptr; argument++) {
            const command *entry = find_command(*argument);
            if (entry == nullptr) {
                sec_error("%s: no such command: %s", argv[0], *argument);
                return 1;
            }
            printf("Usage: %s %s\n", entry->name, entry->usage);
        }
    } else {
        for (const command *entry = commands; entry->name != nullptr; entry++) {
            printf("    %-36s %s\n", entry->name, entry->help);
        }
    }
    return 0;
}

static int usage(void) {
    printf("Usage: %s [-h] [-i] [-l] [-p prompt] [-q] [-v] [command] [opt ...]\n"
           "    -i    Run in interactive mode.\n"
           "    -l    Run /usr/bin/leaks -nocontext before exiting.\n"
           "    -p    Set the prompt to \"prompt\" (implies -i).\n"
           "    -q    Be less verbose.\n"
           "    -v    Be more verbose about what's going on.\n"
           "%s commands are:\n",
           getprogname(), getprogname());
    help(0, nullptr);
    return SHOW_USAGE_MESSAGE;
}

static int execute_command(int argc, char **argv) {
    if (argc == 0) {
        return 0;
    }
    const command *entry = find_command(argv[0]);
    if (entry == nullptr) {
        sec_error("unknown command \"%s\"", argv[0]);
        return 1;
    }
    optind = 1;
    optreset = 1;
    if (do_verbose) {
        fprintf(stderr, "%s", entry->name);
        for (int index = 1; index < argc; index++) {
            fprintf(stderr, " \"%s\"", argv[index]);
        }
        fprintf(stderr, "\n");
    }
    if (entry->function == nullptr) {
        return unsupported(entry->name, nullptr);
    }
    int result = entry->function(argc, argv);
    if (result == SHOW_USAGE_MESSAGE) {
        fprintf(stderr, "Usage: %s %s\n        %s\n", entry->name, entry->usage, entry->help);
    }
    return result;
}

typedef enum {
    skip_whitespace,
    read_argument,
    read_argument_escaped,
    quoted_argument,
    quoted_argument_escaped,
} parse_state;

static void split_line(char *line, int *argc_out, char ***argv_out) {
    static char *arguments[MAX_ARGS + 1];
    int argc = 0;
    char *destination = line;
    parse_state state = skip_whitespace;
    char quote = 0;
    for (char *cursor = line; *cursor != '\0'; cursor++) {
        if (state == skip_whitespace) {
            if (isspace((unsigned char)*cursor)) {
                continue;
            }
            arguments[argc] = destination;
            if (*cursor == '"' || *cursor == '\'') {
                quote = *cursor;
                state = quoted_argument;
                continue;
            }
            state = read_argument;
        }
        if (state == read_argument) {
            if (*cursor == '\\') {
                state = read_argument_escaped;
                continue;
            }
            if (isspace((unsigned char)*cursor)) {
                *destination++ = '\0';
                argc++;
                state = skip_whitespace;
                if (argc >= MAX_ARGS) {
                    break;
                }
            } else {
                *destination++ = *cursor;
            }
        }
        if (state == quoted_argument) {
            if (*cursor == '\\') {
                state = quoted_argument_escaped;
                continue;
            }
            if (*cursor == quote) {
                *destination++ = '\0';
                argc++;
                state = skip_whitespace;
                if (argc >= MAX_ARGS) {
                    break;
                }
            } else {
                *destination++ = *cursor;
            }
        }
        if (state == read_argument_escaped) {
            *destination++ = *cursor;
            state = read_argument;
        }
        if (state == quoted_argument_escaped) {
            *destination++ = *cursor;
            state = quoted_argument;
        }
    }
    if (state != skip_whitespace) {
        *destination = '\0';
        argc++;
    }
    arguments[argc] = nullptr;
    *argv_out = arguments;
    *argc_out = argc;
}

static char *read_line(char *buffer, int size) {
    int index = 0;
    for (; index < size - 1; index++) {
        int character = getchar();
        if (character == EOF) {
            return nullptr;
        }
        if (character == '\n') {
            break;
        }
        buffer[index] = (char)character;
    }
    buffer[index] = '\0';
    return buffer;
}

int main(int argc, char **argv) {
    bool do_help = false;
    bool do_interactive = false;
    bool do_leaks = false;
    int result = 0;
    int option;

    optind = 1;
    optreset = 1;
    while ((option = getopt(argc, argv, "hilp:qvR")) != -1) {
        switch (option) {
        case 'h':
            do_help = true;
            break;
        case 'i':
            do_interactive = true;
            break;
        case 'l':
            do_leaks = true;
            break;
        case 'p':
            do_interactive = true;
            prompt_string = optarg;
            break;
        case 'q':
            do_quiet = true;
            break;
        case 'v':
            do_verbose = true;
            break;
        case 'R':
            break;
        default:
            return usage();
        }
    }
    argc -= optind;
    argv += optind;

    if (do_help) {
        return help(argc + 1, argv - 1);
    }
    if (argc > 0) {
        result = execute_command(argc, argv);
    } else if (do_interactive) {
        bool show_prompt = isatty(0);
        for (;;) {
            static char buffer[MAX_LINE_LEN];
            if (show_prompt) {
                fprintf(stderr, "%s", prompt_string);
            }
            char *input = read_line(buffer, MAX_LINE_LEN);
            if (input == nullptr) {
                break;
            }
            int command_argc;
            char **command_argv;
            split_line(input, &command_argc, &command_argv);
            result = execute_command(command_argc, command_argv);
            if (result == -1) {
                result = 0;
                break;
            }
            if (result != 0 && !do_quiet) {
                fprintf(stderr, "%s: returned %d\n", command_argv[0], result);
            }
        }
    } else {
        result = usage();
    }
    if (do_leaks) {
        char *arguments[] = {"leaks", "-nocontext", nullptr};
        leaks(2, arguments);
    }
    return result;
}
