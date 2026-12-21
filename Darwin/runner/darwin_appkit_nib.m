#import "darwin_appkit.h"

#if TARGET_OS_IOS
#import <objc/runtime.h>

#define KEY(name) [objc_lookUpClass("NSString") stringWithUTF8String:#name]

@interface NSClassSwapper : NSObject <NSCoding>
@property(nonatomic, copy) NSString *className;
@property(nonatomic, strong) id template;
@end

@implementation NSClassSwapper
- (instancetype)initWithCoder:(NSCoder *)coder {
    NSString *name = [coder decodeObjectForKey:KEY(NSClassName)];
    Class cls = name.length ? objc_lookUpClass(name.UTF8String) : Nil;
    if (!cls) {
        NSString *original = [coder decodeObjectForKey:KEY(NSOriginalClassName)];
        cls = original.length ? objc_lookUpClass(original.UTF8String) : Nil;
    }
    if (!cls || [cls isSubclassOfClass:NSClassSwapper.class]) {
        return nil;
    }
    return [coder decodeBoolForKey:KEY(NSInitializeWithInit)] ? [cls new] : [[cls alloc] initWithCoder:coder];
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [coder encodeObject:_className forKey:KEY(NSClassName)];
    NSString *original = _template ? [objc_lookUpClass("NSString") stringWithUTF8String:class_getName([_template class])] : nil;
    [coder encodeObject:original forKey:KEY(NSOriginalClassName)];
    [_template encodeWithCoder:coder];
}
@end

@interface NSCustomResource : NSObject <NSCoding>
@property(nonatomic, copy) NSString *className;
@property(nonatomic, copy) NSString *resourceName;
@property(nonatomic, copy) NSString *resourceCatalogName;
@property(nonatomic, strong) NSNumber *imageIsTemplate;
@property(nonatomic, strong) id imageSymbolConfiguration;
@property(nonatomic, strong) NSNumber *variableValue;
@end

@implementation NSCustomResource
- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super init])) {
        _className = [coder decodeObjectForKey:KEY(NSClassName)];
        _resourceName = [coder decodeObjectForKey:KEY(NSResourceName)];
        _resourceCatalogName = [coder decodeObjectForKey:KEY(NSCatalogName)];
        _imageIsTemplate = [coder decodeObjectForKey:KEY(NSImageIsTemplate)];
        _imageSymbolConfiguration = [coder decodeObjectForKey:KEY(NSImageSymbolConfiguration)];
        if ([coder containsValueForKey:KEY(NSImageVariableValue)]) {
            _variableValue = [objc_lookUpClass("NSNumber") numberWithDouble:[coder decodeDoubleForKey:KEY(NSImageVariableValue)]];
        }
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [coder encodeObject:_className forKey:KEY(NSClassName)];
    [coder encodeObject:_resourceName forKey:KEY(NSResourceName)];
    if (_resourceCatalogName) {
        [coder encodeObject:_resourceCatalogName forKey:KEY(NSCatalogName)];
    }
    if (_imageIsTemplate) {
        [coder encodeObject:_imageIsTemplate forKey:KEY(NSImageIsTemplate)];
    }
    if (_imageSymbolConfiguration) {
        [coder encodeObject:_imageSymbolConfiguration forKey:KEY(NSImageSymbolConfiguration)];
    }
    if (_variableValue) {
        [coder encodeDouble:_variableValue.doubleValue forKey:KEY(NSImageVariableValue)];
    }
}
@end

@interface NSMenuItem : NSObject <NSCoding>
@property(nonatomic, copy) NSString *title;
@property(nonatomic, copy) NSString *identifier;
@property(nonatomic, copy) NSString *keyEquivalent;
@property(nonatomic) NSUInteger keyEquivalentModifierMask;
@property(nonatomic, weak) id target;
@property(nonatomic) SEL action;
@property(nonatomic) NSInteger tag;
@property(nonatomic) NSInteger state;
@property(nonatomic, getter=isEnabled) BOOL enabled;
@property(nonatomic, getter=isHidden) BOOL hidden;
@property(nonatomic, strong) id image;
@property(nonatomic, strong) id representedObject;
@property(nonatomic, strong) id submenu;
@end

@implementation NSMenuItem
- (instancetype)initWithTitle:(NSString *)title action:(SEL)action keyEquivalent:(NSString *)key {
    if ((self = [super init])) {
        _title = [title copy];
        _action = action;
        _keyEquivalent = [key copy];
        _enabled = YES;
        _keyEquivalentModifierMask = 1 << 20;
    }
    return self;
}

