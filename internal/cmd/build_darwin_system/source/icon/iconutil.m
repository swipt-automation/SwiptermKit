#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include <dlfcn.h>
#include <getopt.h>
#include <errno.h>
#include "src/buildtools/iconset2icns.c"

@interface NSObject (IconServices)
+ (id)assetCatalogResourceWithURL:(NSURL *)url imageName:(NSString *)name error:(NSError **)error;
- (id)imageForSize:(CGSize)size scale:(CGFloat)scale;
- (CGImageRef)cgImage;
@end

enum { count = sizeof(elements) / sizeof(elements[0]) };

static unsigned points(unsigned i) {
    return atoi(elements[i].name + strlen("icon_"));
}

static unsigned scale(unsigned i) {
    return strstr(elements[i].name, "@2x") ? 2 : 1;
}

static NSData *encode_png(CGImageRef image) {
    NSMutableData *data = [NSMutableData data];
    CGImageDestinationRef dest = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)data,
                                                                 CFSTR("public.png"), 1, NULL);
    if (!dest) return nil;
    CGImageDestinationAddImage(dest, image, NULL);
    bool success = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    return success ? data : nil;
}

// macOS uses ic04 and ic05 for 16 and 32 point single-scale images.
// These hold four straight-alpha planes with an ICNS-specific PackBits variant.
static NSData *encode_argb(CGImageRef image) {
    unsigned width = (unsigned)CGImageGetWidth(image);
    unsigned length = width * width;
    uint8_t pixels[32 * 32 * 4];
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(pixels, width, width, 8, width * 4, color,
                                            kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(color);
    if (!ctx) return nil;
    CGContextSetBlendMode(ctx, kCGBlendModeCopy);
    CGContextDrawImage(ctx, CGRectMake(0, 0, width, width), image);
    CGContextRelease(ctx);
    NSMutableData *data = [NSMutableData dataWithBytes:"ARGB" length:4];
    for (unsigned channel = 0; channel < 4; ++channel) {
        uint8_t plane[32 * 32];
        for (unsigned j = 0; j < length; ++j) {
            unsigned alpha = pixels[4 * j];
            unsigned value = pixels[4 * j + channel];
            plane[j] = channel && alpha ? (255 * value + alpha / 2) / alpha : value;
        }
        unsigned i = 0;
        while (i < length) {
            unsigned start = i++;
            if (i + 1 < length && plane[start] == plane[i] && plane[i] == plane[i + 1]) {
                while (i < length && i - start < 130 && plane[i] == plane[start]) ++i;
                uint8_t run[] = {i - start + 125, plane[start]};
                [data appendBytes:run length:2];
            } else {
                while (i < length && i - start < 128) {
                    if (i + 2 < length && plane[i] == plane[i + 1] && plane[i] == plane[i + 2]) break;
                    ++i;
                }
                uint8_t literal = i - start - 1;
                [data appendBytes:&literal length:1];
                [data appendBytes:&plane[start] length:i - start];
            }
        }
    }
    return data;
}

static NSData *encode_element(CGImageRef image, unsigned i) {
    return points(i) <= 32 && scale(i) == 1 ? encode_argb(image) : encode_png(image);
}

static NSData *read_data(NSString *path) {
    size_t length;
    unsigned char *bytes = read_file(path.fileSystemRepresentation, &length);
    return bytes ? [NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES] : nil;
}

static unsigned image_index(CGImageRef image, unsigned factor) {
    if (image && CGImageGetWidth(image) == CGImageGetHeight(image)) {
        for (unsigned i = 0; i < count; ++i) {
            if (scale(i) == factor && points(i) * factor == CGImageGetWidth(image)) return i;
        }
    }
    return count;
}

static void read_iconset(NSString *source, NSData *__strong *images) {
    // macOS ImageIO preserves straight PNG components. The iOS decoder premultiplies by default.
    NSDictionary *options = @{@"kCGImageSourceCreateUnpremultipliedPNG": @YES};
    NSArray *files = [NSFileManager.defaultManager contentsOfDirectoryAtPath:source error:NULL];
    NSRegularExpression *pattern = [NSRegularExpression regularExpressionWithPattern:
        @"^icon(?:_?[0-9]+(?:x[0-9]+)?)?(?:@[12]x)?\\.(?i:png|jpg|jpeg|tif|tiff)$" options:0 error:NULL];
    for (NSString *file in files) {
        if (![pattern firstMatchInString:file options:0 range:NSMakeRange(0, file.length)]) continue;
        NSData *data = read_data([source stringByAppendingPathComponent:file]);
        if (!data) continue;
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, (__bridge CFDictionaryRef)options);
        if (!src) continue;
        CGImageRef image = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)options);
        unsigned index = image_index(image, [file containsString:@"@2x"] ? 2 : 1);
        if (index < count) images[index] = encode_element(image, index);
        CGImageRelease(image);
        CFRelease(src);
    }
}

