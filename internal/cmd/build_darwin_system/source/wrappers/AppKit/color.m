#import "appkit.h"

@interface UIColor : NSObject <NSSecureCoding>
+ (instancetype)colorWithCGColor:(CGColorRef)color;
+ (instancetype)colorWithRed:(CGFloat)red green:(CGFloat)green blue:(CGFloat)blue alpha:(CGFloat)alpha;
+ (instancetype)colorWithWhite:(CGFloat)white alpha:(CGFloat)alpha;
+ (instancetype)colorWithHue:(CGFloat)hue saturation:(CGFloat)saturation brightness:(CGFloat)brightness alpha:(CGFloat)alpha;
+ (instancetype)colorNamed:(NSString *)name;
@property(nonatomic, readonly) CGColorRef CGColor;
- (BOOL)getRed:(CGFloat *)red green:(CGFloat *)green blue:(CGFloat *)blue alpha:(CGFloat *)alpha;
@end

@interface NSColor : UIColor
@end

SWIPTERM_EXPORT
@interface NSColorSpace : NSObject
@property(nonatomic, readonly) CGColorSpaceRef CGColorSpace;
@property(nonatomic, readonly) NSInteger numberOfColorComponents;
@end

@implementation NSColorSpace
- (instancetype)initWithCGColorSpace:(CGColorSpaceRef)space {
    if (!space) return nil;
    self = [super init];
    if (self) _CGColorSpace = CGColorSpaceRetain(space);
    return self;
}

- (void)dealloc {
    CGColorSpaceRelease(_CGColorSpace);
}

+ (instancetype)specialColorSpaceWithID:(NSInteger)identifier {
    CGColorSpaceRef space;
    switch (identifier) {
        case 1: space = CGColorSpaceCreateWithName(kCGColorSpaceGenericRGB); break;
        case 2: space = CGColorSpaceCreateWithName(kCGColorSpaceGenericGray); break;
        case 3: space = CGColorSpaceCreateWithName(kCGColorSpaceGenericCMYK); break;
        case 4: space = CGColorSpaceCreateDeviceRGB(); break;
        case 5: space = CGColorSpaceCreateDeviceGray(); break;
        case 6: space = CGColorSpaceCreateDeviceCMYK(); break;
        case 7: space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB); break;
        case 8: space = CGColorSpaceCreateWithName(kCGColorSpaceAdobeRGB1998); break;
        case 9: space = CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2); break;
        case 12: space = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3); break;
        default: return nil;
    }
    NSColorSpace *result = [[self alloc] initWithCGColorSpace:space];
    CGColorSpaceRelease(space);
    return result;
}

+ (instancetype)genericRGBColorSpace { return [self specialColorSpaceWithID:1]; }
+ (instancetype)genericGrayColorSpace { return [self specialColorSpaceWithID:2]; }
+ (instancetype)genericCMYKColorSpace { return [self specialColorSpaceWithID:3]; }
+ (instancetype)deviceRGBColorSpace { return [self specialColorSpaceWithID:4]; }
+ (instancetype)deviceGrayColorSpace { return [self specialColorSpaceWithID:5]; }
+ (instancetype)deviceCMYKColorSpace { return [self specialColorSpaceWithID:6]; }
+ (instancetype)sRGBColorSpace { return [self specialColorSpaceWithID:7]; }
+ (instancetype)adobeRGB1998ColorSpace { return [self specialColorSpaceWithID:8]; }
+ (instancetype)genericGamma22GrayColorSpace { return [self specialColorSpaceWithID:9]; }
+ (instancetype)displayP3ColorSpace { return [self specialColorSpaceWithID:12]; }

- (NSInteger)numberOfColorComponents {
    return CGColorSpaceGetNumberOfComponents(_CGColorSpace);
}

- (NSInteger)colorSpaceModel {
    return CGColorSpaceGetModel(_CGColorSpace);
}

- (BOOL)isEqual:(id)other {
    return [other isKindOfClass:NSColorSpace.class] && CFEqual(_CGColorSpace, [other CGColorSpace]);
}

- (NSUInteger)hash {
    return CFHash(_CGColorSpace);
}
@end

SWIPTERM_EXPORT
@interface NSCatalogColor : NSColor
@property(nonatomic, readonly, copy) NSString *catalogNameComponent;
@property(nonatomic, readonly, copy) NSString *colorNameComponent;
@end

