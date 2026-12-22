#import "darwin_storage.h"
#import <CommonCrypto/CommonDigest.h>
#include "darwin_namespace.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

static NSData *file_digest(NSString *path, NSError **error) {
    NSInputStream *stream = [NSInputStream inputStreamWithFileAtPath:path];
    CC_SHA512_CTX context;
    CC_SHA384_Init(&context);
    [stream open];
    uint8_t buffer[65536];
    NSInteger n;
    while ((n = [stream read:buffer maxLength:sizeof(buffer)]) > 0) CC_SHA384_Update(&context, buffer, (CC_LONG)n);
    if (n < 0) *error = stream.streamError;
    [stream close];
    if (n < 0) return nil;
    unsigned char digest[CC_SHA384_DIGEST_LENGTH];
    CC_SHA384_Final(digest, &context);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}

static bool component_name(NSString *value) {
    return [value isKindOfClass:NSString.class] && value.length && ![value containsString:@"/"] &&
           ![value isEqual:@"."] && ![value isEqual:@".."] && strlen(value.UTF8String) == [value lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
}

static bool matches_chip(NSDictionary *identity) {
    const darwin_identity *mac = darwin_identity_current();
    NSString *chip = identity[@"Cryptex1,ChipID"];
    NSString *product = identity[@"Cryptex1,ProductClass"];
    if (![chip isKindOfClass:NSString.class] || ![product isKindOfClass:NSString.class]) return false;
    NSScanner *scanner = [NSScanner scannerWithString:chip];
    unsigned int value;
    if (![scanner scanHexInt:&value] || !scanner.isAtEnd || value != mac->cryptex_chip) return false;
    scanner = [NSScanner scannerWithString:product];
    return [scanner scanHexInt:&value] && scanner.isAtEnd && value == mac->cryptex_product_class &&
           [identity[@"Cryptex1,Type"] isEqual:@(mac->cryptex_type)];
}

// The manifest is part of the archive authenticated by the signed catalog. Only the controller writes the resulting
// installation record. A guest-provided reference is not evidence of authenticity.
NSDictionary *darwin_component_verify(NSString *data, NSError **error) {
    NSString *restore = [data stringByAppendingPathComponent:@"Restore"];
    NSString *path = [restore stringByAppendingPathComponent:@"BuildManifest.plist"];
    if (access(path.fileSystemRepresentation, R_OK)) return storage_failure(error, errno);
    NSDictionary *manifest = [NSDictionary dictionaryWithContentsOfURL:[NSURL fileURLWithPath:path] error:error];
    if (!manifest) return nil;
    for (NSDictionary *identity in manifest[@"BuildIdentities"]) {
        NSDictionary *files = identity[@"Manifest"];
        NSString *dmg = files[@"Cryptex1,GenericDmg"][@"Info"][@"Path"];
        if (!dmg || !matches_chip(identity)) continue;
        NSString *variant = identity[@"Info"][@"Variant"];
        if (!variant.length || !component_name(dmg)) return storage_failure(error, EINVAL);
        for (NSDictionary *entry in files.allValues) {
            NSString *relative = entry[@"Info"][@"Path"];
            if (!relative.length || relative.isAbsolutePath || [relative.pathComponents containsObject:@".."]) {
                return storage_failure(error, EINVAL);
            }
            NSString *file = [restore stringByAppendingPathComponent:relative];
            char resolved[PATH_MAX];
            if (!realpath(file.fileSystemRepresentation, resolved) ||
                ![@(resolved) isEqual:file]) return storage_failure(error, EINVAL);
            NSData *digest = file_digest(file, error);
            if (!digest) return nil;
            if (![digest isEqual:entry[@"Digest"]]) return storage_failure(error, EAUTH);
        }
        NSString *infoFile = files[@"Cryptex1,CryptexInfoPlist"][@"Info"][@"Path"];
        if (!infoFile.length) return storage_failure(error, EINVAL);
        NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[restore stringByAppendingPathComponent:infoFile]];
        NSString *bundle = info[@"CFBundleIdentifier"];
        NSString *version = info[@"CFBundleVersion"];
        if (!component_name(bundle) || !component_name(version)) return storage_failure(error, EINVAL);
        return @{@"image":[@"Restore" stringByAppendingPathComponent:dmg], @"variant":variant,
                 @"bundle":bundle, @"version":version, @"digest":files[@"Cryptex1,GenericDmg"][@"Digest"],
                 @"installation":NSUUID.UUID.UUIDString};
    }
    return storage_failure(error, ESRCH);
}

