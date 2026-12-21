#import "darwin_appkit.h"

#include "darwin_internal.h"

#if TARGET_OS_IOS
#import <objc/runtime.h>

#define KEY(name) [objc_lookUpClass("NSString") stringWithUTF8String:#name]

@interface NSApplication : NSResponder
@end

static NSApplication *NSApp;
DARWIN_OVERRIDE("/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit", "_NSApp", .address = &NSApp)

@implementation NSApplication
+ (void)load {
}

+ (instancetype)sharedApplication {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSApp = [self new];
    });
    return NSApp;
}

- (void)orderFrontColorPanel:(id)sender {
}
@end

@interface NSDocumentController : NSObject
@end

@implementation NSDocumentController
+ (instancetype)sharedDocumentController {
    static NSDocumentController *controller;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        controller = [self new];
    });
    return controller;
}
@end

@class NSButtonCell, NSToolbar;

@interface NSWindow : NSResponder <NSCoding>
@property(nonatomic, weak, readonly) NSResponder *firstResponder;
@property(nonatomic, strong) NSButtonCell *defaultButtonCell;
@property(nonatomic, strong) NSToolbar *toolbar;
@property(nonatomic, strong) NSView *contentView;
@property(nonatomic, copy) NSString *identifier;
@property(nonatomic, copy) NSString *title;
@property(nonatomic, copy) NSString *subtitle;
@property(nonatomic) NSUInteger styleMask;
@property(nonatomic) NSUInteger backingType;
@property(nonatomic, readonly) CGRect frame;
@end

@implementation NSWindow
- (instancetype)initWithContentRect:(CGRect)rect styleMask:(NSUInteger)style
                            backing:(NSUInteger)backing defer:(BOOL)defer {
    if ((self = [super init])) {
        _frame = rect;
        _styleMask = style;
        _backingType = backing;
        _firstResponder = self;
    }
    return self;
}

- (instancetype)init {
    return [self initWithContentRect:(CGRect){} styleMask:0 backing:2 defer:YES];
}

- (BOOL)makeFirstResponder:(NSResponder *)responder {
    NSResponder *current = _firstResponder;
    responder = responder ?: self;
    if (current == responder) {
        return YES;
    }
    if (current && ![current resignFirstResponder]) {
        return NO;
    }
    _firstResponder = responder;
    if (![responder becomeFirstResponder]) {
        _firstResponder = self;
        [self becomeFirstResponder];
    }
    return YES;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    [objc_lookUpClass("NSException") raise:KEY(NSInvalidArgumentException)
                                   format:[objc_lookUpClass("NSString") stringWithUTF8String:"%s does not support unarchiving"],
                                          class_getName(self.class)];
    return nil;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [objc_lookUpClass("NSException") raise:KEY(NSInvalidArgumentException)
                                   format:[objc_lookUpClass("NSString") stringWithUTF8String:"%@ does not support archiving"], self];
}
@end

@interface NSWindowTemplate : NSObject <NSCoding>
@property(nonatomic, copy) NSString *className;
@property(nonatomic, copy) NSString *title;
@property(nonatomic, copy) NSString *subtitle;
@property(nonatomic, copy) NSString *userInterfaceItemIdentifier;
@property(nonatomic, copy) NSString *frameAutosaveName;
@property(nonatomic, strong) NSToolbar *toolbar;
@property(nonatomic) NSUInteger styleMask;
@property(nonatomic) NSUInteger backingType;
@property(nonatomic, getter=isRestorable) BOOL restorable;
@end

@implementation NSWindowTemplate {
    CGRect _windowRect;
    CGRect _screenRect;
    uint32_t _flags;
    NSView *_view;
    NSWindow *_window;
}

- (instancetype)init {
    if ((self = [super init])) {
        _backingType = 2;
    }
    return self;
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [self init])) {
        _className = [coder decodeObjectForKey:KEY(NSWindowClass)];
        _title = [coder decodeObjectForKey:KEY(NSWindowTitle)];
        _subtitle = [coder decodeObjectForKey:KEY(NSWindowSubtitle)];
        _userInterfaceItemIdentifier = [coder decodeObjectForKey:KEY(NSUserInterfaceItemIdentifier)];
        _frameAutosaveName = [coder decodeObjectForKey:KEY(NSFrameAutosaveName)];
        _toolbar = [coder decodeObjectForKey:KEY(NSViewClass)];
        _view = [coder decodeObjectForKey:KEY(NSWindowView)];
        _styleMask = [coder decodeIntegerForKey:KEY(NSWindowStyleMask)];
        if ([coder containsValueForKey:KEY(NSWindowBacking)]) {
            _backingType = [coder decodeIntegerForKey:KEY(NSWindowBacking)];
        }
        _restorable = [coder decodeBoolForKey:KEY(NSWindowIsRestorable)];
        _flags = [coder decodeInt32ForKey:KEY(NSWTFlags)];
        _windowRect = [coder decodeCGRectForKey:KEY(NSWindowRect)];
        _screenRect = [coder decodeCGRectForKey:KEY(NSScreenRect)];
    }
    return self;
}

- (void)encodeWithCoder:(NSCoder *)coder {
    [coder encodeObject:_className forKey:KEY(NSWindowClass)];
    [coder encodeObject:_title forKey:KEY(NSWindowTitle)];
    [coder encodeObject:_subtitle forKey:KEY(NSWindowSubtitle)];
    [coder encodeObject:_userInterfaceItemIdentifier forKey:KEY(NSUserInterfaceItemIdentifier)];
    if (_frameAutosaveName) {
        [coder encodeObject:_frameAutosaveName forKey:KEY(NSFrameAutosaveName)];
    }
    [coder encodeObject:_toolbar forKey:KEY(NSViewClass)];
    [coder encodeObject:_view forKey:KEY(NSWindowView)];
    [coder encodeInteger:_styleMask forKey:KEY(NSWindowStyleMask)];
    [coder encodeInteger:_backingType forKey:KEY(NSWindowBacking)];
    [coder encodeBool:_restorable forKey:KEY(NSWindowIsRestorable)];
    [coder encodeInt32:_flags forKey:KEY(NSWTFlags)];
    [coder encodeCGRect:_windowRect forKey:KEY(NSWindowRect)];
    [coder encodeCGRect:_screenRect forKey:KEY(NSScreenRect)];
}

- (Class)windowClassForNibInstantiate {
    Class cls = _className.length ? objc_lookUpClass(_className.UTF8String) : Nil;
    return [cls isSubclassOfClass:NSWindow.class] ? cls : NSWindow.class;
}

- (NSWindow *)nibInstantiate {
    if (!_window) {
        Class cls = [self windowClassForNibInstantiate];
        _window = [[cls alloc] initWithContentRect:_windowRect
                                         styleMask:_styleMask
                                           backing:_backingType
                                             defer:(_flags & 0x20000000) != 0];
        _window.title = _title;
        _window.subtitle = _subtitle;
        _window.identifier = _userInterfaceItemIdentifier;
        _window.contentView = _view;
        _window.toolbar = _toolbar;
    }
    return _window;
}
@end

#endif
