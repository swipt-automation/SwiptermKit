#import "darwin_appkit.h"

#if TARGET_OS_IOS
#import <objc/message.h>
#import <objc/runtime.h>

static BOOL ignores_alpha;

static BOOL color_ignores_alpha(Class, SEL) {
    return ignores_alpha;
}

static void set_ignores_alpha(Class, SEL, BOOL value) {
    ignores_alpha = value;
}

static id new_with_coder(Class, SEL, NSCoder *coder, NSZone *) NS_RETURNS_RETAINED {
    if (coder.allowsKeyedCoding) {
        NSString *key = [objc_lookUpClass("NSString") stringWithUTF8String:"NSColor"];
        return [coder decodeObjectOfClass:objc_lookUpClass("UIColor") forKey:key];
    }
    [coder decodeObject];
    [coder decodeObject];
    return [coder decodeObject];
}

// Interface Builder swizzles this method on NSCatalogColor and rejects inherited implementations.
static void encode_with_coder(id self, SEL, NSCoder *coder) {
    struct objc_super super = {self, objc_lookUpClass("NSColor")};
    ((void (*)(struct objc_super *, SEL, NSCoder *))objc_msgSendSuper)(&super, @selector(encodeWithCoder:), coder);
}

void darwin_appkit_color_init(void) {
    Class color = object_getClass(objc_lookUpClass("NSColor"));
    class_addMethod(color, sel_registerName("ignoresAlpha"), (IMP)color_ignores_alpha, "B@:");
    class_addMethod(color, sel_registerName("setIgnoresAlpha:"), (IMP)set_ignores_alpha, "v@:B");
    Class catalog = objc_lookUpClass("NSCatalogColor");
    class_addMethod(object_getClass(catalog), sel_registerName("newWithCoder:zone:"), (IMP)new_with_coder, "@@:@^{_NSZone=}");
    class_addMethod(catalog, @selector(encodeWithCoder:), (IMP)encode_with_coder, "v@:@");
}
#endif
