#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>

#include "swipterm.h"

extern void swipterm_register_application(NSURL *url, BOOL add);

// Register document packages for the calling process only. The host's Launch Services database
// knows nothing about applications installed in the container.
SWIPTERM_EXPORT OSStatus LSRegisterURL(CFURLRef url, Boolean update) {
    NSURL *bundle = (__bridge NSURL *)url;
    if (!bundle.isFileURL) {
        return paramErr;
    }
    NSURL *info = [bundle URLByAppendingPathComponent:@"Contents/Info.plist"];
    NSDictionary *properties = [NSDictionary dictionaryWithContentsOfURL:info error:nil];
    if (properties == nil) {
        return kLSNoRegistrationInfoErr;
    }
    BOOL application = [properties[@"CFBundlePackageType"] isEqual:@"APPL"];
    if (application) swipterm_register_application(bundle, YES);
    NSArray *declarations = properties[@"UTExportedTypeDeclarations"];
    if (![declarations isKindOfClass:NSArray.class]) {
        return application ? noErr : kLSNoRegistrationInfoErr;
    }
    NSMutableDictionary *types = [NSMutableDictionary dictionary];
    for (NSDictionary *entry in declarations) {
        if (![entry isKindOfClass:NSDictionary.class]) {
            continue;
        }
        id parents = entry[@"UTTypeConformsTo"];
        NSString *identifier = entry[@"UTTypeIdentifier"];
        NSDictionary *tags = entry[@"UTTypeTagSpecification"];
        if (![identifier isKindOfClass:NSString.class] || ![tags isKindOfClass:NSDictionary.class] ||
            !([parents isEqual:@"com.apple.package"] ||
              ([parents isKindOfClass:NSArray.class] && [parents containsObject:@"com.apple.package"]))) {
            continue;
        }
        id extensions = tags[@"public.filename-extension"];
        if ([extensions isKindOfClass:NSString.class]) {
            extensions = @[ extensions ];
        }
        if ([extensions isKindOfClass:NSArray.class]) {
            for (NSString *extension in extensions) {
                if ([extension isKindOfClass:NSString.class] && extension.length != 0) {
                    types[extension.lowercaseString] = identifier;
                }
            }
        }
    }
    if (types.count == 0) {
        return application ? noErr : kLSNoRegistrationInfoErr;
    }
    @synchronized (NSURL.class) {
        NSMutableDictionary *registered = [objc_getAssociatedObject(NSURL.class, SWIPTERM_PACKAGE_TYPES) mutableCopy]
            ?: [NSMutableDictionary dictionary];
        for (NSString *extension in types) {
            if (update || registered[extension] == nil) {
                registered[extension] = types[extension];
            }
        }
        objc_setAssociatedObject(NSURL.class, SWIPTERM_PACKAGE_TYPES, registered, OBJC_ASSOCIATION_COPY);
    }
    return noErr;
}
