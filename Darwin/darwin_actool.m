#include "darwin_internal.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <dlfcn.h>
#import <objc/runtime.h>

static NSString *const actool_bundle_version = @"25408";
static NSString *const actool_short_version = @"27.2";

// MARK: - CoreUI vocabulary

// Rendition attributes (kCRTheme*Name) in the key format Xcode writes for iOS catalogs.
enum : uint16_t {
    ATTRIBUTE_ELEMENT = 1,
    ATTRIBUTE_PART = 2,
    ATTRIBUTE_APPEARANCE = 7,
    ATTRIBUTE_DIMENSION1 = 8,
    ATTRIBUTE_DIMENSION2 = 9,
    ATTRIBUTE_SCALE = 12,
    ATTRIBUTE_LOCALIZATION = 13,
    ATTRIBUTE_IDIOM = 15,
    ATTRIBUTE_SUBTYPE = 16,
    ATTRIBUTE_IDENTIFIER = 17,
    ATTRIBUTE_GAMUT = 24,
};

static const uint16_t key_format[] = {
    ATTRIBUTE_APPEARANCE, ATTRIBUTE_LOCALIZATION, ATTRIBUTE_SCALE,      ATTRIBUTE_IDIOM,
    ATTRIBUTE_SUBTYPE,    ATTRIBUTE_DIMENSION2,   ATTRIBUTE_DIMENSION1, ATTRIBUTE_GAMUT,
    ATTRIBUTE_IDENTIFIER, ATTRIBUTE_ELEMENT,      ATTRIBUTE_PART,
};
enum : size_t { KEY_COUNT = sizeof(key_format) / sizeof(key_format[0]) };

enum : uint16_t {
    ELEMENT_ASSET = 85,
    PART_IMAGE = 181,
    PART_COLOR = 217,
    PART_MULTISIZE = 218,
    PART_ICON = 220,
};

enum : uint16_t {
    IDIOM_UNIVERSAL = 0,
    IDIOM_PHONE = 1,
    IDIOM_PAD = 2,
    IDIOM_TV = 3,
    IDIOM_CAR = 4,
    IDIOM_WATCH = 5,
    IDIOM_MARKETING = 6,
    IDIOM_MAC = 7,
    IDIOM_VISION = 8,
};

enum : uint16_t {
    APPEARANCE_ANY = 0,
    APPEARANCE_DARK = 1,
    APPEARANCE_HIGH_CONTRAST_ANY = 2,
    APPEARANCE_HIGH_CONTRAST_DARK = 3,
    APPEARANCE_LIGHT = 4,
    APPEARANCE_HIGH_CONTRAST_LIGHT = 5,
    APPEARANCE_TINTABLE = 10,
};

static NSString *appearance_name(uint16_t appearance) {
    switch (appearance) {
    case APPEARANCE_DARK:
        return @"UIAppearanceDark";
    case APPEARANCE_HIGH_CONTRAST_ANY:
        return @"UIAppearanceHighContrastAny";
    case APPEARANCE_HIGH_CONTRAST_DARK:
        return @"UIAppearanceHighContrastDark";
    case APPEARANCE_LIGHT:
        return @"UIAppearanceLight";
    case APPEARANCE_HIGH_CONTRAST_LIGHT:
        return @"UIAppearanceHighContrastLight";
    case APPEARANCE_TINTABLE:
        return @"ISAppearanceTintable";
    default:
        return @"UIAppearanceAny";
    }
}

enum : uint32_t {
    LAYOUT_ONE_PART_SCALE = 12,
    LAYOUT_DATA = 1000,
};

enum : uint64_t {
    COLOR_SPACE_SRGB = 1,
    COLOR_SPACE_GRAY_GAMMA_22 = 2,
    COLOR_SPACE_DISPLAY_P3 = 3,
    COLOR_SPACE_EXTENDED_SRGB = 4,
    COLOR_SPACE_EXTENDED_LINEAR_SRGB = 5,
    COLOR_SPACE_EXTENDED_GRAY = 6,
};

// MARK: - Model

typedef struct {
    uint16_t values[KEY_COUNT];
} rendition_key;

static void key_set(rendition_key *key, uint16_t attribute, uint16_t value) {
    for (size_t index = 0; index < KEY_COUNT; ++index) {
        if (key_format[index] == attribute) {
            key->values[index] = value;
        }
    }
}

@interface ACRendition : NSObject
@property(nonatomic, copy) NSString *facet;
@property(nonatomic) uint16_t facetPart;
@property(nonatomic) rendition_key key;
@property(nonatomic, strong) NSData *csi;
@end

@implementation ACRendition
@end

@interface ACNotice : NSObject
@property(nonatomic, copy) NSString *kind;
@property(nonatomic, copy) NSString *path;
@property(nonatomic, copy) NSString *message;
@end

@implementation ACNotice
@end

typedef enum : int {
    OUTPUT_HUMAN,
    OUTPUT_XML,
    OUTPUT_BINARY,
} output_format;

@interface ACTool : NSObject
@property(nonatomic) darwin_builtin_run *run;
@property(nonatomic) output_format format;
@property(nonatomic) BOOL printVersion;
@property(nonatomic) BOOL printTagCombinations;
@property(nonatomic) BOOL showNotices;
@property(nonatomic) BOOL showWarnings;
@property(nonatomic) BOOL includeAllAppIcons;
@property(nonatomic) BOOL swiftSymbolExtensions;
@property(nonatomic, copy) NSString *compileDirectory;
@property(nonatomic, copy) NSString *partialInfoPlist;
@property(nonatomic, copy) NSString *dependencyInfo;
@property(nonatomic, copy) NSString *appIcon;
@property(nonatomic, copy) NSString *accentColor;
@property(nonatomic, copy) NSString *platform;
@property(nonatomic, copy) NSString *deploymentTarget;
@property(nonatomic, copy) NSString *swiftSymbols;
@property(nonatomic, copy) NSString *objcSymbols;
@property(nonatomic, copy) NSString *symbolIndex;
@property(nonatomic, strong) NSMutableArray<NSString *> *alternateIcons;
@property(nonatomic, strong) NSMutableOrderedSet<NSString *> *targetDevices;
@property(nonatomic, strong) NSMutableArray<NSString *> *inputs;
@property(nonatomic, strong) NSMutableArray<ACNotice *> *notices;
@property(nonatomic, strong) NSMutableArray<NSString *> *outputs;
@property(nonatomic, strong) NSMutableArray<ACRendition *> *renditions;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSNumber *> *identifiers;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *iconSets;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *colorSets;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *imageSets;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *dataSets;
@property(nonatomic, strong) NSMutableSet<NSString *> *colorsWithValues;
@property(nonatomic, strong) NSMutableArray<NSArray<NSString *> *> *tagCombinations;
@property(nonatomic, strong) NSMutableDictionary *partialPlist;
@end

@implementation ACTool
@end

static void notice(ACTool *tool, NSString *kind, NSString *path, NSString *format, ...) NS_FORMAT_FUNCTION(4, 5);
static void notice(ACTool *tool, NSString *kind, NSString *path, NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    ACNotice *entry = [ACNotice new];
    entry.kind = kind;
    entry.path = path;
    entry.message = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    [tool.notices addObject:entry];
}

static BOOL has_errors(ACTool *tool) {
    for (ACNotice *entry in tool.notices) {
        if ([entry.kind isEqualToString:@"error"]) {
            return YES;
        }
    }
    return NO;
}

// MARK: - CoreUI access

static BOOL coreui_load(void) {
    static BOOL loaded;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        loaded = dlopen("/System/Library/PrivateFrameworks/CoreUI.framework/CoreUI", RTLD_NOW) != nullptr &&
                 objc_getClass("CSIGenerator") != Nil && objc_getClass("CUIMutableCommonAssetStorage") != Nil;
    });
    return loaded;
}

typedef struct CGSVGDocument *CGSVGDocumentRef;
static CGSVGDocumentRef (*svg_create)(CFDataRef data, CFDictionaryRef options);
static CGSize (*svg_canvas_size)(CGSVGDocumentRef document);
static void (*svg_draw)(CGContextRef context, CGSVGDocumentRef document);

static BOOL coresvg_load(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *handle = dlopen("/System/Library/PrivateFrameworks/CoreSVG.framework/CoreSVG", RTLD_NOW);
        if (handle != nullptr) {
            svg_create = (CGSVGDocumentRef(*)(CFDataRef, CFDictionaryRef))dlsym(handle, "CGSVGDocumentCreateFromData");
            svg_canvas_size = (CGSize(*)(CGSVGDocumentRef))dlsym(handle, "CGSVGDocumentGetCanvasSize");
            svg_draw = (void (*)(CGContextRef, CGSVGDocumentRef))dlsym(handle, "CGContextDrawSVGDocument");
        }
    });
    return svg_create != nullptr && svg_canvas_size != nullptr && svg_draw != nullptr;
}

@protocol ACBitmapWrapper <NSObject>
- (instancetype)initWithPixelWidth:(unsigned)width pixelHeight:(unsigned)height;
- (CGContextRef)bitmapContext;
- (void)setSourceAlphaInfo:(unsigned)info;
@end

@protocol ACGenerator <NSObject>
- (instancetype)initWithCanvasSize:(CGSize)size sliceCount:(unsigned)slices layout:(short)layout;
- (instancetype)initWithColorNamed:(NSString *)name colorSpaceID:(unsigned long long)space components:(NSArray *)components;
- (instancetype)initWithColorNamed:(NSString *)name
                      colorSpaceID:(unsigned long long)space
                        components:(NSArray *)components
      linkedToSystemColorWithName:(NSString *)system;
- (instancetype)initWithMultisizeImageSetNamed:(NSString *)name sizesByIndex:(NSDictionary *)sizes;
- (instancetype)initWithRawData:(NSData *)data pixelFormat:(unsigned)format layout:(short)layout;
- (void)setName:(NSString *)name;
- (void)setUtiType:(NSString *)type;
- (void)setScaleFactor:(unsigned)scale;
- (void)setColorSpaceID:(short)space;
- (void)setTemplateRenderingMode:(long long)mode;
- (void)addBitmap:(id)bitmap;
- (void)addSliceRect:(CGRect)rect;
- (NSData *)CSIRepresentationWithCompression:(BOOL)compress;
@end

@protocol ACAssetStorage <NSObject>
- (instancetype)initWithPath:(NSString *)path;
- (void)setKeyFormatData:(NSData *)data;
- (void)setKeySemantics:(int)semantics;
- (void)setSchemaVersion:(unsigned)version;
- (void)setStorageVersion:(unsigned)version;
- (void)setColorSpaceID:(unsigned)space;
- (void)setDeploymentPlatform:(NSString *)platform;
- (void)setDeploymentPlatformVersion:(NSString *)version;
- (void)setAuthoringTool:(NSString *)tool;
- (void)setVersionString:(const char *)version;
- (BOOL)setAsset:(NSData *)asset forKey:(NSData *)key;
- (void)setAppearanceIdentifier:(unsigned short)identifier forName:(NSString *)name;
- (void)setRenditionKey:(const void *)tokens hotSpot:(CGPoint)hotSpot forName:(const char *)name;
- (void)setRenditionCount:(unsigned)count;
- (void)setUseBitmapIndex:(BOOL)use;
- (BOOL)writeToDiskAndCompact:(BOOL)compact;
@end

static id<ACGenerator> generator_alloc(void) {
    return [(Class)objc_getClass("CSIGenerator") alloc];
}

