#include "darwin_internal.h"

const char *darwin_identity_system_version(bool compat) {
    static _Thread_local char plist[1024];
    const darwin_identity *identity = darwin_identity_current();
    const char *version = compat ? "10.16" : identity->product_version;
    snprintf(plist, sizeof(plist),
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
             "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
             "<plist version=\"1.0\">\n<dict>\n"
             "\t<key>ProductBuildVersion</key>\n\t<string>%s</string>\n"
             "\t<key>ProductCopyright</key>\n\t<string>1983-2026 Apple Inc.</string>\n"
             "\t<key>ProductName</key>\n\t<string>macOS</string>\n"
             "\t<key>ProductUserVisibleVersion</key>\n\t<string>%s</string>\n"
             "\t<key>ProductVersion</key>\n\t<string>%s</string>\n"
             "\t<key>iOSSupportVersion</key>\n\t<string>%s</string>\n"
             "</dict>\n</plist>\n",
             identity->build_version, version, version, identity->ios_support_version);
    return plist;
}
