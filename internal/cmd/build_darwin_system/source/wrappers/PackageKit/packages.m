#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <compression.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>
#include "swipterm.h"

SWIPTERM_EXPORT NSString *const PKInstallErrorDomain = @"PKInstallErrorDomain";

static BOOL fail(NSError **error, NSInteger code, NSString *description) {
    if (error) *error = [NSError errorWithDomain:PKInstallErrorDomain code:code
                                        userInfo:@{NSLocalizedDescriptionKey:description}];
    return NO;
}

SWIPTERM_EXPORT
@interface PKBundleComponentVersion : NSObject
@property(copy) NSString *bundleVersion;
@property(copy) NSString *shortVersionString;
@property(copy) NSString *sourceVersion;
@end

@implementation PKBundleComponentVersion
- (instancetype)initWithAttributes:(NSDictionary *)attributes forOnDiskComponent:(BOOL)onDisk {
    if ((self = [super init])) {
        _bundleVersion = [attributes[@"CFBundleVersion"] description];
        _shortVersionString = [attributes[@"CFBundleShortVersionString"] description];
        _sourceVersion = [attributes[onDisk ? @"BuildMachineOSBuild" : @"SourceVersion"] description];
    }
    return self;
}
+ (instancetype)bundleComponentVersionWithOnDiskCFBundle:(CFBundleRef)bundle {
    if (!bundle) return nil;
    NSDictionary *info = (__bridge NSDictionary *)CFBundleGetInfoDictionary(bundle);
    return info ? [[self alloc] initWithAttributes:info forOnDiskComponent:YES] : nil;
}
- (NSComparisonResult)compare:(PKBundleComponentVersion *)other {
    NSString *a = self.bundleVersion ?: self.shortVersionString ?: @"";
    NSString *b = other.bundleVersion ?: other.shortVersionString ?: @"";
    return [a compare:b options:NSNumericSearch];
}
@end

@interface PKBundleComponent : NSObject
@property(copy) NSString *identifier;
@property(copy) NSString *bundlePath;
@property(strong) PKBundleComponentVersion *bundleVersion;
@end
@implementation PKBundleComponent
@end

static uint64_t number(const uint8_t *p) {
    uint64_t value;
    memcpy(&value, p, sizeof(value));
    return CFSwapInt64BigToHost(value);
}

static NSString *value(NSXMLElement *element, NSString *child) {
    return [element elementsForName:child].firstObject.stringValue;
}

SWIPTERM_EXPORT
@interface PKPackage : NSObject
@property(copy) NSURL *URL;
@property(copy) NSString *packageIdentifier;
@property(copy) NSString *version;
@property(copy) NSString *prefix;
@property(copy) NSArray<PKBundleComponent *> *components;
@property(strong) NSData *archive;
@property NSRange payload;
@property(copy) NSDictionary *packageInfo;
@end

