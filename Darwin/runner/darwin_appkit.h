#pragma once

#include <TargetConditionals.h>
#include <objc/objc.h>
#include <stdbool.h>
#include <stdint.h>

#if TARGET_OS_IOS

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <UIKit/UIGeometry.h>

@interface NSResponder : NSObject
- (BOOL)acceptsFirstResponder;
- (BOOL)becomeFirstResponder;
- (BOOL)resignFirstResponder;
@end

@interface NSViewController : NSResponder
@end

@interface NSView : NSResponder <NSCoding>
- (instancetype)initWithFrame:(CGRect)frame;
@property(nonatomic) CGRect frame;
@property(nonatomic, copy) NSString *identifier;
@property(nonatomic, getter=isHidden) BOOL hidden;
@property(nonatomic) BOOL autoresizesSubviews;
@property(nonatomic) NSUInteger autoresizingMask;
@property(nonatomic) BOOL wantsBestResolutionOpenGLSurface;
@property(nonatomic, strong) id touchBar;
@property(nonatomic, weak) NSView *superview;
@property(nonatomic, copy) NSArray<NSView *> *subviews;
@end

@interface NSControl : NSView
@property(nonatomic, weak) id target;
@property(nonatomic) SEL action;
@property(nonatomic) NSInteger tag;
@property(nonatomic, getter=isEnabled) BOOL enabled;
@property(nonatomic, getter=isContinuous) BOOL continuous;
@property(nonatomic) BOOL refusesFirstResponder;
@property(nonatomic) BOOL ignoresMultiClick;
@property(nonatomic) BOOL allowsExpansionToolTips;
@property(nonatomic) BOOL usesSingleLineMode;
@property(nonatomic) NSUInteger controlSize;
@property(nonatomic) NSUInteger lineBreakMode;
@property(nonatomic) NSInteger alignment;
@property(nonatomic) NSInteger baseWritingDirection;
@property(nonatomic, copy) id objectValue;
@property(nonatomic, strong) NSFormatter *formatter;
@property(nonatomic, strong) id font;
- (NSInteger)sendActionOn:(NSUInteger)mask;
@end

@interface NSCell : NSObject
@property(nonatomic) BOOL allowsEditingTextAttributes;
@property(nonatomic, copy) id objectValue;
@property(nonatomic, copy) NSString *stringValue;
@property(nonatomic, copy) NSAttributedString *attributedStringValue;
@end
#endif

bool darwin_appkit_resolve(const char *library, const char *symbol, uintptr_t *address);
Class darwin_appkit_class(const char *library, const char *name);
void darwin_appkit_color_init(void);

#endif