id darwin_component_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred, NSError **error) {
    NSString *data = request[@"directory"];
    if (![data isKindOfClass:NSString.class] || !data.isAbsolutePath) return storage_failure(error, EINVAL);
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(container, data.fileSystemRepresentation, true, &node) || !node.exists ||
        strcmp(node.mount->guest, ASSET_ROOT.UTF8String) || !S_ISDIR(node.host.st_mode)) return storage_failure(error, ENOENT);
    data = @(node.guest);
    NSString *asset = data.stringByDeletingLastPathComponent;
    NSString *type = asset.stringByDeletingLastPathComponent.lastPathComponent;
    if (![data.lastPathComponent isEqual:@"AssetData"] || ![asset.pathExtension isEqual:@"asset"] ||
        ![asset.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent isEqual:ASSET_ROOT]) {
        return storage_failure(error, ENOENT);
    }
    NSString *state = [[@(container->data_path) stringByAppendingPathComponent:ASSET_STATE] stringByAppendingPathComponent:type];
    NSString *receipt = [state stringByAppendingPathComponent:asset.lastPathComponent.stringByDeletingPathExtension];
    NSDictionary *record = [NSDictionary dictionaryWithContentsOfFile:[receipt stringByAppendingPathComponent:@"Record.plist"]];
    NSDictionary *component = record[@"component"];
    if (!component.count) return storage_failure(error, ENOENT);
    if (![component[@"variant"] isEqual:request[@"variant"]]) return storage_failure(error, ESRCH);
    NSString *source = [data stringByAppendingPathComponent:component[@"image"]];
    NSString *image = [@(container->data_path) stringByAppendingString:source];
    NSString *volume = [receipt stringByAppendingPathComponent:@"Volume"];
    struct stat st;
    if (lstat(image.fileSystemRepresentation, &st) || !S_ISREG(st.st_mode) ||
        st.st_ino != [record[@"inode"] unsignedLongLongValue] || st.st_size != [record[@"size"] longLongValue] ||
        st.st_mtimespec.tv_sec != [record[@"mtime"] longLongValue] ||
        st.st_mtimespec.tv_nsec != [record[@"nsec"] longValue]) return storage_failure(error, EAUTH);
    NSString *op = request[@"operation"];
    if ([op isEqual:@"component.resolve"] || [op isEqual:@"component.authenticate"]) return component[@"installation"];
    if (![component[@"installation"] isEqual:request[@"installation"]]) return storage_failure(error, EAUTH);
    if ([op isEqual:@"component.unmount"]) {
        for (NSDictionary *entry in darwin_image_request(container, @{@"operation":@"images"}, cred, error)) {
            if (![source isEqual:entry[@"source"]]) continue;
            if (entry[@"mount"]) {
                int code = darwin_unmount_device(container, [entry[@"device"] intValue], cred->uid, [request[@"force"] boolValue]);
                if (code) return storage_failure(error, code);
            }
            return darwin_image_request(container, @{@"operation":@"eject", @"source":source}, cred, error);
        }
        return storage_failure(error, ENODEV);
    }
    if (![op isEqual:@"component.mount"]) return storage_failure(error, ENOTSUP);
    NSString *path = [NSString stringWithFormat:@"/private/var/run/com.apple.security.cryptexd/mnt/%@-v%@.%@",
                       component[@"bundle"], component[@"version"], [NSUUID.UUID.UUIDString substringToIndex:6]];
    return darwin_image_mount(container, source, volume, path, cred, error);
}
