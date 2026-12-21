// NSUserDefaults of guests, over the preferences of the container (CFPreferences).
#import "foundation.h"
#include "../CoreFoundation/preference_paths.h"

#include <crt_externs.h>

static NSString *const global_domain = @".GlobalPreferences";

static NSString *current_application(void) {
    NSString *identifier = (__bridge NSString *)CFBundleGetIdentifier(CFBundleGetMainBundle());
    return identifier.length > 0 ? identifier : @(getprogname());
}

static NSString *domain_name(NSString *application) {
    if (application == nil || [application isEqualToString:(NSString *)kCFPreferencesCurrentApplication]) {
        return current_application();
    }
    if ([application isEqualToString:(NSString *)kCFPreferencesAnyApplication] ||
        [application isEqualToString:NSGlobalDomain]) {
        return global_domain;
    }
    return application;
}

// The places of the files of a domain that NSUserDefaults searches, in order.
static const CFStringRef *const places[][2] = {
    {&kCFPreferencesCurrentUser, &kCFPreferencesAnyHost},
    {&kCFPreferencesCurrentUser, &kCFPreferencesCurrentHost},
    {&kCFPreferencesAnyUser, &kCFPreferencesAnyHost},
};

// CFPreferences also accepts absolute file names. Use the home of this search for all its user domains.
static NSString *search_domain(NSString *domain, NSString *home, size_t place) {
    domain = domain_name(domain);
    if (*places[place][0] == kCFPreferencesAnyUser || [domain hasPrefix:@"/"] || ![home hasPrefix:@"/"]) {
        return domain;
    }
    char path[PATH_MAX];
    bool by_host = *places[place][1] == kCFPreferencesCurrentHost;
    return preference_path(home.fileSystemRepresentation, domain.fileSystemRepresentation, by_host, path) ? @(path) : domain;
}

static NSDictionary *domain_values(NSString *domain, size_t place) {
    return CFBridgingRelease(
        CFPreferencesCopyMultiple(nullptr, (__bridge CFStringRef)domain, *places[place][0], *places[place][1]));
}

