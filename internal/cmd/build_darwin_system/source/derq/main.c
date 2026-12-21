#include "codesign.h"

#include <err.h>
#include <getopt.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>

static const char usage[] =
    "usage: derq query [-prx] [-i input] [-o output] [-f der|xml] [statement ...]\n"
    "  -i, --input PATH   read from PATH or - for stdin (default)\n"
    "  -o, --output PATH  write to PATH or - for stdout (default)\n"
    "  -f, --format FMT   read DER (default) or an XML property list dictionary\n"
    "  -p, --pretty       display the selected value on stderr\n"
    "  -r, --raw          start at the outer DER object\n"
    "  -x, --xml          output the selected dictionary as an XML property list\n"
    "Statements select a key or a zero-based array index, or match ? (true) or =text.\n";

static buffer read_input(const char *path, bool xml) {
    FILE *file = strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (file == nullptr) {
        err(EX_NOINPUT, "%s", path);
    }
    buffer input = {};
    uint8_t bytes[8192];
    size_t count;
    while ((count = fread(bytes, 1, sizeof(bytes), file)) != 0) {
        buffer_append(&input, bytes, count);
    }
    if (ferror(file) || (file != stdin && fclose(file) != 0)) {
        err(EX_IOERR, "%s", path);
    }
    if (input.size == 0) {
        errx(EX_DATAERR, "%s: empty input", path);
    }
    if (!xml) {
        return input;
    }
    CFDataRef data = CFDataCreate(nullptr, input.data, (CFIndex)input.size);
    buffer_free(&input);
    CFPropertyListFormat format;
    CFPropertyListRef value = CFPropertyListCreateWithData(nullptr, data, kCFPropertyListImmutable, &format, nullptr);
    CFRelease(data);
    if (value == nullptr || format != kCFPropertyListXMLFormat_v1_0 || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
        errx(EX_DATAERR, "%s: expected an XML property list dictionary", path);
    }
    if (!entitlements_der(value, &input)) {
        errx(EX_DATAERR, "%s: unsupported property list value", path);
    }
    CFRelease(value);
    return input;
}

static CFTypeRef query(CFTypeRef value, const char *statement) {
    CFTypeID type = CFGetTypeID(value);
    if (statement[0] >= '0' && statement[0] <= '9') {
        char *end;
        unsigned long index = strtoul(statement, &end, 10);
        if (*end != '\0' || type != CFArrayGetTypeID() || index >= (unsigned long)CFArrayGetCount(value)) {
            return nullptr;
        }
        return CFArrayGetValueAtIndex(value, (CFIndex)index);
    }
    if (statement[0] == '?') {
        return value == kCFBooleanTrue ? value : nullptr;
    }
    bool match = statement[0] == '=';
    CFStringRef text = CFStringCreateWithCString(nullptr, match ? statement + 1 : statement, kCFStringEncodingUTF8);
    if (text == nullptr) {
        return nullptr;
    }
    CFTypeRef result = nullptr;
    if (match) {
        if (type == CFStringGetTypeID() && CFEqual(value, text)) {
            result = value;
        }
    } else if (type == CFDictionaryGetTypeID()) {
        result = CFDictionaryGetValue(value, text);
    }
    CFRelease(text);
    return result;
}

int main(int argc, char **argv) {
    static const struct option options[] = {
        {"input", required_argument, nullptr, 'i'},
        {"output", required_argument, nullptr, 'o'},
        {"format", required_argument, nullptr, 'f'},
        {"pretty", no_argument, nullptr, 'p'},
        {"raw", no_argument, nullptr, 'r'},
        {"xml", no_argument, nullptr, 'x'},
        {"help", no_argument, nullptr, 'h'},
        {},
    };
    if ((argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "help") == 0)) ||
        (argc == 3 && strcmp(argv[1], "help") == 0 && strcmp(argv[2], "query") == 0)) {
        fputs(usage, stdout);
        return 0;
    }
    if (argc < 2 || strcmp(argv[1], "query") != 0) {
        if (argc >= 2) {
            warnx("unsupported command: %s", argv[1]);
        }
        fputs(usage, stderr);
        return EX_USAGE;
    }
    argc--;
    argv++;
    const char *source = "-";
    const char *target = "-";
    bool xml_input = false;
    bool xml_output = false;
    bool pretty = false;
    bool raw = false;
    int option;
    while ((option = getopt_long(argc, argv, "i:o:f:prxh", options, nullptr)) != -1) {
        switch (option) {
        case 'i':
            source = optarg;
            break;
        case 'o':
            target = optarg;
            break;
        case 'f':
            xml_input = strcmp(optarg, "xml") == 0;
            if (!xml_input && strcmp(optarg, "der") != 0) {
                errx(EX_USAGE, "unsupported input format: %s", optarg);
            }
            break;
        case 'p':
            pretty = true;
            break;
        case 'r':
            raw = true;
            break;
        case 'x':
            xml_output = true;
            break;
        case 'h':
            fputs(usage, stdout);
            return 0;
        default:
            fputs(usage, stderr);
            return EX_USAGE;
        }
    }

    buffer input = read_input(source, xml_input);
    CFTypeRef root = der_parse(input.data, input.size, raw);
    if (root == nullptr) {
        errx(EX_DATAERR, "%s: invalid or unsupported DER input", source);
    }
    CFTypeRef value = root;
    for (int index = optind; index < argc; ++index) {
        value = query(value, argv[index]);
        if (value == nullptr) {
            errx(EX_DATAERR, "query failed at %s", argv[index]);
        }
    }
    if (xml_output && CFGetTypeID(value) != CFDictionaryGetTypeID()) {
        errx(EX_DATAERR, "XML output requires a dictionary");
    }
    bool wrapped = input.data[0] == DER_ENTITLEMENTS_V1;
    if (pretty && !(raw && value == root && wrapped)) {
        entitlements_print_brackets(value, 0, stderr);
    }
    if (!xml_output && (value != root || (!raw && wrapped))) {
        uint8_t dictionary_tag = input.data[0] == DER_DICTIONARY_V0 ? DER_DICTIONARY_V0 : DER_DICTIONARY_V1;
        buffer_free(&input);
        if (!der_encode(&input, value, dictionary_tag)) {
            errx(EX_DATAERR, "cannot encode selected value");
        }
    }
    FILE *output = strcmp(target, "-") == 0 ? stdout : fopen(target, "wb");
    if (output == nullptr) {
        err(EX_CANTCREAT, "%s", target);
    }
    if (xml_output) {
        entitlements_print_xml(value, output);
    } else if (fwrite(input.data, 1, input.size, output) != input.size) {
        err(EX_IOERR, "%s", target);
    }
    if (ferror(output) || (output == stdout ? fflush(output) : fclose(output)) != 0) {
        err(EX_IOERR, "%s", target);
    }
    CFRelease(root);
    buffer_free(&input);
    return 0;
}