static NSData *csi_for_bitmap(CGImageRef image, NSString *name, unsigned scale, uint32_t layout, int rendering,
                              BOOL opaque) {
    size_t width = CGImageGetWidth(image);
    size_t height = CGImageGetHeight(image);
    id<ACBitmapWrapper> bitmap = [(id<ACBitmapWrapper>)[(Class)objc_getClass("CSIBitmapWrapper") alloc]
        initWithPixelWidth:(unsigned)width
               pixelHeight:(unsigned)height];
    if (opaque) {
        [bitmap setSourceAlphaInfo:kCGImageAlphaNoneSkipFirst];
    }
    CGContextRef context = bitmap.bitmapContext;
    CGContextClearRect(context, CGRectMake(0, 0, width, height));
    CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
    id<ACGenerator> generator = [generator_alloc() initWithCanvasSize:CGSizeMake(width, height)
                                                           sliceCount:1
                                                               layout:(short)layout];
    [generator setName:name];
    [generator setScaleFactor:scale];
    [generator setColorSpaceID:(short)COLOR_SPACE_SRGB];
    [generator setTemplateRenderingMode:rendering];
    [generator addBitmap:bitmap];
    [generator addSliceRect:CGRectMake(0, 0, width, height)];
    return [generator CSIRepresentationWithCompression:YES];
}

static NSData *csi_for_color(NSString *name, uint64_t space, NSArray<NSNumber *> *components, NSString *system) {
    id<ACGenerator> generator = system != nil ? [generator_alloc() initWithColorNamed:name
                                                                        colorSpaceID:space
                                                                          components:components
                                                         linkedToSystemColorWithName:system]
                                              : [generator_alloc() initWithColorNamed:name
                                                                        colorSpaceID:space
                                                                          components:components];
    return [generator CSIRepresentationWithCompression:YES];
}

static NSData *csi_for_multisize(NSString *name, NSDictionary<NSNumber *, NSValue *> *sizes) {
    return [[generator_alloc() initWithMultisizeImageSetNamed:name sizesByIndex:sizes] CSIRepresentationWithCompression:YES];
}

static NSData *csi_for_data(NSString *name, NSData *data, NSString *type) {
    id<ACGenerator> generator = [generator_alloc() initWithRawData:data pixelFormat:'DATA' layout:(short)LAYOUT_DATA];
    [generator setName:name];
    if (type != nil) {
        [generator setUtiType:type];
    }
    return [generator CSIRepresentationWithCompression:YES];
}

static uint16_t facet_identifier(ACTool *tool, NSString *name) {
    NSNumber *existing = tool.identifiers[name];
    if (existing != nil) {
        return existing.unsignedShortValue;
    }
    uint32_t hash = 2166136261u;
    for (const char *cursor = name.UTF8String; *cursor != '\0'; ++cursor) {
        hash = (hash ^ (uint8_t)*cursor) * 16777619u;
    }
    uint16_t identifier = (uint16_t)(hash ^ hash >> 16);
    NSSet *used = [NSSet setWithArray:tool.identifiers.allValues];
    while (identifier == 0 || [used containsObject:@(identifier)]) {
        ++identifier;
    }
    tool.identifiers[name] = @(identifier);
    return identifier;
}

static void add_rendition(ACTool *tool, NSString *facet, uint16_t facet_part, uint16_t part, rendition_key key,
                          NSData *csi) {
    if (csi == nil) {
        notice(tool, @"error", nil, @"CoreUI could not encode the rendition of \"%@\"", facet);
        return;
    }
    key_set(&key, ATTRIBUTE_IDENTIFIER, facet_identifier(tool, facet));
    key_set(&key, ATTRIBUTE_ELEMENT, ELEMENT_ASSET);
    key_set(&key, ATTRIBUTE_PART, part);
    ACRendition *rendition = [ACRendition new];
    rendition.facet = facet;
    rendition.facetPart = facet_part;
    rendition.key = key;
    rendition.csi = csi;
    [tool.renditions addObject:rendition];
}

static BOOL write_car(ACTool *tool, NSString *path) {
    [NSFileManager.defaultManager removeItemAtPath:path error:nil];
    id<ACAssetStorage> storage =
        [(id<ACAssetStorage>)[(Class)objc_getClass("CUIMutableCommonAssetStorage") alloc] initWithPath:path];
    if (storage == nil) {
        return NO;
    }
    NSMutableData *format = [NSMutableData data];
    uint32_t format_header[] = {'kfmt', 0, (uint32_t)KEY_COUNT};
    [format appendBytes:format_header length:sizeof(format_header)];
    for (size_t index = 0; index < KEY_COUNT; ++index) {
        uint32_t attribute = key_format[index];
        [format appendBytes:&attribute length:sizeof(attribute)];
    }
    [storage setKeyFormatData:format];
    [storage setKeySemantics:2];
    [storage setSchemaVersion:2];
    [storage setStorageVersion:17];
    [storage setColorSpaceID:1];
    [storage setDeploymentPlatform:[tool.platform hasPrefix:@"macos"]     ? @"macosx"
                                   : [tool.platform hasPrefix:@"appletv"] ? @"tvos"
                                   : [tool.platform hasPrefix:@"watch"]   ? @"watchos"
                                   : [tool.platform hasPrefix:@"xr"]      ? @"xros"
                                                                          : @"ios"];
    [storage setDeploymentPlatformVersion:tool.deploymentTarget ?: @"15.0"];
    [storage setAuthoringTool:[NSString stringWithFormat:@"@(#)PROGRAM:actool PROJECT:actool-%@", actool_bundle_version]];
    [storage setVersionString:[NSString stringWithFormat:@"Xcode %@ via Swipterm", actool_short_version].UTF8String];
    NSMutableSet<NSNumber *> *appearances = [NSMutableSet setWithObject:@(APPEARANCE_ANY)];
    NSMutableDictionary<NSString *, NSNumber *> *facets = [NSMutableDictionary dictionary];
    for (ACRendition *rendition in tool.renditions) {
        rendition_key key = rendition.key;
        for (size_t index = 0; index < KEY_COUNT; ++index) {
            if (key_format[index] == ATTRIBUTE_APPEARANCE) {
                [appearances addObject:@(key.values[index])];
            }
        }
        facets[rendition.facet] = @(rendition.facetPart);
        [storage setAsset:rendition.csi forKey:[NSData dataWithBytes:key.values length:sizeof(key.values)]];
    }
    for (NSNumber *appearance in appearances) {
        [storage setAppearanceIdentifier:appearance.unsignedShortValue forName:appearance_name(appearance.unsignedShortValue)];
    }
    for (NSString *facet in facets) {
        struct {
            uint16_t identifier;
            uint16_t value;
        } tokens[] = {
            {ATTRIBUTE_ELEMENT, ELEMENT_ASSET},
            {ATTRIBUTE_PART, facets[facet].unsignedShortValue},
            {ATTRIBUTE_IDENTIFIER, facet_identifier(tool, facet)},
            {0, 0},
        };
        [storage setRenditionKey:tokens hotSpot:CGPointZero forName:facet.UTF8String];
    }
    [storage setRenditionCount:(unsigned)tool.renditions.count];
    [storage setUseBitmapIndex:YES];
    return [storage writeToDiskAndCompact:YES];
}

// MARK: - Images

static CGColorSpaceRef srgb(void) {
    static CGColorSpaceRef space;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    });
    return space;
}

static CGContextRef bitmap_context(size_t width, size_t height) {
    return CGBitmapContextCreate(nullptr, width, height, 8, 0, srgb(),
                                 kCGImageAlphaPremultipliedLast | kCGBitmapByteOrderDefault);
}

static CGImageRef image_create_with_file(NSString *path) {
    CGImageSourceRef source = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], nullptr);
    if (source == nullptr) {
        return nullptr;
    }
    CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    CFRelease(source);
    return image;
}

static CGSize vector_size(NSString *path) {
    if ([path.pathExtension.lowercaseString isEqualToString:@"svg"]) {
        NSData *data = [NSData dataWithContentsOfFile:path];
        CGSVGDocumentRef document = data != nil && coresvg_load() ? svg_create((__bridge CFDataRef)data, nullptr) : nullptr;
        if (document == nullptr) {
            return CGSizeZero;
        }
        CGSize size = svg_canvas_size(document);
        CFRelease(document);
        return size;
    }
    CGPDFDocumentRef document = CGPDFDocumentCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path]);
    CGPDFPageRef page = document != nullptr ? CGPDFDocumentGetPage(document, 1) : nullptr;
    CGSize size = page != nullptr ? CGPDFPageGetBoxRect(page, kCGPDFCropBox).size : CGSizeZero;
    if (document != nullptr) {
        CGPDFDocumentRelease(document);
    }
    return size;
}

// Draws the vector image at `path` to fill `rect` of `context`, whose origin is at the bottom left.
static BOOL vector_draw(CGContextRef context, NSString *path, CGRect rect) {
    if ([path.pathExtension.lowercaseString isEqualToString:@"svg"]) {
        NSData *data = [NSData dataWithContentsOfFile:path];
        CGSVGDocumentRef document = data != nil && coresvg_load() ? svg_create((__bridge CFDataRef)data, nullptr) : nullptr;
        if (document == nullptr) {
            return NO;
        }
        CGSize size = svg_canvas_size(document);
        CGContextSaveGState(context);
        CGContextTranslateCTM(context, rect.origin.x, rect.origin.y);
        CGContextScaleCTM(context, rect.size.width / size.width, rect.size.height / size.height);
        svg_draw(context, document);
        CGContextRestoreGState(context);
        CFRelease(document);
        return YES;
    }
    CGPDFDocumentRef document = CGPDFDocumentCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path]);
    CGPDFPageRef page = document != nullptr ? CGPDFDocumentGetPage(document, 1) : nullptr;
    if (page == nullptr) {
        if (document != nullptr) {
            CGPDFDocumentRelease(document);
        }
        return NO;
    }
    CGRect box = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
    CGContextSaveGState(context);
    CGContextTranslateCTM(context, rect.origin.x, rect.origin.y);
    CGContextScaleCTM(context, rect.size.width / box.size.width, rect.size.height / box.size.height);
    CGContextTranslateCTM(context, -box.origin.x, -box.origin.y);
    CGContextDrawPDFPage(context, page);
    CGContextRestoreGState(context);
    CGPDFDocumentRelease(document);
    return YES;
}

static BOOL is_vector(NSString *path) {
    NSString *extension = path.pathExtension.lowercaseString;
    return [extension isEqualToString:@"pdf"] || [extension isEqualToString:@"svg"];
}

static CGImageRef vector_rasterize(NSString *path, size_t width, size_t height) {
    CGContextRef context = bitmap_context(width, height);
    BOOL drawn = vector_draw(context, path, CGRectMake(0, 0, width, height));
    CGImageRef image = drawn ? CGBitmapContextCreateImage(context) : nullptr;
    CGContextRelease(context);
    return image;
}

static CGImageRef image_resize(CGImageRef image, size_t width, size_t height, BOOL opaque) {
    CGContextRef context = bitmap_context(width, height);
    CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
    if (opaque) {
        CGContextSetRGBFillColor(context, 0, 0, 0, 1);
        CGContextFillRect(context, CGRectMake(0, 0, width, height));
    }
    CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
    CGImageRef resized = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    return resized;
}

static BOOL png_write(CGImageRef image, NSString *path) {
    CGImageDestinationRef destination =
        CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:path], CFSTR("public.png"), 1, nullptr);
    if (destination == nullptr) {
        return NO;
    }
    CGImageDestinationAddImage(destination, image, nullptr);
    BOOL written = CGImageDestinationFinalize(destination);
    CFRelease(destination);
    return written;
}