@implementation PKPackage
+ (instancetype)packageWithURL:(NSURL *)url {
    NSData *archive = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedAlways error:nil];
    const uint8_t *bytes = archive.bytes;
    if (archive.length < 28 || memcmp(bytes, "xar!\0\34\0\1", 8) != 0) return nil;
    uint64_t packed = number(bytes + 8), size = number(bytes + 16);
    if (!packed || packed > archive.length - 28 || !size || size > 16 * 1024 * 1024) return nil;
    NSMutableData *data = [NSMutableData dataWithLength:size];
    uLongf length = size;
    if (uncompress(data.mutableBytes, &length, bytes + 28, packed) != Z_OK || length != size) return nil;
    NSXMLDocument *toc = [[NSXMLDocument alloc] initWithData:data options:NSXMLNodeLoadExternalEntitiesNever error:nil];
    NSRange payload = NSMakeRange(0, 0);
    NSXMLElement *info = nil;
    NSUInteger heap = 28 + packed;
    for (NSXMLElement *file in [toc nodesForXPath:@"/xar/toc/file" error:nil]) {
        NSString *name = value(file, @"name");
        if (![name isEqual:@"PackageInfo"] && ![name isEqual:@"Payload"]) continue;
        NSXMLElement *entry = [file elementsForName:@"data"].firstObject;
        uint64_t offset = value(entry, @"offset").longLongValue;
        uint64_t count = value(entry, @"length").longLongValue;
        if (offset > archive.length - heap || count > archive.length - heap - offset || count == 0) return nil;
        NSRange range = NSMakeRange(heap + offset, count);
        if ([name isEqual:@"Payload"]) {
            payload = range;
        } else {
            if (count > 16 * 1024 * 1024) return nil;
            NSXMLDocument *xml = [[NSXMLDocument alloc] initWithData:[archive subdataWithRange:range]
                                                              options:NSXMLNodeLoadExternalEntitiesNever error:nil];
            info = xml.rootElement;
        }
    }
    NSString *identifier = [info attributeForName:@"identifier"].stringValue;
    if (!identifier.length || [identifier containsString:@"/"] || !payload.length) return nil;
    PKPackage *package = [self new];
    package.URL = url;
    package.archive = archive;
    package.payload = payload;
    package.packageIdentifier = identifier;
    package.version = [info attributeForName:@"version"].stringValue;
    package.prefix = [info attributeForName:@"system-volume-group-install-location"].stringValue;
    if ([identifier hasPrefix:@"com.apple.pkg.CoreTypes."]) package.prefix = @"/Library/Apple";
    package.packageInfo = @{@"identifier":identifier, @"version":package.version ?: @""};
    NSMutableArray *components = [NSMutableArray array];
    for (NSXMLElement *group in [info elementsForName:@"bundle-version"]) {
        for (NSXMLElement *item in [group elementsForName:@"bundle"]) {
            NSMutableDictionary *attributes = [NSMutableDictionary dictionary];
            for (NSXMLNode *attribute in item.attributes) attributes[attribute.name] = attribute.stringValue;
            PKBundleComponent *component = [PKBundleComponent new];
            component.identifier = attributes[@"id"];
            component.bundlePath = [attributes[@"path"] stringByStandardizingPath];
            component.bundleVersion = [[PKBundleComponentVersion alloc] initWithAttributes:attributes forOnDiskComponent:NO];
            [components addObject:component];
        }
    }
    package.components = components;
    return package;
}
+ (instancetype)packageWithPath:(NSString *)path { return [self packageWithURL:[NSURL fileURLWithPath:path]]; }
- (NSString *)path { return _URL.path; }
- (NSString *)identifier { return self.packageIdentifier; }
- (void)enumerateBundleComponentsUsingBlock:(void (^)(PKBundleComponent *, PKBundleComponent *, BOOL *))block {
    BOOL stop = NO;
    for (PKBundleComponent *component in _components) {
        block(component, nil, &stop);
        if (stop) break;
    }
}
- (BOOL)matchesImportedPackage {
    NSString *path = [@"/private/var/db/receipts" stringByAppendingPathComponent:[_packageIdentifier stringByAppendingPathExtension:@"plist"]];
    NSDictionary *receipt = [NSDictionary dictionaryWithContentsOfFile:path];
    if (![_version isEqual:receipt[@"PackageVersion"]] || _archive.length > UINT32_MAX) return NO;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(_archive.bytes, (CC_LONG)_archive.length, digest);
    return [[NSData dataWithBytes:digest length:sizeof(digest)] isEqual:receipt[@"PackageFileSHA256"]];
}

