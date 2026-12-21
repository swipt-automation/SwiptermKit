#import "darwin_appkit.h"

#if TARGET_OS_IOS
#import <objc/runtime.h>

#define KEY(name) [objc_lookUpClass("NSString") stringWithUTF8String:#name]

enum : uint32_t {
    view_autoresizing_mask = 0x3f,
    view_autoresizes_subviews = 0x100,
    view_hidden = 0x80000000,
};

@implementation NSView {
    uint32_t _otherViewFlags;
}

- (instancetype)init {
    return [self initWithFrame:(CGRect){}];
}

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super init])) {
        _frame = frame;
        _autoresizesSubviews = YES;
        _wantsBestResolutionOpenGLSurface = YES;
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super init])) {
        if ([coder containsValueForKey:KEY(NSFrame)]) {
            _frame = [coder decodeCGRectForKey:KEY(NSFrame)];
        } else {
            _frame.size = [coder decodeCGSizeForKey:KEY(NSFrameSize)];
        }
        uint32_t flags = [coder decodeInt32ForKey:KEY(NSvFlags)];
        _otherViewFlags = flags & ~(view_autoresizing_mask | view_autoresizes_subviews | view_hidden);
        _autoresizingMask = flags & view_autoresizing_mask;
        _autoresizesSubviews = (flags & view_autoresizes_subviews) != 0;
        _hidden = (flags & view_hidden) != 0;
        _wantsBestResolutionOpenGLSurface = [coder decodeBoolForKey:KEY(NSViewWantsBestResolutionOpenGLSurface)];
        _touchBar = [coder decodeObjectForKey:KEY(NSNibTouchBar)];
        _identifier = [coder decodeObjectForKey:KEY(NSReuseIdentifierKey)];
        _subviews = [[coder decodeObjectForKey:KEY(NSSubviews)] copy];
        for (NSView *child in _subviews) {
            child.superview = self;
        }
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    if (_frame.origin.x == 0 && _frame.origin.y == 0) {
        [coder encodeCGSize:_frame.size forKey:KEY(NSFrameSize)];
    } else {
        [coder encodeCGRect:_frame forKey:KEY(NSFrame)];
    }
    uint32_t flags = _otherViewFlags | (_autoresizingMask & view_autoresizing_mask) |
                     (_autoresizesSubviews ? view_autoresizes_subviews : 0) | (_hidden ? view_hidden : 0);
    [coder encodeInt32:flags forKey:KEY(NSvFlags)];
    [coder encodeBool:_wantsBestResolutionOpenGLSurface forKey:KEY(NSViewWantsBestResolutionOpenGLSurface)];
    [coder encodeObject:_touchBar forKey:KEY(NSNibTouchBar)];
    [coder encodeObject:_identifier forKey:KEY(NSReuseIdentifierKey)];
    [coder encodeObject:_subviews forKey:KEY(NSSubviews)];
    [coder encodeConditionalObject:_superview forKey:KEY(NSSuperview)];
    [coder encodeConditionalObject:_superview forKey:KEY(NSNextResponder)];
}
@end

@interface IKImageBrowserView : NSView
@property(nonatomic, weak) id delegate;
@property(nonatomic, weak) id dataSource;
@property(nonatomic, weak) id draggingDestinationDelegate;
@end

@implementation IKImageBrowserView
@end

@interface IKImageView : NSView
@property(nonatomic, copy) NSString *currentToolMode;
@end

@implementation IKImageView
- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _currentToolMode = KEY(IKToolModeNone);
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super initWithCoder:coder])) {
        _currentToolMode = [coder decodeObjectForKey:KEY(currentToolMode)];
        [self _didInitWithCoder];
    }
    return self;
}

- (void)_didInitWithCoder {
    if (!_currentToolMode) {
        _currentToolMode = KEY(IKToolModeNone);
    }
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [super encodeWithCoder:coder];
    [coder encodeObject:_currentToolMode forKey:KEY(currentToolMode)];
}
@end

@interface IKScannerDeviceView : NSView
@property(nonatomic) NSInteger mode;
@end

@implementation IKScannerDeviceView
- (void)commonInit {
    _mode = -1;
}

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        [self commonInit];
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super initWithCoder:coder])) {
        [self commonInit];
    }
    return self;
}
@end

enum : NSUInteger {
    event_mask_left_mouse_up = 1 << 2,
    event_mask_periodic = 1 << 16,
};

@implementation NSControl {
    NSUInteger _sendActionMask;
    BOOL _allowsLogicalLayoutDirection;
}

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _enabled = YES;
        _sendActionMask = event_mask_left_mouse_up;
    }
    return self;
}

- (NSInteger)sendActionOn:(NSUInteger)mask {
    NSUInteger previous = _sendActionMask;
    _sendActionMask = mask;
    return previous;
}

- (BOOL)isContinuous {
    return (_sendActionMask & event_mask_periodic) != 0;
}