// MARK: - Catalog contents

static NSDictionary *contents_json(ACTool *tool, NSString *directory) {
    NSString *path = [directory stringByAppendingPathComponent:@"Contents.json"];
    NSData *data = [NSData dataWithContentsOfFile:path];
    if (data == nil) {
        return @{};
    }
    NSError *error = nil;
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:&error];
    if (![object isKindOfClass:NSDictionary.class]) {
        notice(tool, @"error", path, @"The file couldn't be parsed: %@", error.localizedDescription ?: @"not a dictionary");
        return @{};
    }
    return object;
}

static uint16_t idiom_value(NSString *idiom) {
    static NSDictionary<NSString *, NSNumber *> *idioms;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        idioms = @{
            @"universal" : @(IDIOM_UNIVERSAL),
            @"iphone" : @(IDIOM_PHONE),
            @"ipad" : @(IDIOM_PAD),
            @"tv" : @(IDIOM_TV),
            @"car" : @(IDIOM_CAR),
            @"watch" : @(IDIOM_WATCH),
            @"ios-marketing" : @(IDIOM_MARKETING),
            @"watch-marketing" : @(IDIOM_MARKETING),
            @"mac" : @(IDIOM_MAC),
            @"vision" : @(IDIOM_VISION),
        };
    });
    NSNumber *value = idioms[idiom ?: @"universal"];
    return value != nil ? value.unsignedShortValue : IDIOM_UNIVERSAL;
}

static BOOL idiom_targeted(ACTool *tool, NSString *idiom) {
    if (idiom == nil || [idiom isEqualToString:@"universal"]) {
        return YES;
    }
    if (tool.targetDevices.count == 0) {
        return YES;
    }
    if ([idiom isEqualToString:@"ios-marketing"]) {
        return [tool.targetDevices containsObject:@"iphone"] || [tool.targetDevices containsObject:@"ipad"];
    }
    if ([idiom isEqualToString:@"watch-marketing"]) {
        return [tool.targetDevices containsObject:@"watch"];
    }
    return [tool.targetDevices containsObject:idiom];
}

// The appearance an entry's "appearances" array selects, or UINT16_MAX for one this compiler does not emit.
static uint16_t entry_appearance(NSArray *appearances) {
    BOOL dark = NO, light = NO, high_contrast = NO;
    for (NSDictionary *trait in appearances) {
        NSString *kind = trait[@"appearance"], *value = trait[@"value"];
        if ([kind isEqualToString:@"luminosity"]) {
            dark |= [value isEqualToString:@"dark"];
            light |= [value isEqualToString:@"light"];
            if ([value isEqualToString:@"tinted"]) {
                return APPEARANCE_TINTABLE;
            }
        } else if ([kind isEqualToString:@"contrast"]) {
            high_contrast |= [value isEqualToString:@"high"];
        } else {
            return UINT16_MAX;
        }
    }
    if (high_contrast) {
        return dark ? APPEARANCE_HIGH_CONTRAST_DARK : light ? APPEARANCE_HIGH_CONTRAST_LIGHT : APPEARANCE_HIGH_CONTRAST_ANY;
    }
    return dark ? APPEARANCE_DARK : light ? APPEARANCE_LIGHT : APPEARANCE_ANY;
}

static double component_value(id component) {
    if ([component isKindOfClass:NSNumber.class]) {
        return [component doubleValue];
    }
    NSString *text = [component stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if ([text.lowercaseString hasPrefix:@"0x"]) {
        return strtol(text.UTF8String, nullptr, 16) / 255.0;
    }
    if ([text rangeOfString:@"."].location == NSNotFound) {
        return text.doubleValue / 255.0;
    }
    return text.doubleValue;
}

static void compile_colorset(ACTool *tool, NSString *path, NSString *name) {
    NSDictionary *contents = contents_json(tool, path);
    for (NSDictionary *entry in contents[@"colors"]) {
        NSDictionary *color = entry[@"color"];
        if (color == nil || !idiom_targeted(tool, entry[@"idiom"])) {
            continue;
        }
        uint16_t appearance = entry_appearance(entry[@"appearances"]);
        if (appearance == UINT16_MAX) {
            notice(tool, @"warning", path, @"An appearance of the color \"%@\" is not supported and was skipped.", name);
            continue;
        }
        NSString *system = color[@"reference"];
        NSString *space_name = color[@"color-space"] ?: @"srgb";
        NSDictionary *values = color[@"components"];
        uint64_t space;
        NSArray<NSNumber *> *components;
        if (values[@"white"] != nil) {
            space = [space_name isEqualToString:@"extended-gray"] ? COLOR_SPACE_EXTENDED_GRAY : COLOR_SPACE_GRAY_GAMMA_22;
            components = @[ @(component_value(values[@"white"])), @(component_value(values[@"alpha"] ?: @"1.000")) ];
        } else {
            space = [space_name isEqualToString:@"display-p3"]             ? COLOR_SPACE_DISPLAY_P3
                    : [space_name isEqualToString:@"extended-srgb"]        ? COLOR_SPACE_EXTENDED_SRGB
                    : [space_name isEqualToString:@"extended-linear-srgb"] ? COLOR_SPACE_EXTENDED_LINEAR_SRGB
                                                                           : COLOR_SPACE_SRGB;
            components = @[
                @(component_value(values[@"red"] ?: @"0.000")), @(component_value(values[@"green"] ?: @"0.000")),
                @(component_value(values[@"blue"] ?: @"0.000")), @(component_value(values[@"alpha"] ?: @"1.000"))
            ];
        }
        if (system != nil) {
            components = @[ @0, @0, @0, @1 ];
            space = COLOR_SPACE_SRGB;
        }
        rendition_key key = {};
        key_set(&key, ATTRIBUTE_SCALE, 1);
        key_set(&key, ATTRIBUTE_APPEARANCE, appearance);
        key_set(&key, ATTRIBUTE_IDIOM, idiom_value(entry[@"idiom"]));
        key_set(&key, ATTRIBUTE_GAMUT, [entry[@"display-gamut"] isEqualToString:@"display-P3"] ? 1 : 0);
        add_rendition(tool, name, PART_COLOR, PART_COLOR, key, csi_for_color(name, space, components, system));
        [tool.colorsWithValues addObject:name];
    }
}

static NSArray<NSNumber *> *vector_scales(ACTool *tool) {
    NSMutableOrderedSet<NSNumber *> *scales = [NSMutableOrderedSet orderedSet];
    if (tool.targetDevices.count == 0 || [tool.targetDevices containsObject:@"iphone"]) {
        [scales addObjectsFromArray:@[ @2, @3 ]];
    }
    if ([tool.targetDevices containsObject:@"ipad"] || [tool.targetDevices containsObject:@"tv"] ||
        [tool.platform hasPrefix:@"macos"]) {
        [scales addObjectsFromArray:@[ @1, @2 ]];
    }
    if (scales.count == 0) {
        [scales addObject:@2];
    }
    return [scales.array sortedArrayUsingSelector:@selector(compare:)];
}

static void compile_imageset(ACTool *tool, NSString *path, NSString *name) {
    NSDictionary *contents = contents_json(tool, path);
    NSString *intent = contents[@"properties"][@"template-rendering-intent"];
    int rendering = [intent isEqualToString:@"template"] ? 1 : [intent isEqualToString:@"original"] ? 0 : 2;
    for (NSDictionary *entry in contents[@"images"]) {
        NSString *filename = entry[@"filename"];
        if (filename == nil || !idiom_targeted(tool, entry[@"idiom"])) {
            continue;
        }
        uint16_t appearance = entry_appearance(entry[@"appearances"]);
        if (appearance == UINT16_MAX) {
            notice(tool, @"warning", path, @"An appearance of the image \"%@\" is not supported and was skipped.", name);
            continue;
        }
        NSString *file = [path stringByAppendingPathComponent:filename];
        NSString *scale_text = entry[@"scale"];
        NSMutableArray<NSNumber *> *scales = [NSMutableArray array];
        if (scale_text != nil) {
            [scales addObject:@(scale_text.intValue)];
        } else if (is_vector(file)) {
            [scales addObjectsFromArray:vector_scales(tool)];
        } else {
            [scales addObject:@1];
        }
        for (NSNumber *scale in scales) {
            CGImageRef image;
            if (is_vector(file)) {
                CGSize size = vector_size(file);
                image = vector_rasterize(file, (size_t)ceil(size.width * scale.intValue),
                                         (size_t)ceil(size.height * scale.intValue));
            } else {
                image = image_create_with_file(file);
            }
            if (image == nullptr) {
                notice(tool, @"error", path, @"The image \"%@\" could not be read.", filename);
                continue;
            }
            rendition_key key = {};
            key_set(&key, ATTRIBUTE_SCALE, scale.unsignedShortValue);
            key_set(&key, ATTRIBUTE_APPEARANCE, appearance);
            key_set(&key, ATTRIBUTE_IDIOM, idiom_value(entry[@"idiom"]));
            key_set(&key, ATTRIBUTE_GAMUT, [entry[@"display-gamut"] isEqualToString:@"display-P3"] ? 1 : 0);
            NSString *rendition_name = scales.count > 1 && scale_text == nil
                                           ? [NSString stringWithFormat:@"%@@%@x.png", filename.stringByDeletingPathExtension, scale]
                                           : filename;
            add_rendition(tool, name, PART_IMAGE, PART_IMAGE, key,
                          csi_for_bitmap(image, rendition_name, scale.unsignedIntValue, LAYOUT_ONE_PART_SCALE, rendering, NO));
            CGImageRelease(image);
        }
    }
}

static void compile_dataset(ACTool *tool, NSString *path, NSString *name) {
    NSDictionary *contents = contents_json(tool, path);
    for (NSDictionary *entry in contents[@"data"]) {
        NSString *filename = entry[@"filename"];
        if (filename == nil || !idiom_targeted(tool, entry[@"idiom"])) {
            continue;
        }
        NSData *data = [NSData dataWithContentsOfFile:[path stringByAppendingPathComponent:filename]];
        if (data == nil) {
            notice(tool, @"error", path, @"The data file \"%@\" could not be read.", filename);
            continue;
        }
        rendition_key key = {};
        key_set(&key, ATTRIBUTE_SCALE, 1);
        key_set(&key, ATTRIBUTE_IDIOM, idiom_value(entry[@"idiom"]));
        add_rendition(tool, name, PART_IMAGE, PART_IMAGE, key,
                      csi_for_data(filename, data, entry[@"universal-type-identifier"]));
    }
}

// MARK: - Icon Composer icons

typedef enum : int {
    ICON_LIGHT,
    ICON_DARK,
    ICON_TINTED,
} icon_appearance;

static NSString *const icon_appearance_names[] = {@"light", @"dark", @"tinted"};

// A property of an Icon Composer element as specialized for `appearance` through "<key>-specializations".
static id icon_value(NSDictionary *element, NSString *key, icon_appearance appearance) {
    id value = element[key];
    for (NSDictionary *specialization in element[[key stringByAppendingString:@"-specializations"]]) {
        NSString *target = specialization[@"appearance"];
        if (specialization[@"idiom"] != nil) {
            continue;
        }
        if (target == nil) {
            value = specialization[@"value"];
        } else if (appearance != ICON_LIGHT && [target isEqualToString:icon_appearance_names[appearance]]) {
            return specialization[@"value"];
        }
    }
    return value;
}

// Parses an Icon Composer color such as "srgb:0.1,0.2,0.3,1.0" or "extended-gray:0.5,1.0".
static CGColorRef icon_color(NSString *text) {
    NSArray<NSString *> *parts = [text componentsSeparatedByString:@":"];
    if (parts.count != 2) {
        return nullptr;
    }
    NSArray<NSString *> *values = [parts[1] componentsSeparatedByString:@","];
    CGFloat components[4] = {0, 0, 0, 1};
    for (NSUInteger index = 0; index < values.count && index < 4; ++index) {
        components[index] = values[index].doubleValue;
    }
    NSString *space = parts[0];
    if ([space hasSuffix:@"gray"]) {
        CGColorSpaceRef gray = CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2);
        CGFloat gray_components[2] = {components[0], values.count > 1 ? components[1] : 1};
        CGColorRef color = CGColorCreate(gray, gray_components);
        CGColorSpaceRelease(gray);
        return color;
    }
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName([space isEqualToString:@"display-p3"] ? kCGColorSpaceDisplayP3
                                                     : [space isEqualToString:@"extended-srgb"]
                                                         ? kCGColorSpaceExtendedSRGB
                                                         : kCGColorSpaceSRGB);
    CGColorRef color = CGColorCreate(rgb, components);
    CGColorSpaceRelease(rgb);
    return color;
}

