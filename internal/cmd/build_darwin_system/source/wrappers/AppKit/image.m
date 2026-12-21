#import "appkit.h"

SWIPTERM_EXPORT
@interface NSImage : NSObject <NSCopying, NSSecureCoding>
@property(nonatomic) CGSize size;
@property(nonatomic, readonly, copy) NSString *name;
@end

@implementation NSImage {
    NSMutableArray *_representations;
}
+ (BOOL)supportsSecureCoding { return YES; }

- (instancetype)initWithSize:(CGSize)size {
    if ((self = [super init])) {
        _size = size;
        _representations = [NSMutableArray new];
    }
    return self;
}

- (instancetype)init { return [self initWithSize:CGSizeZero]; }

- (id)copyWithZone:(NSZone *)zone {
    NSImage *image = [[self.class allocWithZone:zone] initWithSize:_size];
    image->_representations = _representations.mutableCopy;
    return image;
}

- (void)addRepresentation:(id)representation {
    [_representations addObject:representation];
}

- (NSArray *)representations { return _representations.copy; }

static NSMapTable *images;

+ (instancetype)imageNamed:(NSString *)name {
    @synchronized (NSImage.class) {
        return [images objectForKey:name];
    }
}

- (BOOL)setName:(NSString *)name {
    @synchronized (NSImage.class) {
        if ([name isEqual:_name]) return YES;
        if (name && [images objectForKey:name]) return NO;
        if (!images) images = [NSMapTable strongToWeakObjectsMapTable];
        if (_name) [images removeObjectForKey:_name];
        _name = name.copy;
        if (name) [images setObject:self forKey:name];
        return YES;
    }
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    NSString *name = [coder decodeObjectOfClass:NSString.class forKey:@"NSName"];
    return (name ? [NSImage imageNamed:name] : nil) ?: [self initWithSize:[coder decodeCGSizeForKey:@"NSSize"]];
}

- (void)encodeWithCoder:(NSCoder *)coder {
    if (_name) [coder encodeObject:_name forKey:@"NSName"];
    [coder encodeCGSize:_size forKey:@"NSSize"];
}
@end

SWIPTERM_EXPORT
@interface NSGradient : NSObject
@property(nonatomic, readonly, copy) NSArray *colors;
@property(nonatomic, readonly) NSInteger numberOfColorStops;
@end

@implementation NSGradient
- (instancetype)initWithColors:(NSArray *)colors {
    if (colors.count < 2) [NSException raise:NSInvalidArgumentException format:@"A gradient requires at least two colors"];
    if ((self = [super init])) {
        _colors = colors.copy;
        _numberOfColorStops = colors.count;
    }
    return self;
}

- (void)getColor:(id *)color location:(CGFloat *)location atIndex:(NSInteger)index {
    if (color) *color = _colors[index];
    if (location) *location = index / (CGFloat)(_numberOfColorStops - 1);
}

- (id)copyWithZone:(void *)zone { return self; }
@end
