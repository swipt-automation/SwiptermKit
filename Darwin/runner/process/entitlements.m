#include "runner/process/entitlements.h"

#include "runner/loader/signature.h"
#include "runner/shim.h"
#include "shared/plist.h"

#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <libkern/OSByteOrder.h>
#include <objc/runtime.h>
#include <string.h>

static const uint8_t *entitlements(const darwin_image *image, size_t *size) {
    return darwin_signature_blob(image, DARWIN_CSSLOT_ENTITLEMENTS, DARWIN_CSMAGIC_ENTITLEMENTS, size);
}

xpc_object_t darwin_image_entitlements(const darwin_image *image) {
    size_t size;
    const uint8_t *bytes = entitlements(image, &size);
    return bytes ? xpc_create_from_plist(bytes + 8, size - 8) : nullptr;
}

static xpc_object_t shim_xpc_copy_entitlements_for_self(void) XPC_RETURNS_RETAINED {
    return darwin_image_entitlements(darwin_main_image);
}
DARWIN_SHIM(xpc_copy_entitlements_for_self)

static xpc_object_t shim_xpc_copy_entitlement_for_self(const char *key) XPC_RETURNS_RETAINED {
    xpc_object_t values = shim_xpc_copy_entitlements_for_self();
    return values && key ? xpc_dictionary_get_value(values, key) : nullptr;
}
DARWIN_SHIM(xpc_copy_entitlement_for_self)

// csops returns a compact XML plist with a trailing NUL regardless of the input plist's formatting.
static NSData *xml_blob(void) {
    static dispatch_once_t once;
    static NSData *result;
    dispatch_once(&once, ^{
        size_t size;
        const uint8_t *bytes = entitlements(darwin_main_image, &size);
        if (!bytes) {
            return;
        }
        @autoreleasepool {
            if (!objc_lookUpClass("NSPropertyListSerialization")) {
                dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_LAZY);
            }
            Class plist = objc_lookUpClass("NSPropertyListSerialization");
            NSData *data = [objc_lookUpClass("NSData") dataWithBytes:bytes + 8 length:size - 8];
            id values = [plist propertyListWithData:data options:0 format:NULL error:nil];
            if (!values) {
                return;
            }
            NSData *xml = [plist dataWithPropertyList:values format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
            const char *start = memmem(xml.bytes, xml.length, "<plist ", 7);
            if (!start) {
                return;
            }
            const char *end = (const char *)xml.bytes + xml.length;
            static const char header[] =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?><!DOCTYPE plist PUBLIC "
                "\"-//Apple//DTD PLIST 1.0//EN\" \"https://www.apple.com/DTDs/PropertyList-1.0.dtd\">";
            NSMutableData *out = [objc_lookUpClass("NSMutableData") dataWithLength:8 + sizeof(header) + (end - start)];
            char *text = out.mutableBytes;
            memcpy(text + 8, header, sizeof(header) - 1);
            size_t used = 8 + sizeof(header) - 1;
            for (const char *p = start; p < end;) {
                text[used++] = *p++;
                if (text[used - 1] == '>' && p < end && *p == '\n') {
                    const char *next = p + 1;
                    while (next < end && *next == '\t') {
                        ++next;
                    }
                    if (next == end || (*next == '<' && next[1] != '/')) {
                        p = next;
                    } else if (*next == '<' && (!strncmp(next, "</dict>", 7) || !strncmp(next, "</array>", 8) ||
                                                !strncmp(next, "</plist>", 8))) {
                        p = next;
                    }
                }
            }
            text[used++] = 0;
            OSWriteBigInt32(text, 0, DARWIN_CSMAGIC_ENTITLEMENTS);
            OSWriteBigInt32(text, 4, (uint32_t)used);
            out.length = used;
            result = out;
        }
    });
    return result;
}

int darwin_self_entitlements(bool der, void *buffer, size_t size) {
    size_t length = 0;
    const uint8_t *data;
    if (der) {
        data = darwin_signature_blob(darwin_main_image, DARWIN_CSSLOT_DER_ENTITLEMENTS, DARWIN_CSMAGIC_DER_ENTITLEMENTS,
                                     &length);
    } else {
        NSData *xml = xml_blob();
        length = xml.length;
        data = xml.bytes;
    }
    if (!data) {
        return 0;
    }
    if (size < length) {
        if (size >= 8 && buffer) {
            OSWriteBigInt32(buffer, 0, 0);
            OSWriteBigInt32(buffer, 4, (uint32_t)length);
        }
        return shim_fail(ERANGE);
    }
    if (!buffer) {
        return shim_fail(EFAULT);
    }
    memcpy(buffer, data, length);
    return 0;
}