static bool read_catalog(NSString *source, NSString *name, NSData *__strong *images) {
    if (!dlopen("/System/Library/PrivateFrameworks/IconServices.framework/IconServices", RTLD_LAZY | RTLD_LOCAL))
        return false;
    Class type = NSClassFromString(@"ISAssetCatalogResource");
    if (![type respondsToSelector:@selector(assetCatalogResourceWithURL:imageName:error:)]) return false;
    id resource = [type assetCatalogResourceWithURL:[NSURL fileURLWithPath:source] imageName:name error:NULL];
    if (![resource respondsToSelector:@selector(imageForSize:scale:)]) return false;
    for (unsigned i = 0; i < count; ++i) {
        id result = [resource imageForSize:CGSizeMake(points(i), points(i)) scale:scale(i)];
        if (![result respondsToSelector:@selector(cgImage)]) continue;
        CGImageRef image = [result cgImage];
        if (image_index(image, scale(i)) == i) images[i] = encode_element(image, i);
    }
    return true;
}

static NSData *icns(NSData *__strong *images, bool catalog, unsigned maxScale, unsigned maxPoints) {
    NSMutableDictionary<NSNumber *, NSData *> *chunks = [NSMutableDictionary dictionary];
    for (unsigned i = 0; i < count; ++i) {
        if (!images[i] || scale(i) > maxScale || points(i) > maxPoints) continue;
        uint32_t type;
        memcpy(&type, elements[i].type, 4);
        chunks[@(CFSwapInt32BigToHost(type))] = images[i];
    }
    if (!chunks.count) return nil;
    if (!catalog) {
        NSMutableDictionary *info = [NSMutableDictionary dictionary];
        info[@"name"] = @"icon";
        info[@"assetcatalog-reference"] = @{};
        chunks[@((uint32_t)'info')] = [NSKeyedArchiver archivedDataWithRootObject:info.copy requiringSecureCoding:YES error:NULL];
    }
    NSMutableData *out = [NSMutableData dataWithLength:8];
    for (NSNumber *key in chunks) {
        NSData *chunk = chunks[key];
        if (out.length + 8 + chunk.length > UINT32_MAX) return nil;
        uint8_t header[8];
        put_be32(header, key.unsignedIntValue);
        put_be32(header + 4, (uint32_t)(8 + chunk.length));
        [out appendBytes:header length:8];
        [out appendData:chunk];
    }
    memcpy(out.mutableBytes, "icns", 4);
    put_be32((unsigned char *)out.mutableBytes + 4, (uint32_t)out.length);
    return out;
}

static bool write_icns(NSData *__strong *images, NSString *path, bool catalog) {
    NSDictionary *env = NSProcessInfo.processInfo.environment;
    bool split = !catalog && [env[@"ICONCOMPILER_SEPARATE_HIDPI"] boolValue];
    bool base = !catalog && [env[@"ICONCOMPILER_GENERATE_BASE_SYSTEM_ICNS"] boolValue];
    for (unsigned factor = 2; factor > 0; --factor) {
        NSString *stem = path.stringByDeletingPathExtension;
        if (split && factor == 2) stem = [stem stringByAppendingString:@"@2x"];
        if (![icns(images, catalog, factor, 512) writeToFile:[stem stringByAppendingPathExtension:@"icns"] atomically:YES])
            return false;
        if (base && ![icns(images, catalog, factor, 128) writeToFile:[stem stringByAppendingPathExtension:@"licns"] atomically:YES])
            return false;
        if (!split) break;
    }
    return true;
}

// ImageIO's ICNS decoder premultiplies embedded PNGs on iOS even when its PNG decoder is configured not to.
static NSData *embedded_png(NSData *data, unsigned i) {
    const uint8_t *bytes = data.bytes;
    for (NSUInteger offset = 8; offset + 8 <= data.length;) {
        uint32_t length;
        memcpy(&length, bytes + offset + 4, 4);
        length = CFSwapInt32BigToHost(length);
        if (length < 8 || length > data.length - offset) return nil;
        if (length > 16 && !memcmp(bytes + offset, elements[i].type, 4) &&
            !memcmp(bytes + offset + 8, "\x89PNG\r\n\x1a\n", 8)) {
            return [data subdataWithRange:NSMakeRange(offset + 8, length - 8)];
        }
        offset += length;
    }
    return nil;
}