@implementation NSCatalogColor {
    UIColor *_genericColor;
}
- (instancetype)initWithCatalogName:(NSString *)catalog colorName:(NSString *)name genericColor:(UIColor *)color {
    self = [super init];
    if (self) {
        _catalogNameComponent = [catalog copy];
        _colorNameComponent = [name copy];
        _genericColor = color;
    }
    return self;
}

+ (id)newWithCoder:(NSCoder *)coder zone:(NSZone *)zone {
    if (coder.allowsKeyedCoding) return [coder decodeObjectOfClass:UIColor.class forKey:@"NSColor"];
    [coder decodeObject];
    [coder decodeObject];
    return [coder decodeObject];
}

- (CGColorRef)CGColor {
    return _genericColor.CGColor;
}

- (NSInteger)type {
    return 2;
}

- (Class)classForCoder {
    return NSColor.class;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    return [self initWithCatalogName:[coder decodeObjectOfClass:NSString.class forKey:@"NSCatalogName"]
                           colorName:[coder decodeObjectOfClass:NSString.class forKey:@"NSColorName"]
                        genericColor:[coder decodeObjectOfClass:UIColor.class forKey:@"NSColor"]];
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [coder encodeInt:6 forKey:@"NSColorSpace"];
    [coder encodeObject:_catalogNameComponent forKey:@"NSCatalogName"];
    [coder encodeObject:_colorNameComponent forKey:@"NSColorName"];
    [coder encodeObject:_genericColor forKey:@"NSColor"];
}
@end

@implementation NSColor (AppKitColors)
static BOOL ignores_alpha;

+ (BOOL)ignoresAlpha {
    return ignores_alpha;
}

+ (void)setIgnoresAlpha:(BOOL)value {
    ignores_alpha = value;
}

+ (UIColor *)colorWithCalibratedHue:(CGFloat)hue saturation:(CGFloat)saturation
                         brightness:(CGFloat)brightness alpha:(CGFloat)alpha {
    return [UIColor colorWithHue:hue saturation:saturation brightness:brightness alpha:alpha];
}

+ (UIColor *)colorWithSRGBRed:(CGFloat)red green:(CGFloat)green blue:(CGFloat)blue alpha:(CGFloat)alpha {
    return [UIColor colorWithRed:red green:green blue:blue alpha:alpha];
}

+ (UIColor *)colorWithGenericGamma22White:(CGFloat)white alpha:(CGFloat)alpha {
    return [UIColor colorWithWhite:white alpha:alpha];
}

+ (UIColor *)colorWithColorSpace:(NSColorSpace *)space components:(const CGFloat *)components count:(NSInteger)count {
    if (count != space.numberOfColorComponents + 1) return nil;
    CGColorRef color = CGColorCreate(space.CGColorSpace, components);
    if (!color) return nil;
    UIColor *result = [UIColor colorWithCGColor:color];
    CGColorRelease(color);
    return result;
}

+ (UIColor *)colorWithCatalogName:(NSString *)catalog colorName:(NSString *)name {
    UIColor *color;
    if ([catalog isEqualToString:@"System"] && [name isEqualToString:@"controlColor"]) {
        color = [UIColor colorWithWhite:1 alpha:63.0 / 255.0];
    } else {
        color = [UIColor colorNamed:name];
    }
    if (!color) return nil;
    return [[NSCatalogColor alloc] initWithCatalogName:catalog colorName:name genericColor:color];
}

+ (UIColor *)controlColor {
    return [self colorWithCatalogName:@"System" colorName:@"controlColor"];
}
@end

@implementation UIColor (AppKitColorComponents)
- (UIColor *)NSColor {
    return self;
}

- (UIColor *)blendedColorWithFraction:(CGFloat)fraction ofColor:(UIColor *)color {
    CGFloat a[4], b[4];
    if (![self getRed:a green:a+1 blue:a+2 alpha:a+3] || ![color getRed:b green:b+1 blue:b+2 alpha:b+3]) return nil;
    fraction = MIN(1, MAX(0, fraction));
    for (size_t i = 0; i < 4; i++) a[i] += (b[i] - a[i]) * fraction;
    return [UIColor colorWithRed:a[0] green:a[1] blue:a[2] alpha:a[3]];
}
@end