static CGColorRef color_grayscale(CGColorRef color) {
    CGColorRef converted = CGColorCreateCopyByMatchingToColorSpace(srgb(), kCGRenderingIntentDefault, color, nullptr);
    const CGFloat *components = CGColorGetComponents(converted);
    CGFloat luminance = 0.2126 * components[0] + 0.7152 * components[1] + 0.0722 * components[2];
    CGColorRef gray = CGColorCreateSRGB(luminance, luminance, luminance, components[3]);
    CGColorRelease(converted);
    return gray;
}

// Fills `rect` with an Icon Composer fill: {"solid": color}, {"automatic-gradient": color} or {"linear-gradient":
// [colors], "orientation": {"start": point, "stop": point}} with points in unit coordinates from the top left.
static BOOL icon_fill(CGContextRef context, id fill, CGRect rect, BOOL grayscale) {
    if (![fill isKindOfClass:NSDictionary.class]) {
        return NO;
    }
    NSMutableArray *colors = [NSMutableArray array];
    CGPoint start = CGPointMake(0.5, 0), stop = CGPointMake(0.5, 1);
    if (fill[@"solid"] != nil) {
        CGColorRef color = icon_color(fill[@"solid"]);
        if (color == nullptr) {
            return NO;
        }
        if (grayscale) {
            CGColorRef gray = color_grayscale(color);
            CGColorRelease(color);
            color = gray;
        }
        CGContextSetFillColorWithColor(context, color);
        CGContextFillRect(context, rect);
        CGColorRelease(color);
        return YES;
    }
    if (fill[@"automatic-gradient"] != nil) {
        CGColorRef base = icon_color(fill[@"automatic-gradient"]);
        if (base == nullptr) {
            return NO;
        }
        CGColorRef converted = CGColorCreateCopyByMatchingToColorSpace(srgb(), kCGRenderingIntentDefault, base, nullptr);
        const CGFloat *c = CGColorGetComponents(converted);
        CGColorRef top = CGColorCreateSRGB(fmin(1, c[0] + (1 - c[0]) * 0.2), fmin(1, c[1] + (1 - c[1]) * 0.2),
                                           fmin(1, c[2] + (1 - c[2]) * 0.2), c[3]);
        [colors addObject:(__bridge_transfer id)top];
        [colors addObject:(__bridge_transfer id)converted];
        CGColorRelease(base);
    } else if ([fill[@"linear-gradient"] isKindOfClass:NSArray.class]) {
        for (NSString *text in fill[@"linear-gradient"]) {
            CGColorRef color = icon_color(text);
            if (color != nullptr) {
                [colors addObject:(__bridge_transfer id)color];
            }
        }
        NSDictionary *orientation = fill[@"orientation"];
        if (orientation != nil) {
            start = CGPointMake([orientation[@"start"][@"x"] doubleValue], [orientation[@"start"][@"y"] doubleValue]);
            stop = CGPointMake([orientation[@"stop"][@"x"] doubleValue], [orientation[@"stop"][@"y"] doubleValue]);
        }
    }
    if (colors.count == 0) {
        return NO;
    }
    if (grayscale) {
        for (NSUInteger index = 0; index < colors.count; ++index) {
            colors[index] = (__bridge_transfer id)color_grayscale((__bridge CGColorRef)colors[index]);
        }
    }
    CGGradientRef gradient = CGGradientCreateWithColors(srgb(), (__bridge CFArrayRef)colors, nullptr);
    CGContextSaveGState(context);
    CGContextClipToRect(context, rect);
    CGContextDrawLinearGradient(
        context, gradient,
        CGPointMake(rect.origin.x + start.x * rect.size.width, rect.origin.y + (1 - start.y) * rect.size.height),
        CGPointMake(rect.origin.x + stop.x * rect.size.width, rect.origin.y + (1 - stop.y) * rect.size.height),
        kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
    CGContextRestoreGState(context);
    CGGradientRelease(gradient);
    return YES;
}

static void icon_background(CGContextRef context, NSDictionary *icon, icon_appearance appearance, CGRect rect) {
    if (appearance == ICON_TINTED) {
        CGContextSetRGBFillColor(context, 0, 0, 0, 1);
        CGContextFillRect(context, rect);
        return;
    }
    if (appearance == ICON_DARK) {
        icon_fill(context, @{@"linear-gradient" : @[ @"extended-gray:0.192,1", @"extended-gray:0.078,1" ]}, rect, NO);
        return;
    }
    if (!icon_fill(context, icon_value(icon, @"fill", appearance), rect, NO)) {
        icon_fill(context, @{@"linear-gradient" : @[ @"extended-gray:1,1", @"extended-gray:0.902,1" ]}, rect, NO);
    }
}

// Applies an Icon Composer "position" ({"scale": s, "translation-in-points": [x, y]}) about the canvas center.
static void icon_position(CGContextRef context, NSDictionary *position, CGFloat canvas) {
    if (![position isKindOfClass:NSDictionary.class]) {
        return;
    }
    double scale = position[@"scale"] != nil ? [position[@"scale"] doubleValue] : 1;
    NSArray *translation = position[@"translation-in-points"];
    double x = translation.count == 2 ? [translation[0] doubleValue] : 0;
    double y = translation.count == 2 ? [translation[1] doubleValue] : 0;
    CGContextTranslateCTM(context, canvas / 2 + x, canvas / 2 - y);
    CGContextScaleCTM(context, scale, scale);
    CGContextTranslateCTM(context, -canvas / 2, -canvas / 2);
}

static void icon_layer(ACTool *tool, CGContextRef context, NSString *icon_path, NSDictionary *layer,
                       icon_appearance appearance, CGFloat canvas) {
    if ([icon_value(layer, @"hidden", appearance) boolValue]) {
        return;
    }
    NSString *image_name = layer[@"image-name"];
    if (image_name == nil) {
        return;
    }
    NSString *file = [[icon_path stringByAppendingPathComponent:@"Assets"] stringByAppendingPathComponent:image_name];
    size_t pixels = (size_t)canvas;
    CGContextRef scratch = bitmap_context(pixels, pixels);
    CGRect frame;
    if (is_vector(file)) {
        CGSize size = vector_size(file);
        frame = CGRectMake((canvas - size.width) / 2, (canvas - size.height) / 2, size.width, size.height);
        if (!vector_draw(scratch, file, frame)) {
            notice(tool, @"error", icon_path, @"The layer image \"%@\" could not be read.", image_name);
            CGContextRelease(scratch);
            return;
        }
    } else {
        CGImageRef image = image_create_with_file(file);
        if (image == nullptr) {
            notice(tool, @"error", icon_path, @"The layer image \"%@\" could not be read.", image_name);
            CGContextRelease(scratch);
            return;
        }
        CGSize size = CGSizeMake(CGImageGetWidth(image), CGImageGetHeight(image));
        frame = CGRectMake((canvas - size.width) / 2, (canvas - size.height) / 2, size.width, size.height);
        CGContextDrawImage(scratch, frame, image);
        CGImageRelease(image);
    }
    id fill = icon_value(layer, @"fill", appearance == ICON_TINTED ? ICON_LIGHT : appearance);
    if ([fill isKindOfClass:NSDictionary.class]) {
        CGContextSetBlendMode(scratch, kCGBlendModeSourceIn);
        icon_fill(scratch, fill, CGRectMake(0, 0, canvas, canvas), NO);
    }
    if (appearance == ICON_TINTED) {
        uint8_t *pixels_data = CGBitmapContextGetData(scratch);
        size_t row_bytes = CGBitmapContextGetBytesPerRow(scratch);
        for (size_t y = 0; y < pixels; ++y) {
            for (uint8_t *pixel = pixels_data + y * row_bytes, *end = pixel + pixels * 4; pixel < end; pixel += 4) {
                uint8_t gray = (uint8_t)lround(0.2126 * pixel[0] + 0.7152 * pixel[1] + 0.0722 * pixel[2]);
                pixel[0] = pixel[1] = pixel[2] = gray;
            }
        }
    }
    CGImageRef rendered = CGBitmapContextCreateImage(scratch);
    CGContextRelease(scratch);
    CGContextSaveGState(context);
    id opacity = icon_value(layer, @"opacity", appearance);
    CGContextSetAlpha(context, opacity != nil ? [opacity doubleValue] : 1);
    icon_position(context, icon_value(layer, @"position", appearance), canvas);
    CGContextDrawImage(context, CGRectMake(0, 0, canvas, canvas), rendered);
    CGContextRestoreGState(context);
    CGImageRelease(rendered);
}

static CGImageRef icon_render(ACTool *tool, NSString *icon_path, NSDictionary *icon, icon_appearance appearance,
                              CGFloat canvas) {
    size_t pixels = (size_t)canvas;
    CGContextRef context = bitmap_context(pixels, pixels);
    CGRect bounds = CGRectMake(0, 0, canvas, canvas);
    icon_background(context, icon, appearance, bounds);
    NSArray *groups = icon[@"groups"];
    for (NSDictionary *group in groups.reverseObjectEnumerator) {
        if ([icon_value(group, @"hidden", appearance) boolValue]) {
            continue;
        }
        CGContextSaveGState(context);
        id opacity = icon_value(group, @"opacity", appearance);
        CGContextSetAlpha(context, opacity != nil ? [opacity doubleValue] : 1);
        NSDictionary *shadow = icon_value(group, @"shadow", appearance);
        NSString *shadow_kind = shadow[@"kind"];
        if (shadow_kind != nil && ![shadow_kind isEqualToString:@"none"]) {
            double strength = shadow[@"opacity"] != nil ? [shadow[@"opacity"] doubleValue] : 0.5;
            CGColorRef color = CGColorCreateSRGB(0, 0, 0, strength * 0.6);
            CGContextSetShadowWithColor(context, CGSizeMake(0, -canvas * 0.012), canvas * 0.03, color);
            CGColorRelease(color);
        }
        icon_position(context, icon_value(group, @"position", appearance), canvas);
        CGContextBeginTransparencyLayer(context, nullptr);
        for (NSDictionary *layer in [group[@"layers"] reverseObjectEnumerator]) {
            icon_layer(tool, context, icon_path, layer, appearance, canvas);
        }
        CGContextEndTransparencyLayer(context);
        CGContextRestoreGState(context);
    }
    CGImageRef image = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    return image;
}

// MARK: - App icons

// An app icon as images by appearance: either one 1024-pixel image per appearance, from which the system derives every
// size, or the images of a classic icon set keyed by idiom, point size and scale.
@interface ACAppIcon : NSObject
@property(nonatomic, copy) NSString *name;
@property(nonatomic, copy) NSString *path;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, id> *singleSize;
@property(nonatomic, strong) NSMutableArray<NSDictionary *> *classic;
@end

@implementation ACAppIcon
@end

static ACAppIcon *load_icon_composer(ACTool *tool, NSString *path, NSString *name) {
    NSData *data = [NSData dataWithContentsOfFile:[path stringByAppendingPathComponent:@"icon.json"]];
    NSDictionary *icon = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    if (![icon isKindOfClass:NSDictionary.class]) {
        notice(tool, @"error", path, @"The icon \"%@\" has no readable icon.json.", name);
        return nil;
    }
    ACAppIcon *result = [ACAppIcon new];
    result.name = name;
    result.path = path;
    result.singleSize = [NSMutableDictionary dictionary];
    const struct {
        icon_appearance appearance;
        uint16_t key;
    } appearances[] = {{ICON_LIGHT, APPEARANCE_ANY}, {ICON_DARK, APPEARANCE_DARK}, {ICON_TINTED, APPEARANCE_TINTABLE}};
    for (size_t index = 0; index < sizeof(appearances) / sizeof(appearances[0]); ++index) {
        CGImageRef image = icon_render(tool, path, icon, appearances[index].appearance, 1024);
        if (image != nullptr) {
            result.singleSize[@(appearances[index].key)] = (__bridge_transfer id)image;
        }
    }
    return result.singleSize.count > 0 ? result : nil;
}

static ACAppIcon *load_appiconset(ACTool *tool, NSString *path, NSString *name) {
    NSDictionary *contents = contents_json(tool, path);
    ACAppIcon *result = [ACAppIcon new];
    result.name = name;
    result.path = path;
    result.singleSize = [NSMutableDictionary dictionary];
    result.classic = [NSMutableArray array];
    for (NSDictionary *entry in contents[@"images"]) {
        NSString *filename = entry[@"filename"];
        if (filename == nil) {
            continue;
        }
        NSString *platform = entry[@"platform"];
        if (platform != nil && ![platform isEqualToString:@"ios"]) {
            continue;
        }
        uint16_t appearance = entry_appearance(entry[@"appearances"]);
        if (appearance == UINT16_MAX) {
            continue;
        }
        CGImageRef image = image_create_with_file([path stringByAppendingPathComponent:filename]);
        if (image == nullptr) {
            notice(tool, @"error", path, @"The app icon image \"%@\" could not be read.", filename);
            continue;
        }
        NSString *idiom = entry[@"idiom"] ?: @"universal";
        if ([idiom isEqualToString:@"universal"]) {
            result.singleSize[@(appearance)] = (__bridge_transfer id)image;
            continue;
        }
        if (appearance != APPEARANCE_ANY || !idiom_targeted(tool, idiom)) {
            CGImageRelease(image);
            continue;
        }
        NSString *size = entry[@"size"] ?: @"60x60";
        [result.classic addObject:@{
            @"idiom" : idiom,
            @"points" : @([size componentsSeparatedByString:@"x"].firstObject.doubleValue),
            @"scale" : @(MAX(1, [entry[@"scale"] intValue])),
            @"filename" : filename,
            @"image" : (__bridge_transfer id)image,
        }];
    }
    if (result.singleSize.count == 0 && result.classic.count == 0) {
        notice(tool, @"warning", path, @"The app icon set \"%@\" has no applicable images.", name);
        return nil;
    }
    return result;
}

static NSArray<NSNumber *> *icon_idioms(ACTool *tool) {
    NSMutableArray<NSNumber *> *idioms = [NSMutableArray array];
    if (tool.targetDevices.count == 0 || [tool.targetDevices containsObject:@"iphone"]) {
        [idioms addObject:@(IDIOM_PHONE)];
    }
    if (tool.targetDevices.count == 0 || [tool.targetDevices containsObject:@"ipad"]) {
        [idioms addObject:@(IDIOM_PAD)];
    }
    return idioms;
}

static NSValue *size_value(CGSize size) {
    return [NSValue valueWithBytes:&size objCType:@encode(CGSize)];
}

static void compile_app_icon(ACTool *tool, ACAppIcon *icon) {
    NSString *name = icon.name;
    if (icon.singleSize.count > 0) {
        for (NSNumber *idiom in icon_idioms(tool)) {
            for (NSNumber *appearance in icon.singleSize) {
                CGImageRef image = (__bridge CGImageRef)icon.singleSize[appearance];
                CGImageRef opaque = image_resize(image, 1024, 1024, YES);
                rendition_key key = {};
                key_set(&key, ATTRIBUTE_SCALE, 1);
                key_set(&key, ATTRIBUTE_APPEARANCE, appearance.unsignedShortValue);
                key_set(&key, ATTRIBUTE_IDIOM, idiom.unsignedShortValue);
                key_set(&key, ATTRIBUTE_DIMENSION2, 1);
                NSString *rendition = [NSString stringWithFormat:@"%@1024x1024_%@.png", name,
                                                                 appearance_name(appearance.unsignedShortValue)];
                add_rendition(tool, name, PART_ICON, PART_ICON, key,
                              csi_for_bitmap(opaque, rendition, 1, LAYOUT_ONE_PART_SCALE, 0, YES));
                CGImageRelease(opaque);
            }
            rendition_key key = {};
            key_set(&key, ATTRIBUTE_SCALE, 1);
            key_set(&key, ATTRIBUTE_IDIOM, idiom.unsignedShortValue);
            add_rendition(tool, name, PART_ICON, PART_MULTISIZE, key,
                          csi_for_multisize(name, @{@1 : size_value(CGSizeMake(1024, 1024))}));
        }
        return;
    }
    NSMutableDictionary<NSString *, NSMutableArray<NSNumber *> *> *points_by_idiom = [NSMutableDictionary dictionary];
    for (NSDictionary *entry in icon.classic) {
        NSMutableArray *points = points_by_idiom[entry[@"idiom"]] ?: (points_by_idiom[entry[@"idiom"]] = [NSMutableArray array]);
        if (![points containsObject:entry[@"points"]]) {
            [points addObject:entry[@"points"]];
        }
    }
    for (NSString *idiom in points_by_idiom) {
        NSArray<NSNumber *> *points = [points_by_idiom[idiom] sortedArrayUsingSelector:@selector(compare:)];
        NSMutableDictionary<NSNumber *, NSValue *> *sizes = [NSMutableDictionary dictionary];
        for (NSUInteger index = 0; index < points.count; ++index) {
            double value = floor(points[index].doubleValue);
            sizes[@(index + 1)] = size_value(CGSizeMake(value, value));
        }
        for (NSDictionary *entry in icon.classic) {
            if (![entry[@"idiom"] isEqualToString:idiom]) {
                continue;
            }
            rendition_key key = {};
            key_set(&key, ATTRIBUTE_SCALE, [entry[@"scale"] unsignedShortValue]);
            key_set(&key, ATTRIBUTE_IDIOM, idiom_value(idiom));
            key_set(&key, ATTRIBUTE_DIMENSION2, (uint16_t)([points indexOfObject:entry[@"points"]] + 1));
            add_rendition(tool, name, PART_ICON, PART_ICON, key,
                          csi_for_bitmap((__bridge CGImageRef)entry[@"image"], entry[@"filename"],
                                         [entry[@"scale"] unsignedIntValue], LAYOUT_ONE_PART_SCALE, 0, NO));
        }
        rendition_key key = {};
        key_set(&key, ATTRIBUTE_SCALE, 1);
        key_set(&key, ATTRIBUTE_IDIOM, idiom_value(idiom));
        add_rendition(tool, name, PART_ICON, PART_MULTISIZE, key, csi_for_multisize(name, sizes));
    }
}

// The largest light image of an icon, to derive the loose PNGs iOS reads before it reads the asset catalog.
static CGImageRef icon_source(ACAppIcon *icon) {
    id single = icon.singleSize[@(APPEARANCE_ANY)];
    if (single != nil) {
        return (__bridge CGImageRef)single;
    }
    CGImageRef best = nullptr;
    for (NSDictionary *entry in icon.classic) {
        CGImageRef image = (__bridge CGImageRef)entry[@"image"];
        if (best == nullptr || CGImageGetWidth(image) > CGImageGetWidth(best)) {
            best = image;
        }
    }
    return best;
}

static void write_loose_icons(ACTool *tool, ACAppIcon *icon, NSMutableDictionary *phone, NSMutableDictionary *pad) {
    CGImageRef source = icon_source(icon);
    BOOL iphone = tool.targetDevices.count == 0 || [tool.targetDevices containsObject:@"iphone"];
    BOOL ipad = tool.targetDevices.count == 0 || [tool.targetDevices containsObject:@"ipad"];
    const struct {
        BOOL wanted;
        NSString *suffix;
        size_t pixels;
        NSString *file;
    } looses[] = {
        {iphone, @"60x60", 120, @"60x60@2x.png"},
        {ipad, @"76x76", 152, @"76x76@2x~ipad.png"},
    };
    for (size_t index = 0; index < sizeof(looses) / sizeof(looses[0]); ++index) {
        if (!looses[index].wanted || source == nullptr) {
            continue;
        }
        NSString *path = [tool.compileDirectory
            stringByAppendingPathComponent:[icon.name stringByAppendingString:looses[index].file]];
        CGImageRef resized = image_resize(source, looses[index].pixels, looses[index].pixels, YES);
        if (png_write(resized, path)) {
            [tool.outputs addObject:path];
        } else {
            notice(tool, @"error", nil, @"Failed to write %@", path);
        }
        CGImageRelease(resized);
    }
    NSString *base = icon.name;
    if (iphone) {
        phone[@"CFBundleIconFiles"] = @[ [base stringByAppendingString:@"60x60"] ];
        phone[@"CFBundleIconName"] = base;
    }
    if (ipad) {
        pad[@"CFBundleIconFiles"] = iphone ? @[ [base stringByAppendingString:@"60x60"], [base stringByAppendingString:@"76x76"] ]
                                           : @[ [base stringByAppendingString:@"76x76"] ];
        pad[@"CFBundleIconName"] = base;
    }
}

static void compile_app_icons(ACTool *tool) {
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    if (tool.appIcon != nil) {
        if (tool.iconSets[tool.appIcon] == nil) {
            notice(tool, @"error", nil, @"None of the input catalogs contained a matching stickers icon set or app icon set named  \"%@\".", tool.appIcon);
            return;
        }
        [names addObject:tool.appIcon];
    }
    NSArray<NSString *> *alternates = tool.includeAllAppIcons
                                          ? [tool.iconSets.allKeys sortedArrayUsingSelector:@selector(compare:)]
                                          : tool.alternateIcons;
    for (NSString *alternate in alternates) {
        if (![names containsObject:alternate] && tool.iconSets[alternate] != nil) {
            [names addObject:alternate];
        } else if (tool.iconSets[alternate] == nil) {
            notice(tool, @"warning", nil, @"The alternate app icon \"%@\" was not found.", alternate);
        }
    }
    NSMutableDictionary *icons = [NSMutableDictionary dictionary];
    NSMutableDictionary *pad_icons = [NSMutableDictionary dictionary];
    for (NSString *name in names) {
        NSString *path = tool.iconSets[name];
        ACAppIcon *icon = [path.pathExtension isEqualToString:@"icon"] ? load_icon_composer(tool, path, name)
                                                                        : load_appiconset(tool, path, name);
        if (icon == nil) {
            continue;
        }
        compile_app_icon(tool, icon);
        NSMutableDictionary *phone = [NSMutableDictionary dictionary], *pad = [NSMutableDictionary dictionary];
        if ([name isEqualToString:tool.appIcon]) {
            write_loose_icons(tool, icon, phone, pad);
            if (phone.count > 0) {
                icons[@"CFBundlePrimaryIcon"] = phone;
            }
            if (pad.count > 0) {
                pad_icons[@"CFBundlePrimaryIcon"] = pad;
            }
        } else {
            NSMutableDictionary *alternate_phone = icons[@"CFBundleAlternateIcons"] ?: [NSMutableDictionary dictionary];
            NSMutableDictionary *alternate_pad = pad_icons[@"CFBundleAlternateIcons"] ?: [NSMutableDictionary dictionary];
            alternate_phone[name] = @{@"CFBundleIconName" : name};
            alternate_pad[name] = @{@"CFBundleIconName" : name};
            icons[@"CFBundleAlternateIcons"] = alternate_phone;
            pad_icons[@"CFBundleAlternateIcons"] = alternate_pad;
        }
    }
    BOOL iphone = tool.targetDevices.count == 0 || [tool.targetDevices containsObject:@"iphone"];
    BOOL ipad = tool.targetDevices.count == 0 || [tool.targetDevices containsObject:@"ipad"];
    if (icons.count > 0 && iphone) {
        tool.partialPlist[@"CFBundleIcons"] = icons;
    }
    if (pad_icons.count > 0 && ipad) {
        tool.partialPlist[@"CFBundleIcons~ipad"] = pad_icons;
    }
}

// MARK: - Catalog traversal

static void scan_directory(ACTool *tool, NSString *path, NSString *namespace) {
    NSArray<NSString *> *entries =
        [[NSFileManager.defaultManager contentsOfDirectoryAtPath:path error:nil] sortedArrayUsingSelector:@selector(compare:)];
    for (NSString *entry in entries) {
        NSString *child = [path stringByAppendingPathComponent:entry];
        BOOL directory = NO;
        if (![NSFileManager.defaultManager fileExistsAtPath:child isDirectory:&directory] || !directory) {
            continue;
        }
        NSString *extension = entry.pathExtension;
        NSString *base = entry.stringByDeletingPathExtension;
        NSString *name = namespace.length > 0 ? [namespace stringByAppendingPathComponent:base] : base;
        NSArray *tags = contents_json(tool, child)[@"properties"][@"on-demand-resource-tags"];
        if (tags.count > 0) {
            NSArray *sorted = [tags sortedArrayUsingSelector:@selector(compare:)];
            if (![tool.tagCombinations containsObject:sorted]) {
                [tool.tagCombinations addObject:sorted];
            }
        }
        if (extension.length == 0) {
            BOOL provides = [contents_json(tool, child)[@"properties"][@"provides-namespace"] boolValue];
            scan_directory(tool, child, provides ? name : namespace);
        } else if ([extension isEqualToString:@"colorset"]) {
            tool.colorSets[name] = child;
        } else if ([extension isEqualToString:@"imageset"]) {
            tool.imageSets[name] = child;
        } else if ([extension isEqualToString:@"dataset"]) {
            tool.dataSets[name] = child;
        } else if ([extension isEqualToString:@"appiconset"] || [extension isEqualToString:@"icon"]) {
            tool.iconSets[base] = child;
        } else {
            notice(tool, @"warning", child, @"The %@ asset type is not supported by this compiler and was skipped.", extension);
        }
    }
}

static void scan_inputs(ACTool *tool) {
    for (NSString *input in tool.inputs) {
        BOOL directory = NO;
        if (![NSFileManager.defaultManager fileExistsAtPath:input isDirectory:&directory] || !directory) {
            notice(tool, @"error", input, @"The asset catalog does not exist.");
            continue;
        }
        if ([input.pathExtension isEqualToString:@"icon"]) {
            tool.iconSets[input.lastPathComponent.stringByDeletingPathExtension] = input;
        } else {
            scan_directory(tool, input, @"");
        }
    }
}

// MARK: - Asset symbols

static NSArray<NSString *> *name_words(NSString *name) {
    NSMutableArray<NSString *> *words = [NSMutableArray array];
    NSMutableString *word = [NSMutableString string];
    NSUInteger length = name.length;
    for (NSUInteger index = 0; index < length; ++index) {
        unichar character = [name characterAtIndex:index];
        BOOL alphanumeric = [NSCharacterSet.alphanumericCharacterSet characterIsMember:character];
        if (!alphanumeric) {
            if (word.length > 0) {
                [words addObject:[word copy]];
                [word setString:@""];
            }
            continue;
        }
        BOOL upper = [NSCharacterSet.uppercaseLetterCharacterSet characterIsMember:character];
        if (upper && word.length > 0) {
            unichar previous = [word characterAtIndex:word.length - 1];
            BOOL previous_upper = [NSCharacterSet.uppercaseLetterCharacterSet characterIsMember:previous];
            BOOL next_lower = index + 1 < length &&
                              [NSCharacterSet.lowercaseLetterCharacterSet characterIsMember:[name characterAtIndex:index + 1]];
            if (!previous_upper || next_lower) {
                [words addObject:[word copy]];
                [word setString:@""];
            }
        }
        [word appendFormat:@"%C", character];
    }
    if (word.length > 0) {
        [words addObject:word];
    }
    return words;
}

static NSString *swift_symbol(NSString *name, NSString *suffix) {
    NSMutableArray<NSString *> *words = [name_words(name) mutableCopy];
    if (words.count > 1 && [words.lastObject caseInsensitiveCompare:suffix] == NSOrderedSame) {
        [words removeLastObject];
    }
    NSMutableString *symbol = [NSMutableString string];
    for (NSUInteger index = 0; index < words.count; ++index) {
        NSString *word = words[index];
        [symbol appendString:index == 0 ? word.lowercaseString
                                        : [[word substringToIndex:1].uppercaseString stringByAppendingString:[word substringFromIndex:1]]];
    }
    if (symbol.length == 0 || [NSCharacterSet.decimalDigitCharacterSet characterIsMember:[symbol characterAtIndex:0]]) {
        [symbol insertString:@"_" atIndex:0];
    }
    static NSSet<NSString *> *keywords;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        keywords = [NSSet setWithArray:@[
            @"associatedtype", @"class", @"deinit", @"enum", @"extension", @"fileprivate", @"func", @"import", @"init",
            @"inout", @"internal", @"let", @"open", @"operator", @"private", @"protocol", @"public", @"rethrows",
            @"static", @"struct", @"subscript", @"typealias", @"var", @"break", @"case", @"continue", @"default",
            @"defer", @"do", @"else", @"fallthrough", @"for", @"guard", @"if", @"in", @"repeat", @"return", @"switch",
            @"where", @"while", @"as", @"catch", @"false", @"is", @"nil", @"super", @"self", @"Self", @"throw",
            @"throws", @"true", @"try", @"Type"
        ]];
    });
    return [keywords containsObject:symbol] ? [NSString stringWithFormat:@"`%@`", symbol] : symbol;
}

