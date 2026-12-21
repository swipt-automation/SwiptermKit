#include "darwin_internal.h"

#if TARGET_OS_IOS
#import <Foundation/Foundation.h>
#import <UIKit/UIColor.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <xlocale.h>
#include <stdlib.h>
#include <string.h>

static BOOL supports_coding(Class, SEL) {
    return YES;
}

static Class class_for_coder(id, SEL) {
    return objc_lookUpClass("UIColor");
}

static id calibrated_rgb(Class, SEL, CGFloat red, CGFloat green, CGFloat blue, CGFloat alpha) {
    return [objc_lookUpClass("UIColor") colorWithRed:red green:green blue:blue alpha:alpha];
}

static id calibrated_white(Class, SEL, CGFloat white, CGFloat alpha) {
    return [objc_lookUpClass("UIColor") colorWithWhite:white alpha:alpha];
}

static id decode_color(id __attribute__((ns_consumed)), SEL, NSCoder *coder) NS_RETURNS_RETAINED {
    Class color = objc_lookUpClass("UIColor");
    Class string = objc_lookUpClass("NSString");
    int space = [coder decodeIntForKey:[string stringWithUTF8String:"NSColorSpace"]];
    BOOL rgb = space == 1 || space == 2;
    if (!rgb && space != 3 && space != 4) return [color blackColor];
    if (rgb && !coder.allowsKeyedCoding) {
        float r, g, b, a;
        [coder decodeValuesOfObjCTypes:"ffff", &r, &g, &b, &a];
        return [color colorWithRed:r green:g blue:b alpha:a];
    }
    NSUInteger length = 0;
    const uint8_t *bytes = [coder decodeBytesForKey:[string stringWithUTF8String:rgb ? "NSRGB" : "NSWhite"]
                                    returnedLength:&length];
    char *text = bytes ? strndup((const char *)bytes, length) : nullptr;
    CGFloat r = 0, g = 0, b = 0, a = 1;
    if (text) {
        if (rgb) sscanf_l(text, nullptr, "%lf %lf %lf %lf", &r, &g, &b, &a);
        else sscanf_l(text, nullptr, "%lf %lf", &r, &a);
        free(text);
    }
    return rgb ? [color colorWithRed:r green:g blue:b alpha:a] : [color colorWithWhite:r alpha:a];
}

static Class host_color(void) {
    const char *name = "NSColor";
    Class cls = objc_lookUpClass(name);
    if (cls) return cls;
    cls = objc_allocateClassPair(objc_lookUpClass("UIColor"), name, 0);
    Class meta = object_getClass(cls);
    class_addMethod(meta, @selector(supportsSecureCoding), (IMP)supports_coding, "B@:");
    class_addMethod(meta, sel_registerName("colorWithCalibratedRed:green:blue:alpha:"), (IMP)calibrated_rgb, "@@:dddd");
    class_addMethod(meta, sel_registerName("colorWithCalibratedWhite:alpha:"), (IMP)calibrated_white, "@@:dd");
    class_addMethod(cls, @selector(classForCoder), (IMP)class_for_coder, "#@:");
    class_addMethod(cls, @selector(initWithCoder:), (IMP)decode_color, "@@:@");
    objc_registerClassPair(cls);
    return cls;
}

static const void *color_class(void) {
    static dispatch_once_t once;
    static Class color;
    dispatch_once(&once, ^{
        color = host_color();
    });
    return (__bridge const void *)color;
}

static const void *color_metaclass(void) {
    return (__bridge const void *)object_getClass((__bridge Class)color_class());
}

#define UIKIT "/System/Library/Frameworks/UIKit.framework/UIKit"
DARWIN_OVERRIDE(UIKIT, "_OBJC_CLASS_$_NSColor", .resolve = color_class)
DARWIN_OVERRIDE(UIKIT, "_OBJC_METACLASS_$_NSColor", .resolve = color_metaclass)
#endif