// bsdtar decodes gzip and cpio. PBZX consists of independently compressed
// xz chunks, which must be unpacked before feeding cpio to the guest tool.
- (BOOL)writePayload:(NSFileHandle *)file error:(NSError **)error {
    const uint8_t *cursor = (const uint8_t *)_archive.bytes + _payload.location;
    const uint8_t *end = cursor + _payload.length;
    if (_payload.length < 12) return fail(error, EINVAL, @"Truncated package payload");
    if (memcmp(cursor, "pbzx", 4)) {
        NSData *part = [NSData dataWithBytesNoCopy:(void *)cursor length:_payload.length freeWhenDone:NO];
        return [file writeData:part error:error];
    }
    uint64_t block = number(cursor + 4);
    cursor += 12;
    while (cursor < end) {
        @autoreleasepool {
            if (end - cursor < 16) return fail(error, EINVAL, @"Truncated PBZX header");
            uint64_t unpacked = number(cursor), packed = number(cursor + 8);
            cursor += 16;
            if (!unpacked || !packed || packed > unpacked || unpacked > block || block > 16 << 20 ||
                packed > (uint64_t)(end - cursor)) return fail(error, EINVAL, @"Invalid PBZX chunk size");
            NSMutableData *data = [NSMutableData dataWithLength:unpacked + 1];
            if (packed == unpacked) memcpy(data.mutableBytes, cursor, packed);
            else if (compression_decode_buffer(data.mutableBytes, unpacked + 1, cursor, packed, nullptr, COMPRESSION_LZMA) != unpacked)
                return fail(error, EINVAL, @"Damaged PBZX chunk");
            data.length = unpacked;
            if (![file writeData:data error:error]) return NO;
            cursor += packed;
        }
    }
    return YES;
}
- (BOOL)installAtPath:(NSString *)path error:(NSError **)error {
    if (![NSFileManager.defaultManager createDirectoryAtPath:path withIntermediateDirectories:YES attributes:nil error:error]) return NO;
    NSString *temp = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    int fd = open(temp.fileSystemRepresentation, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return fail(error, errno, @"Cannot stage package payload");
    unlink(temp.fileSystemRepresentation);
    NSFileHandle *file = [[NSFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES];
    if (![self writePayload:file error:error] || ![file seekToOffset:0 error:error]) return NO;
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/bsdtar"];
    task.arguments = @[@"-xf", @"-", @"--no-same-owner", @"-C", path];
    task.standardInput = file;
    if (![task launchAndReturnError:error]) return NO;
    [task waitUntilExit];
    return task.terminationStatus == 0 || fail(error, EIO, @"Package extraction failed");
}
@end

SWIPTERM_EXPORT
@interface PKPackageSpecifier : NSObject
@property(strong) PKPackage *package;
@property(copy) NSString *prefixPath;
@end
@implementation PKPackageSpecifier
- (instancetype)initWithPackage:(PKPackage *)package {
    if ((self = [super init])) _package = package;
    return self;
}
@end

SWIPTERM_EXPORT
@interface PKInstallRequest : NSObject
@property(copy) NSArray<PKPackageSpecifier *> *packages;
@property(copy) NSString *destination;
@property NSInteger minimumRequiredTrustLevel;
@property void *authorization;
@end
@implementation PKInstallRequest
+ (instancetype)requestWithPackages:(NSArray *)packages destination:(id)destination {
    PKInstallRequest *request = [self new];
    request.packages = packages;
    request.destination = [destination isKindOfClass:NSURL.class] ? [destination path] : destination;
    return request;
}
- (BOOL)performPreflightCheckReturningError:(NSError **)error {
    if (!_packages.count || !_destination.isAbsolutePath) return fail(error, EINVAL, @"Invalid installation destination");
    for (PKPackageSpecifier *item in _packages) {
        if (!item.package.payload.length || [item.prefixPath.pathComponents containsObject:@".."])
            return fail(error, EINVAL, @"Invalid package or prefix");
    }
    return YES;
}
- (BOOL)evaluateTrustReturningError:(NSError **)error {
    for (PKPackageSpecifier *item in _packages) {
        if (![item.package matchesImportedPackage]) return fail(error, EACCES, @"Package differs from the imported Xcode component");
    }
    return YES;
}
@end

@protocol PackageDelegate
- (void)installClientDidBegin:(id)client;
- (void)installClient:(id)client currentState:(NSInteger)state package:(id)package progress:(double)progress timeRemaining:(double)remaining;
- (void)installClient:(id)client didFailWithError:(NSError *)error;
- (void)installClientDidFinish:(id)client;
@end

SWIPTERM_EXPORT
@interface PKInstallClient : NSObject
@property(strong) PKInstallRequest *request;
@property(weak) id<NSObject, PackageDelegate> delegate;
@end
@implementation PKInstallClient
- (instancetype)initWithRequest:(PKInstallRequest *)request delegate:(id)delegate options:(NSUInteger)options error:(NSError **)error {
    (void)options;
    if (![request performPreflightCheckReturningError:error] || ![request evaluateTrustReturningError:error]) return nil;
    if ((self = [super init])) {
        _request = request;
        _delegate = delegate;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ [self install]; });
    }
    return self;
}
- (void)install {
    id<NSObject, PackageDelegate> delegate = self.delegate;
    if ([delegate respondsToSelector:@selector(installClientDidBegin:)]) [delegate installClientDidBegin:self];
    NSUInteger count = 0;
    for (PKPackageSpecifier *item in _request.packages) {
        NSString *prefix = item.package.prefix ?: item.prefixPath ?: @"";
        NSString *destination = [_request.destination stringByAppendingPathComponent:prefix];
        NSError *error = nil;
        if (![item.package installAtPath:destination error:&error]) {
            [delegate installClient:self didFailWithError:error];
            return;
        }
        ++count;
        if ([delegate respondsToSelector:@selector(installClient:currentState:package:progress:timeRemaining:)]) {
            [delegate installClient:self currentState:1 package:item.package progress:(double)count / _request.packages.count timeRemaining:0];
        }
    }
    [delegate installClientDidFinish:self];
}
@end