static NSString *objc_symbol(NSString *name) {
    NSMutableString *symbol = [NSMutableString string];
    for (NSString *word in name_words(name)) {
        [symbol appendString:[[word substringToIndex:1].uppercaseString stringByAppendingString:[word substringFromIndex:1]]];
    }
    return symbol;
}

static BOOL needs_backdeployment(ACTool *tool) {
    NSInteger major = tool.deploymentTarget.integerValue;
    if ([tool.platform hasPrefix:@"macos"]) {
        return major < 14;
    }
    if ([tool.platform hasPrefix:@"watch"]) {
        return major < 10;
    }
    if ([tool.platform hasPrefix:@"xr"]) {
        return NO;
    }
    return major < 17;
}

static NSString *swift_symbols_source(ACTool *tool, NSArray<NSString *> *colors, NSArray<NSString *> *images) {
    NSMutableString *source = [NSMutableString stringWithString:@"import Foundation\n"
                                                                @"#if canImport(AppKit)\nimport AppKit\n#endif\n"
                                                                @"#if canImport(UIKit)\nimport UIKit\n#endif\n"
                                                                @"#if canImport(SwiftUI)\nimport SwiftUI\n#endif\n"
                                                                @"#if canImport(DeveloperToolsSupport)\nimport DeveloperToolsSupport\n#endif\n\n"
                                                                @"#if SWIFT_PACKAGE\nprivate let resourceBundle = Foundation.Bundle.module\n#else\n"
                                                                @"private class ResourceBundleClass {}\n"
                                                                @"private let resourceBundle = Foundation.Bundle(for: ResourceBundleClass.self)\n#endif\n\n"
                                                                @"// MARK: - Color Symbols -\n\n"
                                                                @"@available(iOS 11.0, macOS 10.13, tvOS 11.0, *)\nextension ColorResource {\n\n"];
    for (NSString *color in colors) {
        [source appendFormat:@"    /// The \"%@\" asset catalog color resource.\n    static let %@ = ColorResource(name: \"%@\", bundle: resourceBundle)\n\n",
                             color, swift_symbol(color, @"Color"), color];
    }
    [source appendString:@"}\n\n// MARK: - Image Symbols -\n\n@available(iOS 11.0, macOS 10.7, tvOS 11.0, *)\nextension ImageResource {\n\n"];
    for (NSString *image in images) {
        [source appendFormat:@"    /// The \"%@\" asset catalog image resource.\n    static let %@ = ImageResource(name: \"%@\", bundle: resourceBundle)\n\n",
                             image, swift_symbol(image, @"Image"), image];
    }
    [source appendString:@"}\n\n"];
    if (tool.swiftSymbolExtensions) {
        [source appendString:@"// MARK: - Color Symbol Extensions -\n\n#if canImport(AppKit)\n@available(macOS 10.13, *)\n@available(macCatalyst, unavailable)\nextension AppKit.NSColor {\n\n"];
        for (NSString *color in colors) {
            [source appendFormat:@"    /// The \"%@\" asset catalog color.\n    static var %@: AppKit.NSColor {\n#if !targetEnvironment(macCatalyst)\n        .init(resource: .%@)\n#else\n        .init()\n#endif\n    }\n\n",
                                 color, swift_symbol(color, @"Color"), swift_symbol(color, @"Color")];
        }
        [source appendString:@"}\n#endif\n\n#if canImport(UIKit)\n@available(iOS 11.0, tvOS 11.0, *)\n@available(watchOS, unavailable)\nextension UIKit.UIColor {\n\n"];
        for (NSString *color in colors) {
            [source appendFormat:@"    /// The \"%@\" asset catalog color.\n    static var %@: UIKit.UIColor {\n#if !os(watchOS)\n        .init(resource: .%@)\n#else\n        .init()\n#endif\n    }\n\n",
                                 color, swift_symbol(color, @"Color"), swift_symbol(color, @"Color")];
        }
        [source appendString:@"}\n#endif\n\n#if canImport(SwiftUI)\n@available(iOS 13.0, macOS 10.15, tvOS 13.0, watchOS 6.0, *)\nextension SwiftUI.Color {\n\n"];
        for (NSString *color in colors) {
            [source appendFormat:@"    /// The \"%@\" asset catalog color.\n    static var %@: SwiftUI.Color { .init(.%@) }\n\n",
                                 color, swift_symbol(color, @"Color"), swift_symbol(color, @"Color")];
        }
        [source appendString:@"}\n\n@available(iOS 13.0, macOS 10.15, tvOS 13.0, watchOS 6.0, *)\nextension SwiftUI.ShapeStyle where Self == SwiftUI.Color {\n\n"];
        for (NSString *color in colors) {
            [source appendFormat:@"    /// The \"%@\" asset catalog color.\n    static var %@: SwiftUI.Color { .init(.%@) }\n\n",
                                 color, swift_symbol(color, @"Color"), swift_symbol(color, @"Color")];
        }
        [source appendString:@"}\n#endif\n\n// MARK: - Image Symbol Extensions -\n\n#if canImport(AppKit)\n@available(macOS 10.7, *)\n@available(macCatalyst, unavailable)\nextension AppKit.NSImage {\n\n"];
        for (NSString *image in images) {
            [source appendFormat:@"    /// The \"%@\" asset catalog image.\n    static var %@: AppKit.NSImage {\n#if !targetEnvironment(macCatalyst)\n        .init(resource: .%@)\n#else\n        .init()\n#endif\n    }\n\n",
                                 image, swift_symbol(image, @"Image"), swift_symbol(image, @"Image")];
        }
        [source appendString:@"}\n#endif\n\n#if canImport(UIKit)\n@available(iOS 11.0, tvOS 11.0, *)\n@available(watchOS, unavailable)\nextension UIKit.UIImage {\n\n"];
        for (NSString *image in images) {
            [source appendFormat:@"    /// The \"%@\" asset catalog image.\n    static var %@: UIKit.UIImage {\n#if !os(watchOS)\n        .init(resource: .%@)\n#else\n        .init()\n#endif\n    }\n\n",
                                 image, swift_symbol(image, @"Image"), swift_symbol(image, @"Image")];
        }
        [source appendString:@"}\n#endif\n\n"];
    }
    if (!needs_backdeployment(tool)) {
        [source deleteCharactersInRange:NSMakeRange(source.length - 1, 1)];
        return source;
    }
    [source appendString:
                @"// MARK: - Backwards Deployment Support -\n\n"
                @"/// A color resource.\nstruct ColorResource: Swift.Hashable, Swift.Sendable {\n\n"
                @"    /// An asset catalog color resource name.\n    fileprivate let name: Swift.String\n\n"
                @"    /// An asset catalog color resource bundle.\n    fileprivate let bundle: Foundation.Bundle\n\n"
                @"    /// Initialize a `ColorResource` with `name` and `bundle`.\n    init(name: Swift.String, bundle: Foundation.Bundle) {\n"
                @"        self.name = name\n        self.bundle = bundle\n    }\n\n}\n\n"
                @"/// An image resource.\nstruct ImageResource: Swift.Hashable, Swift.Sendable {\n\n"
                @"    /// An asset catalog image resource name.\n    fileprivate let name: Swift.String\n\n"
                @"    /// An asset catalog image resource bundle.\n    fileprivate let bundle: Foundation.Bundle\n\n"
                @"    /// Initialize an `ImageResource` with `name` and `bundle`.\n    init(name: Swift.String, bundle: Foundation.Bundle) {\n"
                @"        self.name = name\n        self.bundle = bundle\n    }\n\n}\n\n"
                @"#if canImport(AppKit)\n@available(macOS 10.13, *)\n@available(macCatalyst, unavailable)\nextension AppKit.NSColor {\n\n"
                @"    /// Initialize a `NSColor` with a color resource.\n    convenience init(resource: ColorResource) {\n"
                @"        self.init(named: NSColor.Name(resource.name), bundle: resource.bundle)!\n    }\n\n}\n\n"
                @"protocol _ACResourceInitProtocol {}\nextension AppKit.NSImage: _ACResourceInitProtocol {}\n\n"
                @"@available(macOS 10.7, *)\n@available(macCatalyst, unavailable)\nextension _ACResourceInitProtocol {\n\n"
                @"    /// Initialize a `NSImage` with an image resource.\n    init(resource: ImageResource) {\n"
                @"        self = resource.bundle.image(forResource: NSImage.Name(resource.name))! as! Self\n    }\n\n}\n#endif\n\n"
                @"#if canImport(UIKit)\n@available(iOS 11.0, tvOS 11.0, *)\n@available(watchOS, unavailable)\nextension UIKit.UIColor {\n\n"
                @"    /// Initialize a `UIColor` with a color resource.\n    convenience init(resource: ColorResource) {\n#if !os(watchOS)\n"
                @"        self.init(named: resource.name, in: resource.bundle, compatibleWith: nil)!\n#else\n        self.init()\n#endif\n    }\n\n}\n\n"
                @"@available(iOS 11.0, tvOS 11.0, *)\n@available(watchOS, unavailable)\nextension UIKit.UIImage {\n\n"
                @"    /// Initialize a `UIImage` with an image resource.\n    convenience init(resource: ImageResource) {\n#if !os(watchOS)\n"
                @"        self.init(named: resource.name, in: resource.bundle, compatibleWith: nil)!\n#else\n        self.init()\n#endif\n    }\n\n}\n#endif\n\n"
                @"#if canImport(SwiftUI)\n@available(iOS 13.0, macOS 10.15, tvOS 13.0, watchOS 6.0, *)\nextension SwiftUI.Color {\n\n"
                @"    /// Initialize a `Color` with a color resource.\n    init(_ resource: ColorResource) {\n"
                @"        self.init(resource.name, bundle: resource.bundle)\n    }\n\n}\n\n"
                @"@available(iOS 13.0, macOS 10.15, tvOS 13.0, watchOS 6.0, *)\nextension SwiftUI.Image {\n\n"
                @"    /// Initialize an `Image` with an image resource.\n    init(_ resource: ImageResource) {\n"
                @"        self.init(resource.name, bundle: resource.bundle)\n    }\n\n}\n#endif"];
    return source;
}

