#define DARWIN_ROUTES 2048

#ifdef __OBJC__
IMP darwin_objc_route(Class cls, SEL selector, IMP guest);
#endif