static bool write_iconset(NSData *data, NSString *path) {
    if (!data) return false;
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
    if (!src) return false;
    NSFileManager *manager = NSFileManager.defaultManager;
    NSString *tmp = [path.stringByDeletingLastPathComponent stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    bool written = false;
    if (CGImageSourceGetType(src) && CFEqual(CGImageSourceGetType(src), CFSTR("com.apple.icns")) &&
        [manager createDirectoryAtPath:tmp withIntermediateDirectories:YES attributes:nil error:NULL]) {
        for (size_t n = 0; n < CGImageSourceGetCount(src); ++n) {
            NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(src, n, NULL));
            CGImageRef image = CGImageSourceCreateImageAtIndex(src, n, NULL);
            unsigned i = image_index(image, [properties[(__bridge NSString *)kCGImagePropertyDPIWidth] intValue] == 144 ? 2 : 1);
            if (i < count) {
                NSString *file = [tmp stringByAppendingPathComponent:@(elements[i].name)];
                NSData *png = embedded_png(data, i) ?: encode_png(image);
                written = [png writeToFile:file atomically:NO];
            }
            CGImageRelease(image);
            if (i < count && !written) break;
        }
        if (written && rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation) != 0) {
            written = errno == ENOTEMPTY &&
                      renamex_np(tmp.fileSystemRepresentation, path.fileSystemRepresentation, RENAME_SWAP) == 0;
        }
        [manager removeItemAtPath:tmp error:NULL];
    }
    CFRelease(src);
    return written;
}

static int usage(void) {
    printf("Usage: iconutil --convert ( icns | iconset) [--output file] file [icon-name]\n");
    return 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        static const struct option options[] = {
            {"convert", required_argument, NULL, 'c'},
            {"output", required_argument, NULL, 'o'},
            {"help", no_argument, NULL, 'h'},
            {NULL, 0, NULL, 0}
        };
        if (argc == 1) return usage();
        NSString *format = nil, *output = nil;
        int ch;
        while ((ch = getopt_long(argc, argv, "c:o:h", options, NULL)) != -1) {
            if (ch == 'c') format = @(optarg);
            else if (ch == 'o') output = @(optarg);
            else return usage();
        }
        bool pack = [format isEqualToString:@"icns"];
        if (!pack && ![format isEqualToString:@"iconset"]) {
            fprintf(stderr, "Invalid arguments, --convert argument must be one of icns, iconset.\n");
            return 1;
        }
        if (output && ![output.pathExtension isEqualToString:format]) {
            fprintf(stderr, "Invalid arguments, --output argument. The file extension must equal %s.\n", format.UTF8String);
            return 1;
        }
        if (optind == argc) {
            fprintf(stderr, "Invalid arguments, no input file provided.\n");
            return 1;
        }
        NSString *input = @(argv[optind++]);
        NSString *name = optind < argc ? @(argv[optind++]) : nil;
        if (optind != argc) return usage();
        if (!name && [input.pathExtension.lowercaseString isEqualToString:@"car"]) {
            fprintf(stderr, "Invalid arguments, no input icon name provided.\n");
            return 1;
        }
        if (!output) {
            NSString *stem = name ? [input.stringByDeletingLastPathComponent stringByAppendingPathComponent:name]
                                  : input.stringByDeletingPathExtension;
            output = [stem stringByAppendingPathExtension:format];
        }
        BOOL directory;
        BOOL exists = [NSFileManager.defaultManager fileExistsAtPath:input isDirectory:&directory];
        NSData *images[count] = {};
        const char *error = NULL;
        if (name) {
            if (!exists) error = "Asset catalog file not found.";
            else if (!read_catalog(input, name, images)) {
                fprintf(stderr, "%s:Icon resource not found in asset catalog with name '%s'.\n", input.UTF8String, name.UTF8String);
                return 1;
            }
        } else if (pack) {
            if (!exists || !directory) error = "Iconset not found.";
            else if (![input.pathExtension.lowercaseString isEqualToString:@"iconset"]) error = "Invalid Iconset.";
            else read_iconset(input, images);
        } else if (!exists) error = "ICNS file not found.";
        if (!error && pack && !write_icns(images, output, name != nil)) error = "Failed to generate ICNS.";
        if (!error && !pack && !write_iconset(name ? icns(images, true, 2, 512) : read_data(input), output))
            error = "Failed to write iconset.";
        if (error) fprintf(stderr, "%s:%s\n", input.UTF8String, error);
        return error != NULL;
    }
}