static NSString *objc_symbols_source(NSArray<NSString *> *colors, NSArray<NSString *> *images) {
    NSMutableString *source = [NSMutableString stringWithString:@"#import <Foundation/Foundation.h>\n\n"
                                                                @"#if __has_attribute(swift_private)\n"
                                                                @"#define AC_SWIFT_PRIVATE __attribute__((swift_private))\n"
                                                                @"#else\n#define AC_SWIFT_PRIVATE\n#endif\n\n"];
    if (colors.count > 0) {
        [source appendString:@"#pragma mark - Colors\n\n"];
        for (NSString *color in colors) {
            [source appendFormat:@"/// The \"%@\" asset catalog color resource.\nstatic NSString * const ACColorName%@ AC_SWIFT_PRIVATE = @\"%@\";\n\n",
                                 color, objc_symbol(color), color];
        }
    }
    if (images.count > 0) {
        [source appendString:@"#pragma mark - Images\n\n"];
        for (NSString *image in images) {
            [source appendFormat:@"/// The \"%@\" asset catalog image resource.\nstatic NSString * const ACImageName%@ AC_SWIFT_PRIVATE = @\"%@\";\n\n",
                                 image, objc_symbol(image), image];
        }
    }
    [source appendString:@"#undef AC_SWIFT_PRIVATE\n"];
    return source;
}