// Makes `values` the preferences of the current user in `domain`.
static void domain_replace(NSString *domain, NSDictionary *values) {
    NSMutableArray *removed = [domain_values(domain, 0).allKeys mutableCopy];
    [removed removeObjectsInArray:values.allKeys ?: @[]];
    CFPreferencesSetMultiple((__bridge CFDictionaryRef)(values ?: @{}), (__bridge CFArrayRef)removed,
                             (__bridge CFStringRef)domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

// The argument domain: -key value pairs of the command line.
static NSDictionary *argument_domain(void) {
    int count = *_NSGetArgc();
    char **values = *_NSGetArgv();
    NSMutableDictionary *arguments = [NSMutableDictionary dictionary];
    for (int index = 1; index + 1 < count; ++index) {
        const char *argument = values[index];
        if (argument[0] != '-' || argument[1] == '\0' || argument[1] == '-') {
            continue;
        }
        NSString *key = @(argument + 1);
        NSString *text = @(values[index + 1]);
        if (key == nil || text == nil) {
            continue;
        }
        id value = [NSPropertyListSerialization propertyListWithData:[text dataUsingEncoding:NSUTF8StringEncoding]
                                                             options:NSPropertyListImmutable
                                                              format:nil
                                                               error:nil];
        arguments[key] = value ?: text;
        ++index;
    }
    return arguments;
}

// MARK: - User defaults

@interface SwiptermUserDefaults : NSUserDefaults
@end

@implementation SwiptermUserDefaults {
    NSString *_domain;
    NSMutableArray<NSString *> *_suites;
    NSMutableDictionary *_registration;
    NSDictionary *_arguments;
    NSMutableDictionary<NSString *, NSDictionary *> *_volatile;
}

- (instancetype)init {
    return [self initWithSuiteName:nil];
}

- (instancetype)initWithSuiteName:(NSString *)suite {
    if (!(self = [super initWithSuiteName:nil])) {
        return nil;
    }
    NSString *application = current_application();
    if ([suite isEqualToString:application] || [suite isEqualToString:NSGlobalDomain]) {
        return nil;
    }
    _domain = suite.length > 0 ? suite : application;
    _suites = [NSMutableArray array];
    _registration = [NSMutableDictionary dictionary];
    _arguments = suite.length > 0 ? @{} : argument_domain();
    _volatile = [NSMutableDictionary dictionary];
    return self;
}

- (instancetype)initWithUser:(NSString *)user {
    (void)user;
    return [self initWithSuiteName:nil];
}

- (NSArray<NSString *> *)domains {
    NSMutableArray<NSString *> *domains = [NSMutableArray arrayWithObject:_domain];
    @synchronized(self) {
        [domains addObjectsFromArray:_suites];
    }
    [domains addObject:global_domain];
    return domains;
}

- (NSArray<NSDictionary *> *)searchList {
    NSMutableArray<NSDictionary *> *list = [NSMutableArray arrayWithObject:_arguments];
    NSString *home = guest_home();
    for (NSString *domain in self.domains) {
        for (size_t place = 0; place < sizeof(places) / sizeof(places[0]); ++place) {
            [list addObject:domain_values(search_domain(domain, home, place), place)];
        }
    }
    @synchronized(self) {
        [list addObject:[_registration copy]];
    }
    return list;
}

- (id)objectForKey:(NSString *)key {
    if (key == nil) {
        return nil;
    }
    id value = _arguments[key];
    if (value != nil) {
        return value;
    }
    NSString *home = guest_home();
    for (NSString *domain in self.domains) {
        for (size_t place = 0; place < sizeof(places) / sizeof(places[0]); ++place) {
            NSString *name = search_domain(domain, home, place);
            value = CFBridgingRelease(CFPreferencesCopyValue((__bridge CFStringRef)key, (__bridge CFStringRef)name,
                                                            *places[place][0], *places[place][1]));
            if (value != nil) {
                return value;
            }
        }
    }
    @synchronized(self) {
        return _registration[key];
    }
}

- (void)setObject:(id)value forKey:(NSString *)key {
    if (key == nil) {
        return;
    }
    [self willChangeValueForKey:key];
    CFPreferencesSetValue((__bridge CFStringRef)key, (__bridge CFPropertyListRef)value, (__bridge CFStringRef)_domain,
                          kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    [self didChangeValueForKey:key];
    [NSNotificationCenter.defaultCenter postNotificationName:NSUserDefaultsDidChangeNotification object:self];
}

- (void)removeObjectForKey:(NSString *)key {
    [self setObject:nil forKey:key];
}

- (id)valueForKey:(NSString *)key {
    return [self objectForKey:key];
}

- (void)setValue:(id)value forKey:(NSString *)key {
    [self setObject:value forKey:key];
}

- (NSString *)stringForKey:(NSString *)key {
    id value = [self objectForKey:key];
    if ([value isKindOfClass:NSString.class]) {
        return value;
    }
    return [value isKindOfClass:NSNumber.class] ? [value stringValue] : nil;
}

- (NSArray *)arrayForKey:(NSString *)key {
    id value = [self objectForKey:key];
    return [value isKindOfClass:NSArray.class] ? value : nil;
}

- (NSDictionary *)dictionaryForKey:(NSString *)key {
    id value = [self objectForKey:key];
    return [value isKindOfClass:NSDictionary.class] ? value : nil;
}

- (NSData *)dataForKey:(NSString *)key {
    id value = [self objectForKey:key];
    return [value isKindOfClass:NSData.class] ? value : nil;
}

- (NSArray<NSString *> *)stringArrayForKey:(NSString *)key {
    NSArray *value = [self arrayForKey:key];
    for (id element in value) {
        if (![element isKindOfClass:NSString.class]) {
            return nil;
        }
    }
    return value;
}

- (NSInteger)integerForKey:(NSString *)key {
    id value = [self objectForKey:key];
    return [value isKindOfClass:NSNumber.class] || [value isKindOfClass:NSString.class] ? [value integerValue] : 0;
}

- (float)floatForKey:(NSString *)key {
    id value = [self objectForKey:key];
    return [value isKindOfClass:NSNumber.class] || [value isKindOfClass:NSString.class] ? [value floatValue] : 0;
}

- (double)doubleForKey:(NSString *)key {
    id value = [self objectForKey:key];
    return [value isKindOfClass:NSNumber.class] || [value isKindOfClass:NSString.class] ? [value doubleValue] : 0;
}

- (BOOL)boolForKey:(NSString *)key {
    id value = [self objectForKey:key];
    if ([value isKindOfClass:NSString.class]) {
        NSString *text = [value lowercaseString];
        return [text isEqualToString:@"yes"] || [text isEqualToString:@"true"] || [text integerValue] != 0;
    }
    return [value isKindOfClass:NSNumber.class] ? [value boolValue] : NO;
}

- (NSURL *)URLForKey:(NSString *)key {
    id value = [self objectForKey:key];
    if ([value isKindOfClass:NSData.class]) {
        id url = [NSKeyedUnarchiver unarchivedObjectOfClass:NSURL.class fromData:value error:nil];
        return url;
    }
    if ([value isKindOfClass:NSString.class]) {
        NSString *path = [value stringByExpandingTildeInPath];
        return [path isAbsolutePath] ? [NSURL fileURLWithPath:path isDirectory:NO] : [NSURL URLWithString:value];
    }
    return nil;
}

- (void)setInteger:(NSInteger)value forKey:(NSString *)key {
    [self setObject:@(value) forKey:key];
}

- (void)setFloat:(float)value forKey:(NSString *)key {
    [self setObject:@(value) forKey:key];
}

- (void)setDouble:(double)value forKey:(NSString *)key {
    [self setObject:@(value) forKey:key];
}

- (void)setBool:(BOOL)value forKey:(NSString *)key {
    [self setObject:@(value) forKey:key];
}

- (void)setURL:(NSURL *)url forKey:(NSString *)key {
    NSData *data = url == nil ? nil : [NSKeyedArchiver archivedDataWithRootObject:url requiringSecureCoding:YES error:nil];
    [self setObject:data forKey:key];
}

- (void)registerDefaults:(NSDictionary<NSString *, id> *)defaults {
    @synchronized(self) {
        [_registration addEntriesFromDictionary:defaults];
    }
}

- (void)addSuiteNamed:(NSString *)suite {
    @synchronized(self) {
        if (![_suites containsObject:suite]) {
            [_suites addObject:suite];
        }
    }
}

- (void)removeSuiteNamed:(NSString *)suite {
    @synchronized(self) {
        [_suites removeObject:suite];
    }
}

- (NSDictionary<NSString *, id> *)dictionaryRepresentation {
    NSMutableDictionary *result = [NSMutableDictionary dictionary];
    for (NSDictionary *domain in self.searchList.reverseObjectEnumerator) {
        [result addEntriesFromDictionary:domain];
    }
    return result;
}

- (NSArray<NSString *> *)volatileDomainNames {
    @synchronized(self) {
        return [@[ NSArgumentDomain, NSRegistrationDomain ] arrayByAddingObjectsFromArray:_volatile.allKeys];
    }
}

- (NSDictionary<NSString *, id> *)volatileDomainForName:(NSString *)name {
    if ([name isEqualToString:NSArgumentDomain]) {
        return _arguments;
    }
    @synchronized(self) {
        return [name isEqualToString:NSRegistrationDomain] ? [_registration copy] : _volatile[name];
    }
}

- (void)setVolatileDomain:(NSDictionary<NSString *, id> *)domain forName:(NSString *)name {
    @synchronized(self) {
        _volatile[name] = [domain copy];
    }
}

- (void)removeVolatileDomainForName:(NSString *)name {
    @synchronized(self) {
        [_volatile removeObjectForKey:name];
    }
}

- (NSArray *)persistentDomainNames {
    NSString *directory = [guest_home() stringByAppendingPathComponent:@"Library/Preferences"];
    NSMutableArray *names = [NSMutableArray array];
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:directory error:nil]) {
        if ([name.pathExtension isEqualToString:@"plist"]) {
            [names addObject:name.stringByDeletingPathExtension];
        }
    }
    return names;
}

- (NSDictionary<NSString *, id> *)persistentDomainForName:(NSString *)name {
    NSDictionary *values = domain_values(domain_name(name), 0);
    return values.count == 0 ? nil : values;
}

- (void)setPersistentDomain:(NSDictionary<NSString *, id> *)domain forName:(NSString *)name {
    domain_replace(domain_name(name), domain);
    [NSNotificationCenter.defaultCenter postNotificationName:NSUserDefaultsDidChangeNotification object:self];
}

- (void)removePersistentDomainForName:(NSString *)name {
    domain_replace(domain_name(name), nil);
    [NSNotificationCenter.defaultCenter postNotificationName:NSUserDefaultsDidChangeNotification object:self];
}

- (BOOL)objectIsForcedForKey:(NSString *)key {
    (void)key;
    return NO;
}

- (BOOL)objectIsForcedForKey:(NSString *)key inDomain:(NSString *)domain {
    (void)key, (void)domain;
    return NO;
}

- (BOOL)synchronize {
    return CFPreferencesSynchronize((__bridge CFStringRef)_domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

@end

// MARK: - Init

void defaults_init(void) {
    static SwiptermUserDefaults *standard;
    Class defaults = NSUserDefaults.class;
    hook_alloc(defaults, SwiptermUserDefaults.class);
    hook(defaults, @selector(standardUserDefaults), true, ^id(IMP original) {
        return ^NSUserDefaults *(id self) {
            @synchronized(defaults) {
                if (standard == nil) {
                    standard = [[SwiptermUserDefaults alloc] initWithSuiteName:nil];
                }
                return standard;
            }
        };
    });
    hook(defaults, @selector(resetStandardUserDefaults), true, ^id(IMP original) {
        return ^(id self) {
            @synchronized(defaults) {
                [standard synchronize];
                standard = nil;
            }
        };
    });
}
