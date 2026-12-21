#import "darwin_appkit.h"

#if TARGET_OS_IOS
#import <objc/runtime.h>

#define KEY(name) [objc_lookUpClass("NSString") stringWithUTF8String:#name]

@interface NSTableView : NSControl
@property(nonatomic) CGFloat rowHeight;
@property(nonatomic) NSInteger selectionHighlightStyle;
@end

@implementation NSTableView
- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _rowHeight = 17;
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super initWithCoder:coder])) {
        _rowHeight = [coder containsValueForKey:KEY(NSRowHeight)] ? [coder decodeFloatForKey:KEY(NSRowHeight)] : 17;
        _selectionHighlightStyle = [coder decodeIntegerForKey:KEY(NSTableViewSelectionHighlightStyle)];
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [super encodeWithCoder:coder];
    [coder encodeFloat:_rowHeight forKey:KEY(NSRowHeight)];
    [coder encodeInteger:_selectionHighlightStyle forKey:KEY(NSTableViewSelectionHighlightStyle)];
}

- (void)_forgetBeingASourceList {
    _selectionHighlightStyle = 0;
}

- (void)_readPersistentTableColumns {
}

- (void)_writePersistentTableColumns {
}

- (void)viewWillDraw {
}
@end

@interface NSSplitView : NSView
@property(nonatomic, getter=isVertical) BOOL vertical;
@property(nonatomic) NSInteger dividerStyle;
@end

@implementation NSSplitView
- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _dividerStyle = 1;
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super initWithCoder:coder])) {
        _vertical = [coder decodeBoolForKey:KEY(NSIsVertical)];
        _dividerStyle = [coder containsValueForKey:KEY(NSDividerStyle)] ? [coder decodeIntegerForKey:KEY(NSDividerStyle)] : 1;
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [super encodeWithCoder:coder];
    [coder encodeBool:_vertical forKey:KEY(NSIsVertical)];
    [coder encodeInteger:_dividerStyle forKey:KEY(NSDividerStyle)];
}

- (void)_autosaveSubviewLayoutIfNecessary {
}

- (void)drawRect:(CGRect)dirtyRect {
}

- (BOOL)isOpaque {
    return NO;
}
@end

@interface NSRuleEditor : NSControl
@property(nonatomic, weak) id delegate;
@property(nonatomic) NSUInteger nestingMode;
@property(nonatomic, getter=isEditable) BOOL editable;
@end

@implementation NSRuleEditor
- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        _nestingMode = 2;
        _editable = YES;
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super initWithCoder:coder])) {
        _delegate = [coder decodeObjectForKey:KEY(NSRuleEditorDelegate)];
        _nestingMode = [coder containsValueForKey:KEY(NSRuleEditorNestingMode)]
                           ? [coder decodeIntegerForKey:KEY(NSRuleEditorNestingMode)] : 2;
        _editable = ![coder containsValueForKey:KEY(NSRuleEditorEditable)] || [coder decodeBoolForKey:KEY(NSRuleEditorEditable)];
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [super encodeWithCoder:coder];
    [coder encodeConditionalObject:_delegate forKey:KEY(NSRuleEditorDelegate)];
    [coder encodeInteger:_nestingMode forKey:KEY(NSRuleEditorNestingMode)];
    [coder encodeBool:_editable forKey:KEY(NSRuleEditorEditable)];
}
@end

@interface NSPredicateEditor : NSRuleEditor
@end

@implementation NSPredicateEditor
- (BOOL)_forceUseDelegate {
    return NO;
}
@end

#endif
