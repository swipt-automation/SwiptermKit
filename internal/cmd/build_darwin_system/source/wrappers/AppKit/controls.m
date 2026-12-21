#import "appkit.h"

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
        if ([coder containsValueForKey:@"NSFrame"]) {
            _frame = [coder decodeCGRectForKey:@"NSFrame"];
        } else {
            _frame.size = [coder decodeCGSizeForKey:@"NSFrameSize"];
        }
        uint32_t flags = [coder decodeInt32ForKey:@"NSvFlags"];
        _otherViewFlags = flags & ~(view_autoresizing_mask | view_autoresizes_subviews | view_hidden);
        _autoresizingMask = flags & view_autoresizing_mask;
        _autoresizesSubviews = (flags & view_autoresizes_subviews) != 0;
        _hidden = (flags & view_hidden) != 0;
        _wantsBestResolutionOpenGLSurface = [coder decodeBoolForKey:@"NSViewWantsBestResolutionOpenGLSurface"];
        _touchBar = [coder decodeObjectForKey:@"NSNibTouchBar"];
        _identifier = [coder decodeObjectForKey:@"NSReuseIdentifierKey"];
        _subviews = [[coder decodeObjectForKey:@"NSSubviews"] copy];
        for (NSView *child in _subviews) {
            child.superview = self;
        }
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    if (_frame.origin.x == 0 && _frame.origin.y == 0) {
        [coder encodeCGSize:_frame.size forKey:@"NSFrameSize"];
    } else {
        [coder encodeCGRect:_frame forKey:@"NSFrame"];
    }
    uint32_t flags = _otherViewFlags | (_autoresizingMask & view_autoresizing_mask) |
                     (_autoresizesSubviews ? view_autoresizes_subviews : 0) | (_hidden ? view_hidden : 0);
    [coder encodeInt32:flags forKey:@"NSvFlags"];
    [coder encodeBool:_wantsBestResolutionOpenGLSurface forKey:@"NSViewWantsBestResolutionOpenGLSurface"];
    [coder encodeObject:_touchBar forKey:@"NSNibTouchBar"];
    [coder encodeObject:_identifier forKey:@"NSReuseIdentifierKey"];
    [coder encodeObject:_subviews forKey:@"NSSubviews"];
    [coder encodeConditionalObject:_superview forKey:@"NSSuperview"];
    [coder encodeConditionalObject:_superview forKey:@"NSNextResponder"];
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
        _target = [coder decodeObjectForKey:@"NSControlTarget"];
        NSString *action = [coder decodeObjectForKey:@"NSControlAction"];
        if (action.length) {
            _action = sel_registerName(action.UTF8String);
        }
        _tag = [coder decodeIntegerForKey:@"NSTag"];
        _enabled = [coder decodeBoolForKey:@"NSEnabled"];
        _sendActionMask = [coder decodeIntegerForKey:@"NSControlSendActionMask"] ?: event_mask_left_mouse_up;
        self.continuous = [coder decodeBoolForKey:@"NSControlContinuous"];
        _refusesFirstResponder = [coder decodeBoolForKey:@"NSControlRefusesFirstResponder"];
        _ignoresMultiClick = [coder decodeBoolForKey:@"NSIgnoreMultiClick"];
        _allowsExpansionToolTips = [coder decodeBoolForKey:@"NSControlAllowsExpansionToolTips"];
        _usesSingleLineMode = [coder decodeBoolForKey:@"NSControlUsesSingleLineMode"];
        _allowsLogicalLayoutDirection = [coder decodeBoolForKey:@"NSAllowsLogicalLayoutDirection"];
        _controlSize = [coder decodeIntegerForKey:@"NSControlSize"];
        _lineBreakMode = [coder decodeIntegerForKey:@"NSControlLineBreakMode"];
        _alignment = [coder decodeIntegerForKey:@"NSControlTextAlignment"];
        _baseWritingDirection = [coder decodeIntegerForKey:@"NSControlWritingDirection"];
        _objectValue = [coder decodeObjectForKey:@"NSControlContents"];
        _formatter = [coder decodeObjectForKey:@"NSControlFormatter"];
        _font = [coder decodeObjectForKey:@"NSControlFont"];
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [super encodeWithCoder:coder];
    [coder encodeConditionalObject:_target forKey:@"NSControlTarget"];
    if (_action) {
        NSString *action = [NSString stringWithUTF8String:sel_getName(_action)];
        [coder encodeObject:action forKey:@"NSControlAction"];
    }
    [coder encodeInteger:_tag forKey:@"NSTag"];
    [coder encodeBool:_enabled forKey:@"NSEnabled"];
    [coder encodeInteger:_sendActionMask forKey:@"NSControlSendActionMask"];
    [coder encodeBool:self.continuous forKey:@"NSControlContinuous"];
    [coder encodeBool:_refusesFirstResponder forKey:@"NSControlRefusesFirstResponder"];
    [coder encodeBool:_ignoresMultiClick forKey:@"NSIgnoreMultiClick"];
    [coder encodeBool:_allowsExpansionToolTips forKey:@"NSControlAllowsExpansionToolTips"];
    [coder encodeBool:_usesSingleLineMode forKey:@"NSControlUsesSingleLineMode"];
    [coder encodeBool:_allowsLogicalLayoutDirection forKey:@"NSAllowsLogicalLayoutDirection"];
    [coder encodeInteger:_controlSize forKey:@"NSControlSize"];
    [coder encodeInteger:_lineBreakMode forKey:@"NSControlLineBreakMode"];
    [coder encodeInteger:_alignment forKey:@"NSControlTextAlignment"];
    [coder encodeInteger:_baseWritingDirection forKey:@"NSControlWritingDirection"];
    [coder encodeObject:_objectValue forKey:@"NSControlContents"];
    [coder encodeObject:_formatter forKey:@"NSControlFormatter"];
    [coder encodeObject:_font forKey:@"NSControlFont"];
}
@end

SWIPTERM_EXPORT
@interface NSColorWell : NSControl
@end

@implementation NSColorWell
static NSHashTable *active_wells;

- (BOOL)isActive {
    return [active_wells containsObject:self];
}

- (void)activate:(BOOL)exclusive {
    if (!active_wells) {
        active_wells = [NSHashTable weakObjectsHashTable];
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
    if ([value isKindOfClass:NSAttributedString.class]) {
        return [value string];
    }
    return [value description] ?: [NSString string];
}

- (void)setStringValue:(NSString *)string {
    self.objectValue = string;
}

- (NSAttributedString *)attributedStringValue {
    id value = self.objectValue;
    Class attributedString = NSAttributedString.class;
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