static void write_output(ACTool *tool, NSString *path, NSData *data) {
    NSError *error = nil;
    if ([data writeToFile:path options:NSDataWritingAtomic error:&error]) {
        [tool.outputs addObject:path];
    } else {
        notice(tool, @"error", nil, @"Failed to write %@: %@", path, error.localizedDescription);
    }
}

static void generate_symbols(ACTool *tool) {
    NSMutableArray<NSString *> *colors = [NSMutableArray array];
    for (NSString *name in [tool.colorSets.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        NSDictionary *contents = contents_json(tool, tool.colorSets[name]);
        for (NSDictionary *entry in contents[@"colors"]) {
            if (entry[@"color"] != nil) {
                [colors addObject:name];
                break;
            }
        }
    }
    NSMutableArray<NSString *> *images = [NSMutableArray array];
    for (NSString *name in [tool.imageSets.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        NSDictionary *contents = contents_json(tool, tool.imageSets[name]);
        for (NSDictionary *entry in contents[@"images"]) {
            if (entry[@"filename"] != nil) {
                [images addObject:name];
                break;
            }
        }
    }
    if (tool.symbolIndex != nil) {
        NSMutableArray *color_index = [NSMutableArray array], *image_index = [NSMutableArray array];
        for (NSString *color in colors) {
            [color_index addObject:@{@"name" : color, @"symbol" : swift_symbol(color, @"Color"), @"objcSymbol" : [@"ACColorName" stringByAppendingString:objc_symbol(color)]}];
        }
        for (NSString *image in images) {
            [image_index addObject:@{@"name" : image, @"symbol" : swift_symbol(image, @"Image"), @"objcSymbol" : [@"ACImageName" stringByAppendingString:objc_symbol(image)]}];
        }
        NSData *data = [NSPropertyListSerialization dataWithPropertyList:@{@"colors" : color_index, @"images" : image_index, @"symbols" : @[]}
                                                                  format:NSPropertyListXMLFormat_v1_0
                                                                 options:0
                                                                   error:nil];
        write_output(tool, tool.symbolIndex, data);
    }
    if (tool.objcSymbols != nil) {
        write_output(tool, tool.objcSymbols, [objc_symbols_source(colors, images) dataUsingEncoding:NSUTF8StringEncoding]);
    }
    if (tool.swiftSymbols != nil) {
        write_output(tool, tool.swiftSymbols,
                     [swift_symbols_source(tool, colors, images) dataUsingEncoding:NSUTF8StringEncoding]);
    }
}

// MARK: - Compilation

static void compile(ACTool *tool) {
    if (tool.compileDirectory == nil) {
        notice(tool, @"error", nil, @"No output directory was specified with --compile.");
        return;
    }
    if (!coreui_load()) {
        notice(tool, @"error", nil, @"CoreUI is not available.");
        return;
    }
    [NSFileManager.defaultManager createDirectoryAtPath:tool.compileDirectory withIntermediateDirectories:YES attributes:nil error:nil];
    for (NSString *name in [tool.colorSets.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        compile_colorset(tool, tool.colorSets[name], name);
    }
    for (NSString *name in [tool.imageSets.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        compile_imageset(tool, tool.imageSets[name], name);
    }
    for (NSString *name in [tool.dataSets.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        compile_dataset(tool, tool.dataSets[name], name);
    }
    compile_app_icons(tool);
    if (tool.accentColor != nil && [tool.colorsWithValues containsObject:tool.accentColor]) {
        tool.partialPlist[@"NSAccentColorName"] = tool.accentColor;
    } else if (tool.accentColor != nil && tool.colorSets[tool.accentColor] == nil) {
        notice(tool, @"warning", nil, @"Accent color \"%@\" is not present in any asset catalogs.", tool.accentColor);
    }
    if (has_errors(tool)) {
        return;
    }
    if (tool.renditions.count > 0) {
        NSString *car = [tool.compileDirectory stringByAppendingPathComponent:@"Assets.car"];
        if (write_car(tool, car)) {
            [tool.outputs addObject:car];
        } else {
            notice(tool, @"error", nil, @"Failed to write %@", car);
        }
    }
    if (tool.partialInfoPlist != nil) {
        write_output(tool, tool.partialInfoPlist,
                     [NSPropertyListSerialization dataWithPropertyList:tool.partialPlist
                                                                format:NSPropertyListXMLFormat_v1_0
                                                               options:0
                                                                 error:nil]);
    }
}

// Paths in the output are the guest's.
static NSString *guest_path(ACTool *tool, NSString *path) {
    char guest[DARWIN_PATH_MAX];
    if (!darwin_guest_path_from_host(darwin_builtin_container(tool.run), path.fileSystemRepresentation, guest)) {
        return path;
    }
    return [NSString stringWithUTF8String:guest];
}

static void write_dependency_info(ACTool *tool) {
    NSMutableData *data = [NSMutableData data];
    void (^append)(uint8_t, NSString *) = ^(uint8_t opcode, NSString *text) {
        [data appendBytes:&opcode length:1];
        [data appendBytes:text.fileSystemRepresentation length:strlen(text.fileSystemRepresentation) + 1];
    };
    append(0x00, [@"actool-" stringByAppendingString:actool_bundle_version]);
    for (NSString *input in tool.inputs) {
        append(0x10, guest_path(tool, input));
    }
    for (NSString *output in tool.outputs) {
        append(0x40, guest_path(tool, output));
    }
    [data writeToFile:tool.dependencyInfo atomically:YES];
}

// MARK: - Output

static void report(ACTool *tool, NSDictionary *results, FILE *out) {
    NSMutableDictionary *document = [results mutableCopy];
    NSMutableArray *errors = [NSMutableArray array], *warnings = [NSMutableArray array], *notes = [NSMutableArray array];
    for (ACNotice *entry in tool.notices) {
        NSMutableArray *list = [entry.kind isEqualToString:@"error"]     ? errors
                               : [entry.kind isEqualToString:@"warning"] ? warnings
                                                                         : notes;
        if ((list == warnings && !tool.showWarnings) || (list == notes && !tool.showNotices)) {
            continue;
        }
        NSMutableDictionary *item = [NSMutableDictionary dictionaryWithObject:entry.message forKey:@"description"];
        if (entry.path != nil) {
            item[@"catalog"] = guest_path(tool, entry.path);
        }
        [list addObject:item];
    }
    if (errors.count > 0) {
        document[@"com.apple.actool.errors"] = errors;
    }
    if (warnings.count > 0) {
        document[@"com.apple.actool.document.warnings"] = warnings;
    }
    if (notes.count > 0) {
        document[@"com.apple.actool.document.notices"] = notes;
    }
    if (tool.format != OUTPUT_HUMAN) {
        NSData *data = [NSPropertyListSerialization
            dataWithPropertyList:document
                          format:tool.format == OUTPUT_XML ? NSPropertyListXMLFormat_v1_0 : NSPropertyListBinaryFormat_v1_0
                         options:0
                           error:nil];
        fwrite(data.bytes, 1, data.length, out);
        return;
    }
    NSArray *order = @[
        @"com.apple.actool.errors", @"com.apple.actool.document.warnings", @"com.apple.actool.document.notices",
        @"com.apple.actool.version", @"com.apple.actool.asset-tag-combinations", @"com.apple.actool.compilation-results"
    ];
    for (NSString *section in order) {
        id value = document[section];
        if (value == nil) {
            continue;
        }
        fprintf(out, "/* %s */\n", section.UTF8String);
        if ([section isEqualToString:@"com.apple.actool.compilation-results"]) {
            for (NSString *file in value[@"output-files"]) {
                fprintf(out, "%s\n", file.UTF8String);
            }
        } else if ([value isKindOfClass:NSDictionary.class]) {
            for (NSString *key in [[value allKeys] sortedArrayUsingSelector:@selector(compare:)]) {
                fprintf(out, "%s: %s\n", key.UTF8String, [[value[key] description] UTF8String]);
            }
        } else if ([section hasPrefix:@"com.apple.actool.asset-tag"]) {
            for (NSArray *combination in value) {
                fprintf(out, "%s\n", [combination componentsJoinedByString:@", "].UTF8String);
            }
        } else {
            NSString *kind = [section isEqualToString:@"com.apple.actool.errors"]                ? @"error"
                             : [section isEqualToString:@"com.apple.actool.document.warnings"] ? @"warning"
                                                                                               : @"note";
            for (NSDictionary *item in value) {
                fprintf(out, "%s: %s: %s\n", [item[@"catalog"] ?: @"" UTF8String], kind.UTF8String,
                        [item[@"description"] UTF8String]);
            }
        }
        fprintf(out, "\n");
    }
}

// MARK: - Arguments

// Arguments name the guest's files, which actool works on at their host paths.
static NSString *host_path(ACTool *tool, NSString *path, FILE *err) {
    char host[PATH_MAX];
    if (!darwin_builtin_host_path(tool.run, path.fileSystemRepresentation, host)) {
        fprintf(err, "actool: error: %s: %s\n", path.fileSystemRepresentation, strerror(errno));
        return nil;
    }
    return [NSString stringWithUTF8String:host];
}

static BOOL parse_arguments(ACTool *tool, int argc, char **argv, FILE *err) {
    static NSSet<NSString *> *flags, *path_options;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        path_options = [NSSet setWithArray:@[
            @"--compile", @"--output-partial-info-plist", @"--export-dependency-info", @"--generate-swift-asset-symbols",
            @"--generate-objc-asset-symbols", @"--generate-asset-symbol-index",
        ]];
        flags = [NSSet setWithArray:@[
            @"--version", @"--print-asset-tag-combinations", @"--notices", @"--warnings", @"--errors",
            @"--compress-pngs", @"--include-all-app-icons", @"--skip-app-store-deployment", @"--print-contents",
            @"--include-sticker-content", @"--allow-skipping-asset-pack-name-collisions",
        ]];
    });
    for (int index = 1; index < argc; ++index) {
        NSString *argument = [NSString stringWithUTF8String:argv[index]];
        if (![argument hasPrefix:@"--"]) {
            NSString *input = host_path(tool, argument, err);
            if (input == nil) {
                return NO;
            }
            [tool.inputs addObject:input];
            continue;
        }
        if ([flags containsObject:argument]) {
            if ([argument isEqualToString:@"--version"]) {
                tool.printVersion = YES;
            } else if ([argument isEqualToString:@"--print-asset-tag-combinations"]) {
                tool.printTagCombinations = YES;
            } else if ([argument isEqualToString:@"--notices"]) {
                tool.showNotices = YES;
            } else if ([argument isEqualToString:@"--warnings"]) {
                tool.showWarnings = YES;
            } else if ([argument isEqualToString:@"--include-all-app-icons"]) {
                tool.includeAllAppIcons = YES;
            }
            continue;
        }
        if (index + 1 >= argc) {
            fprintf(err, "actool: error: option %s requires a value\n", argv[index]);
            return NO;
        }
        NSString *value = [NSString stringWithUTF8String:argv[++index]];
        if ([path_options containsObject:argument]) {
            value = host_path(tool, value, err);
            if (value == nil) {
                return NO;
            }
        }
        if ([argument isEqualToString:@"--compile"]) {
            tool.compileDirectory = value;
        } else if ([argument isEqualToString:@"--output-partial-info-plist"]) {
            tool.partialInfoPlist = value;
        } else if ([argument isEqualToString:@"--export-dependency-info"]) {
            tool.dependencyInfo = value;
        } else if ([argument isEqualToString:@"--app-icon"]) {
            tool.appIcon = value;
        } else if ([argument isEqualToString:@"--alternate-app-icon"]) {
            [tool.alternateIcons addObject:value];
        } else if ([argument isEqualToString:@"--accent-color"]) {
            tool.accentColor = value;
        } else if ([argument isEqualToString:@"--platform"]) {
            tool.platform = value;
        } else if ([argument isEqualToString:@"--minimum-deployment-target"]) {
            tool.deploymentTarget = value;
        } else if ([argument isEqualToString:@"--target-device"]) {
            [tool.targetDevices addObject:value];
        } else if ([argument isEqualToString:@"--generate-swift-asset-symbols"]) {
            tool.swiftSymbols = value;
        } else if ([argument isEqualToString:@"--generate-objc-asset-symbols"]) {
            tool.objcSymbols = value;
        } else if ([argument isEqualToString:@"--generate-asset-symbol-index"]) {
            tool.symbolIndex = value;
        } else if ([argument isEqualToString:@"--generate-swift-asset-symbol-extensions"]) {
            tool.swiftSymbolExtensions = [value isEqualToString:@"YES"];
        } else if ([argument isEqualToString:@"--output-format"]) {
            if ([value isEqualToString:@"xml1"]) {
                tool.format = OUTPUT_XML;
            } else if ([value isEqualToString:@"binary1"]) {
                tool.format = OUTPUT_BINARY;
            } else if ([value isEqualToString:@"human-readable-text"]) {
                tool.format = OUTPUT_HUMAN;
            } else {
                fprintf(err, "actool: error: unknown output format %s\n", value.UTF8String);
                return NO;
            }
        }
    }
    return YES;
}

// actool of any Xcode: compiles asset catalogs and answers the queries xcodebuild makes of it.
static int actool_main(darwin_builtin_run *run, int argc, char **argv) {
    FILE *out = darwin_builtin_stdout(run), *err = darwin_builtin_stderr(run);
    @autoreleasepool {
        ACTool *tool = [ACTool new];
        tool.run = run;
        tool.format = OUTPUT_XML;
        tool.platform = @"iphoneos";
        tool.alternateIcons = [NSMutableArray array];
        tool.targetDevices = [NSMutableOrderedSet orderedSet];
        tool.inputs = [NSMutableArray array];
        tool.notices = [NSMutableArray array];
        tool.outputs = [NSMutableArray array];
        tool.renditions = [NSMutableArray array];
        tool.identifiers = [NSMutableDictionary dictionary];
        tool.iconSets = [NSMutableDictionary dictionary];
        tool.colorSets = [NSMutableDictionary dictionary];
        tool.imageSets = [NSMutableDictionary dictionary];
        tool.dataSets = [NSMutableDictionary dictionary];
        tool.colorsWithValues = [NSMutableSet set];
        tool.tagCombinations = [NSMutableArray array];
        tool.partialPlist = [NSMutableDictionary dictionary];
        if (!parse_arguments(tool, argc, argv, err)) {
            return 1;
        }
        NSMutableDictionary *results = [NSMutableDictionary dictionary];
        if (tool.printVersion) {
            results[@"com.apple.actool.version"] =
                @{@"bundle-version" : actool_bundle_version, @"short-bundle-version" : actool_short_version};
        }
        if (tool.printTagCombinations || tool.compileDirectory != nil || tool.swiftSymbols != nil ||
            tool.objcSymbols != nil || tool.symbolIndex != nil) {
            scan_inputs(tool);
        }
        if (tool.printTagCombinations) {
            results[@"com.apple.actool.asset-tag-combinations"] = tool.tagCombinations;
        }
        if (!has_errors(tool)) {
            if (tool.swiftSymbols != nil || tool.objcSymbols != nil || tool.symbolIndex != nil) {
                generate_symbols(tool);
            } else if (tool.compileDirectory != nil) {
                compile(tool);
            }
        }
        if (tool.compileDirectory != nil || tool.swiftSymbols != nil || tool.objcSymbols != nil || tool.symbolIndex != nil) {
            if (tool.dependencyInfo != nil) {
                write_dependency_info(tool);
            }
            NSMutableArray<NSString *> *outputs = [NSMutableArray array];
            for (NSString *output in tool.outputs) {
                [outputs addObject:guest_path(tool, output)];
            }
            results[@"com.apple.actool.compilation-results"] =
                @{@"output-files" : [outputs sortedArrayUsingSelector:@selector(compare:)]};
        }
        report(tool, results, out);
        fflush(out);
        return has_errors(tool) ? 1 : 0;
    }
}
DARWIN_BUILTIN("*/usr/bin/actool", actool_main)

void swipterm_darwin_link_xcode_tools(void) {}
