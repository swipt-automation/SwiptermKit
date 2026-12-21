#import "darwin_appkit.h"

#if TARGET_OS_IOS
#import <objc/runtime.h>

#define KEY(name) [objc_lookUpClass("NSString") stringWithUTF8String:#name]

@interface NSToolbar : NSObject <NSCoding>
@property(nonatomic, readonly, copy) NSString *identifier;
@property(nonatomic, weak) id delegate;
@property(nonatomic, copy) NSString *centeredItemIdentifier;
@property(nonatomic) NSUInteger displayMode;
@property(nonatomic) NSUInteger sizeMode;
@property(nonatomic) BOOL allowsUserCustomization;
@property(nonatomic) BOOL autosavesConfiguration;
@end

@implementation NSToolbar {
    BOOL _prefersToBeShown;
}

+ (BOOL)_shouldIgnoreItemIdentifier:(NSString *)identifier {
    return [identifier isEqualToString:KEY(NSToolbarCustomizeToolbarItem)] ||
           [identifier isEqualToString:KEY(NSToolbarSeparatorItem)];
}

- (instancetype)initWithIdentifier:(NSString *)identifier {
    if ((self = [super init])) {
        _identifier = [identifier copy];
        _displayMode = 1;
        _sizeMode = 1;
        _prefersToBeShown = YES;
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [self initWithIdentifier:[coder decodeObjectForKey:KEY(NSToolbarIdentifier)]])) {
        _delegate = [coder decodeObjectForKey:KEY(NSToolbarDelegate)];
        _centeredItemIdentifier = [[coder decodeObjectForKey:KEY(NSToolbarCenteredItemIdentifier)] copy];
        _displayMode = [coder decodeIntegerForKey:KEY(NSToolbarDisplayMode)];
        _sizeMode = [coder decodeIntegerForKey:KEY(NSToolbarSizeMode)];
        _allowsUserCustomization = [coder decodeBoolForKey:KEY(NSToolbarAllowsUserCustomization)];
        _autosavesConfiguration = [coder decodeBoolForKey:KEY(NSToolbarAutosavesConfiguration)];
        _prefersToBeShown = [coder decodeBoolForKey:KEY(NSToolbarPrefersToBeShown)];
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [coder encodeObject:_identifier forKey:KEY(NSToolbarIdentifier)];
    [coder encodeConditionalObject:_delegate forKey:KEY(NSToolbarDelegate)];
    [coder encodeObject:_centeredItemIdentifier forKey:KEY(NSToolbarCenteredItemIdentifier)];
    [coder encodeInteger:_displayMode forKey:KEY(NSToolbarDisplayMode)];
    [coder encodeInteger:_sizeMode forKey:KEY(NSToolbarSizeMode)];
    [coder encodeBool:_allowsUserCustomization forKey:KEY(NSToolbarAllowsUserCustomization)];
    [coder encodeBool:_autosavesConfiguration forKey:KEY(NSToolbarAutosavesConfiguration)];
    [coder encodeBool:_prefersToBeShown forKey:KEY(NSToolbarPrefersToBeShown)];
}
@end

@interface NSToolbarItem : NSObject <NSCoding>
@property(nonatomic, readonly, copy) NSString *itemIdentifier;
@property(nonatomic, copy) NSString *label;
@property(nonatomic, copy) NSString *paletteLabel;
@property(nonatomic, copy) NSString *title;
@property(nonatomic, copy) NSString *toolTip;
@property(nonatomic, strong) id image;
@property(nonatomic, strong) id view;
@property(nonatomic, weak) id target;
@property(nonatomic) SEL action;
@property(nonatomic) NSInteger tag;
@property(nonatomic, getter=isEnabled) BOOL enabled;
@property(nonatomic) BOOL autovalidates;
@property(nonatomic, getter=isBordered) BOOL bordered;
@property(nonatomic, getter=isNavigational) BOOL navigational;
@property(nonatomic) NSInteger style;
@property(nonatomic) NSInteger visibilityPriority;
@property(nonatomic) CGSize minSize;
@property(nonatomic) CGSize maxSize;
@end

@implementation NSToolbarItem {
    BOOL _userRemovable;
    BOOL _ignoreMinMaxSizes;
}

