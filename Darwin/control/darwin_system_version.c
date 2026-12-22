#include "darwin_internal.h"

#include <uuid/uuid.h>

// UUIDv8 from the SHA-256 of the uncompressed system image. The version files live outside that image.
static void system_build_id(uuid_string_t text) {
    const char *digest = swipterm_darwin_system_digest();
    uuid_t id;
    for (size_t i = 0; i < sizeof(id); ++i) {
        sscanf(digest + i * 2, "%2hhx", &id[i]);
    }
    id[6] = (id[6] & 0x0f) | 0x80;
    id[8] = (id[8] & 0x3f) | 0x80;
    uuid_unparse_upper(id, text);
}

const char *darwin_identity_system_version(bool compat) {
    static _Thread_local char plist[1024];
    const darwin_identity *identity = darwin_identity_current();
    const char *version = compat ? "10.16" : identity->product_version;
    uuid_string_t build_id;
    system_build_id(build_id);
    snprintf(plist, sizeof(plist),
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
             "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
             "<plist version=\"1.0\">\n<dict>\n"
             "\t<key>BuildID</key>\n\t<string>%s</string>\n"
             "\t<key>ProductBuildVersion</key>\n\t<string>%s</string>\n"
             "\t<key>ProductCopyright</key>\n\t<string>1983-2026 Apple Inc.</string>\n"
             "\t<key>ProductName</key>\n\t<string>macOS</string>\n"
             "\t<key>ProductUserVisibleVersion</key>\n\t<string>%s</string>\n"
             "\t<key>ProductVersion</key>\n\t<string>%s</string>\n"
             "\t<key>iOSSupportVersion</key>\n\t<string>%s</string>\n"
             "</dict>\n</plist>\n",
             build_id, identity->build_version, version, version, identity->ios_support_version);
    return plist;
}