- (instancetype)init {
    return [self initWithTitle:KEY() action:NULL keyEquivalent:KEY()];
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    NSString *action = [coder decodeObjectForKey:KEY(NSAction)];
    if ((self = [self initWithTitle:[coder decodeObjectForKey:KEY(NSTitle)]
                            action:action ? sel_registerName(action.UTF8String) : NULL
                     keyEquivalent:[coder decodeObjectForKey:KEY(NSKeyEquiv)]])) {
        _identifier = [coder decodeObjectForKey:KEY(NSMenuItemIdentifier)];
        _keyEquivalentModifierMask = [coder decodeIntegerForKey:KEY(NSKeyEquivModMask)];
        _target = [coder decodeObjectForKey:KEY(NSTarget)];
        _tag = [coder decodeIntegerForKey:KEY(NSTag)];
        _state = [coder decodeIntegerForKey:KEY(NSState)];
        _enabled = ![coder decodeBoolForKey:KEY(NSIsDisabled)];
        _hidden = [coder decodeBoolForKey:KEY(NSIsHidden)];
        _image = [coder decodeObjectForKey:KEY(NSImage)];
        _representedObject = [coder decodeObjectForKey:KEY(NSRepObject)];
        _submenu = [coder decodeObjectForKey:KEY(NSSubmenu)];
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [coder encodeObject:_title forKey:KEY(NSTitle)];
    [coder encodeObject:_identifier forKey:KEY(NSMenuItemIdentifier)];
    [coder encodeObject:_keyEquivalent forKey:KEY(NSKeyEquiv)];
    [coder encodeInteger:_keyEquivalentModifierMask forKey:KEY(NSKeyEquivModMask)];
    [coder encodeConditionalObject:_target forKey:KEY(NSTarget)];
    if (_action) {
        [coder encodeObject:[objc_lookUpClass("NSString") stringWithUTF8String:sel_getName(_action)] forKey:KEY(NSAction)];
    }
    [coder encodeInteger:_tag forKey:KEY(NSTag)];
    [coder encodeInteger:_state forKey:KEY(NSState)];
    [coder encodeBool:!_enabled forKey:KEY(NSIsDisabled)];
    [coder encodeBool:_hidden forKey:KEY(NSIsHidden)];
    [coder encodeObject:_image forKey:KEY(NSImage)];
    [coder encodeObject:_representedObject forKey:KEY(NSRepObject)];
    [coder encodeObject:_submenu forKey:KEY(NSSubmenu)];
}
@end

@interface NSIBObjectData : NSObject <NSCoding>
@property(nonatomic, strong) id rootObject;
@property(nonatomic, copy) NSString *targetFramework;
@property(nonatomic, copy) NSSet *visibleWindows;
@property(nonatomic, copy) NSArray *connections;
@property(nonatomic) NSInteger nextObjectID;
@end

@implementation NSIBObjectData {
    NSMutableDictionary *_tables;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super init])) {
        _rootObject = [coder decodeObjectForKey:KEY(NSRoot)];
        _targetFramework = [coder decodeObjectForKey:KEY(NSFramework)];
        _visibleWindows = [coder decodeObjectForKey:KEY(NSVisibleWindows)];
        _connections = [coder decodeObjectForKey:KEY(NSConnections)];
        _nextObjectID = [coder decodeInt64ForKey:KEY(NSNextOid)];
        _tables = [objc_lookUpClass("NSMutableDictionary") dictionary];
        const char *keys[] = {
            "NSFontManager", "NSObjectsKeys", "NSObjectsValues", "NSNamesKeys", "NSNamesValues",
            "NSClassesKeys", "NSClassesValues", "NSOidsKeys", "NSOidsValues", "NSAccessibilityConnectors",
            "NSAccessibilityOidsKeys", "NSAccessibilityOidsValues",
        };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            NSString *key = [objc_lookUpClass("NSString") stringWithUTF8String:keys[i]];
            _tables[key] = [coder decodeObjectForKey:key];
        }
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [coder encodeObject:_rootObject forKey:KEY(NSRoot)];
    [coder encodeObject:_targetFramework forKey:KEY(NSFramework)];
    [coder encodeObject:_visibleWindows forKey:KEY(NSVisibleWindows)];
    [coder encodeObject:_connections forKey:KEY(NSConnections)];
    [coder encodeInt64:_nextObjectID forKey:KEY(NSNextOid)];
    for (NSString *key in _tables) {
        [coder encodeObject:_tables[key] forKey:key];
    }
}
@end
#endif