- (void)setContinuous:(BOOL)continuous {
    if (continuous) {
        _sendActionMask |= event_mask_periodic;
    } else {
        _sendActionMask &= ~event_mask_periodic;
    }
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super initWithCoder:coder])) {
        _target = [coder decodeObjectForKey:KEY(NSControlTarget)];
        NSString *action = [coder decodeObjectForKey:KEY(NSControlAction)];
        if (action.length) {
            _action = sel_registerName(action.UTF8String);
        }
        _tag = [coder decodeIntegerForKey:KEY(NSTag)];
        _enabled = [coder decodeBoolForKey:KEY(NSEnabled)];
        _sendActionMask = [coder decodeIntegerForKey:KEY(NSControlSendActionMask)] ?: event_mask_left_mouse_up;
        self.continuous = [coder decodeBoolForKey:KEY(NSControlContinuous)];
        _refusesFirstResponder = [coder decodeBoolForKey:KEY(NSControlRefusesFirstResponder)];
        _ignoresMultiClick = [coder decodeBoolForKey:KEY(NSIgnoreMultiClick)];
        _allowsExpansionToolTips = [coder decodeBoolForKey:KEY(NSControlAllowsExpansionToolTips)];
        _usesSingleLineMode = [coder decodeBoolForKey:KEY(NSControlUsesSingleLineMode)];
        _allowsLogicalLayoutDirection = [coder decodeBoolForKey:KEY(NSAllowsLogicalLayoutDirection)];
        _controlSize = [coder decodeIntegerForKey:KEY(NSControlSize)];
        _lineBreakMode = [coder decodeIntegerForKey:KEY(NSControlLineBreakMode)];
        _alignment = [coder decodeIntegerForKey:KEY(NSControlTextAlignment)];
        _baseWritingDirection = [coder decodeIntegerForKey:KEY(NSControlWritingDirection)];
        _objectValue = [coder decodeObjectForKey:KEY(NSControlContents)];
        _formatter = [coder decodeObjectForKey:KEY(NSControlFormatter)];
        _font = [coder decodeObjectForKey:KEY(NSControlFont)];
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [super encodeWithCoder:coder];
    [coder encodeConditionalObject:_target forKey:KEY(NSControlTarget)];
    if (_action) {
        NSString *action = [objc_lookUpClass("NSString") stringWithUTF8String:sel_getName(_action)];
        [coder encodeObject:action forKey:KEY(NSControlAction)];
    }
    [coder encodeInteger:_tag forKey:KEY(NSTag)];
    [coder encodeBool:_enabled forKey:KEY(NSEnabled)];
    [coder encodeInteger:_sendActionMask forKey:KEY(NSControlSendActionMask)];
    [coder encodeBool:self.continuous forKey:KEY(NSControlContinuous)];
    [coder encodeBool:_refusesFirstResponder forKey:KEY(NSControlRefusesFirstResponder)];
    [coder encodeBool:_ignoresMultiClick forKey:KEY(NSIgnoreMultiClick)];
    [coder encodeBool:_allowsExpansionToolTips forKey:KEY(NSControlAllowsExpansionToolTips)];
    [coder encodeBool:_usesSingleLineMode forKey:KEY(NSControlUsesSingleLineMode)];
    [coder encodeBool:_allowsLogicalLayoutDirection forKey:KEY(NSAllowsLogicalLayoutDirection)];
    [coder encodeInteger:_controlSize forKey:KEY(NSControlSize)];
    [coder encodeInteger:_lineBreakMode forKey:KEY(NSControlLineBreakMode)];
    [coder encodeInteger:_alignment forKey:KEY(NSControlTextAlignment)];
    [coder encodeInteger:_baseWritingDirection forKey:KEY(NSControlWritingDirection)];
    [coder encodeObject:_objectValue forKey:KEY(NSControlContents)];
    [coder encodeObject:_formatter forKey:KEY(NSControlFormatter)];
    [coder encodeObject:_font forKey:KEY(NSControlFont)];
}
@end

@interface NSColorWell : NSControl
@end

@implementation NSColorWell
static NSHashTable *active_wells;

- (BOOL)isActive {
    return [active_wells containsObject:self];
}

- (void)activate:(BOOL)exclusive {
    if (!active_wells) {
        active_wells = [objc_lookUpClass("NSHashTable") weakObjectsHashTable];
    }
    if (exclusive) {
        for (NSColorWell *well in active_wells.allObjects) {
            if (well != self) {
                [well deactivate];
            }
        }
    }
    [active_wells addObject:self];
}

- (void)deactivate {
    [active_wells removeObject:self];
}
@end

@protocol SwiptermTextEditor <NSObject>
@property(nonatomic, readonly) NSString *string;
@property(nonatomic, readonly) NSAttributedString *attributedString;
@end

@implementation NSCell
- (NSString *)stringValue {
    id value = self.objectValue;
    if ([value isKindOfClass:objc_lookUpClass("NSAttributedString")]) {
        return [value string];
    }
    return [value description] ?: [objc_lookUpClass("NSString") string];
}

- (void)setStringValue:(NSString *)string {
    self.objectValue = string;
}

- (NSAttributedString *)attributedStringValue {
    id value = self.objectValue;
    Class attributedString = objc_lookUpClass("NSAttributedString");
    if ([value isKindOfClass:attributedString]) {
        return value;
    }
    return [[attributedString alloc] initWithString:self.stringValue];
}

- (void)setAttributedStringValue:(NSAttributedString *)string {
    self.objectValue = string;
}

- (void)_validateEditing:(id<SwiptermTextEditor>)editor {
    if (self.allowsEditingTextAttributes && [editor isKindOfClass:objc_lookUpClass("NSTextView")]) {
        [self setAttributedStringValue:[editor attributedString]];
    } else {
        [self setStringValue:[editor string]];
    }
}
@end
#endif