- (instancetype)initWithItemIdentifier:(NSString *)identifier {
    if ((self = [super init])) {
        _itemIdentifier = [identifier copy];
        _label = _paletteLabel = _title = KEY();
        _tag = -1;
        _enabled = YES;
        _autovalidates = YES;
        _userRemovable = YES;
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [self initWithItemIdentifier:[coder decodeObjectForKey:KEY(NSToolbarItemIdentifier)]])) {
        _label = [[coder decodeObjectForKey:KEY(NSToolbarItemLabel)] copy];
        _paletteLabel = [[coder decodeObjectForKey:KEY(NSToolbarItemPaletteLabel)] copy];
        _title = [[coder decodeObjectForKey:KEY(NSToolbarItemTitle)] copy];
        _toolTip = [[coder decodeObjectForKey:KEY(NSToolbarItemToolTip)] copy];
        _image = [coder decodeObjectForKey:KEY(NSToolbarItemImage)];
        _view = [coder decodeObjectForKey:KEY(NSToolbarItemView)];
        _target = [coder decodeObjectForKey:KEY(NSToolbarItemTarget)];
        NSString *action = [coder decodeObjectForKey:KEY(NSToolbarItemAction)];
        if (action.length) {
            _action = sel_registerName(action.UTF8String);
        }
        _tag = [coder decodeIntegerForKey:KEY(NSToolbarItemTag)];
        _enabled = [coder decodeBoolForKey:KEY(NSToolbarItemEnabled)];
        _autovalidates = [coder decodeBoolForKey:KEY(NSToolbarItemAutovalidates)];
        _bordered = [coder decodeBoolForKey:KEY(NSToolbarItemBordered)];
        _navigational = [coder decodeBoolForKey:KEY(NSToolbarItemNavigational)];
        _style = [coder decodeIntegerForKey:KEY(NSToolbarItemStyle)];
        _visibilityPriority = [coder decodeIntegerForKey:KEY(NSToolbarItemVisibilityPriority)];
        _minSize = [coder decodeCGSizeForKey:KEY(NSToolbarItemMinSize)];
        _maxSize = [coder decodeCGSizeForKey:KEY(NSToolbarItemMaxSize)];
        _ignoreMinMaxSizes = [coder decodeBoolForKey:KEY(NSToolbarItemIgnoreMinMaxSizes)];
        if ([coder containsValueForKey:KEY(NSToolbarIsUserRemovable)]) {
            _userRemovable = [coder decodeBoolForKey:KEY(NSToolbarIsUserRemovable)];
        }
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [coder encodeObject:_itemIdentifier forKey:KEY(NSToolbarItemIdentifier)];
    [coder encodeObject:_label forKey:KEY(NSToolbarItemLabel)];
    [coder encodeObject:_paletteLabel forKey:KEY(NSToolbarItemPaletteLabel)];
    [coder encodeObject:_title forKey:KEY(NSToolbarItemTitle)];
    [coder encodeObject:_toolTip forKey:KEY(NSToolbarItemToolTip)];
    [coder encodeObject:_image forKey:KEY(NSToolbarItemImage)];
    [coder encodeObject:_view forKey:KEY(NSToolbarItemView)];
    [coder encodeConditionalObject:_target forKey:KEY(NSToolbarItemTarget)];
    NSString *action = _action ? [objc_lookUpClass("NSString") stringWithUTF8String:sel_getName(_action)] : nil;
    [coder encodeObject:action forKey:KEY(NSToolbarItemAction)];
    [coder encodeInteger:_tag forKey:KEY(NSToolbarItemTag)];
    [coder encodeBool:_enabled forKey:KEY(NSToolbarItemEnabled)];
    [coder encodeBool:_autovalidates forKey:KEY(NSToolbarItemAutovalidates)];
    [coder encodeBool:_bordered forKey:KEY(NSToolbarItemBordered)];
    [coder encodeBool:_navigational forKey:KEY(NSToolbarItemNavigational)];
    [coder encodeInteger:_style forKey:KEY(NSToolbarItemStyle)];
    [coder encodeInteger:_visibilityPriority forKey:KEY(NSToolbarItemVisibilityPriority)];
    [coder encodeCGSize:_minSize forKey:KEY(NSToolbarItemMinSize)];
    [coder encodeCGSize:_maxSize forKey:KEY(NSToolbarItemMaxSize)];
    [coder encodeBool:_ignoreMinMaxSizes forKey:KEY(NSToolbarItemIgnoreMinMaxSizes)];
    [coder encodeBool:_userRemovable forKey:KEY(NSToolbarIsUserRemovable)];
}
@end

#endif
