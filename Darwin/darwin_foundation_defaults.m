#import "darwin_foundation.h"

#include "darwin_libc.h"

#import <objc/runtime.h>
#include <sys/stat.h>

// MARK: - Files

// A preferences file of the container, which every process of it shares in memory as cfprefsd shares them.
@interface DarwinPrefsFile : NSObject
@property(nonatomic, copy) NSString *hostPath;
@property(nonatomic, strong) NSMutableDictionary *values;
@property(nonatomic) BOOL dirty;
@property(nonatomic) struct timespec modification;
@end

@implementation DarwinPrefsFile
@end

static NSMutableDictionary<NSString *, DarwinPrefsFile *> *prefs_files;
static bool flush_scheduled;

static NSString *const global_domain = @".GlobalPreferences";
static NSString *const host_uuid = @"00000000-0000-0000-0000-000000000000";

static struct timespec file_modification(NSString *path) {
    struct stat info;
    return stat(path.fileSystemRepresentation, &info) == 0 ? info.st_mtimespec : (struct timespec){0};
}

// Callers hold the lock of prefs_files.
static void prefs_revalidate(DarwinPrefsFile *file) {
    if (file.dirty) {
        return;
    }
    struct timespec modification = file_modification(file.hostPath);
    if (file.values != nil && modification.tv_sec == file.modification.tv_sec &&
        modification.tv_nsec == file.modification.tv_nsec) {
        return;
    }
    file.modification = modification;
    NSData *data = [NSData dataWithContentsOfFile:file.hostPath];
    id plist = data == nil ? nil
                           : [NSPropertyListSerialization propertyListWithData:data
                                                                       options:NSPropertyListMutableContainers
                                                                        format:nil
                                                                         error:nil];
    file.values = [plist isKindOfClass:NSMutableDictionary.class] ? plist : [NSMutableDictionary dictionary];
}

static void prefs_write(DarwinPrefsFile *file) {
    if (!file.dirty) {
        return;
    }
    file.dirty = NO;
    NSFileManager *manager = NSFileManager.defaultManager;
    if (file.values.count == 0) {
        [manager removeItemAtPath:file.hostPath error:nil];
    } else {
        [manager createDirectoryAtPath:file.hostPath.stringByDeletingLastPathComponent
            withIntermediateDirectories:YES
                             attributes:nil
                                  error:nil];
        NSData *data = [NSPropertyListSerialization dataWithPropertyList:file.values
                                                                  format:NSPropertyListBinaryFormat_v1_0
                                                                 options:0
                                                                   error:nil];
        [data writeToFile:file.hostPath atomically:YES];
    }
    file.modification = file_modification(file.hostPath);
}

void darwin_foundation_defaults_flush(void) {
    @synchronized(prefs_files) {
        flush_scheduled = false;
        for (DarwinPrefsFile *file in prefs_files.allValues) {
            prefs_write(file);
        }
    }
}

static void prefs_schedule_flush(void) {
    @synchronized(prefs_files) {
        if (flush_scheduled) {
            return;
        }
        flush_scheduled = true;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        darwin_foundation_defaults_flush();
    });
}

static NSString *current_application(void) {
    DarwinProcessState *state = darwin_objc_state();
    NSString *identifier = state.infoDictionary[(NSString *)kCFBundleIdentifierKey];
    return [identifier isKindOfClass:NSString.class] && identifier.length > 0 ? identifier : state.processName;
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

static NSString *prefs_guest_path(NSString *domain, bool any_user, bool current_host) {
    NSString *directory = any_user ? @"/Library/Preferences"
                                   : [darwin_guest_home() stringByAppendingPathComponent:@"Library/Preferences"];
    if ([domain isAbsolutePath]) {
        return [domain hasSuffix:@".plist"] ? domain : [domain stringByAppendingPathExtension:@"plist"];
    }
    if (current_host) {
        return [directory stringByAppendingFormat:@"/ByHost/%@.%@.plist", domain, host_uuid];
    }
    return [directory stringByAppendingFormat:@"/%@.plist", domain];
}

static DarwinPrefsFile *prefs_file(NSString *domain, bool any_user, bool current_host) {
    NSString *host = darwin_host_path(prefs_guest_path(domain, any_user, current_host), true);
    @synchronized(prefs_files) {
        DarwinPrefsFile *file = prefs_files[host];
        if (file == nil) {
            file = [DarwinPrefsFile new];
            file.hostPath = host;
            prefs_files[host] = file;
        }
        return file;
    }
}

static id prefs_get(DarwinPrefsFile *file, NSString *key) {
    @synchronized(prefs_files) {
        prefs_revalidate(file);
        id value = file.values[key];
        return [value respondsToSelector:@selector(copyWithZone:)] ? [value copy] : value;
    }
}

static NSDictionary *prefs_snapshot(DarwinPrefsFile *file) {
    @synchronized(prefs_files) {
        prefs_revalidate(file);
        return [[NSDictionary alloc] initWithDictionary:file.values copyItems:YES];
    }
}

static void prefs_set(DarwinPrefsFile *file, NSString *key, id value) {
    @synchronized(prefs_files) {
        prefs_revalidate(file);
        file.values[key] = [value respondsToSelector:@selector(mutableCopyWithZone:)] ? [value mutableCopy] : value;
        file.dirty = YES;
    }
    prefs_schedule_flush();
}

static void prefs_replace(DarwinPrefsFile *file, NSDictionary *values) {
    @synchronized(prefs_files) {
        file.values = values == nil ? [NSMutableDictionary dictionary]
                                    : CFBridgingRelease(CFPropertyListCreateDeepCopy(
                                          nullptr, (__bridge CFDictionaryRef)values, kCFPropertyListMutableContainers));
        file.dirty = YES;
    }
    prefs_schedule_flush();
}

static void prefs_sync(DarwinPrefsFile *file) {
    @synchronized(prefs_files) {
        prefs_write(file);
        prefs_revalidate(file);
    }
}

// The files CFPreferencesCopyAppValue and NSUserDefaults search for a domain, in order.
static NSArray<DarwinPrefsFile *> *search_files(NSString *domain) {
    return @[
        prefs_file(domain, false, false),
        prefs_file(domain, false, true),
        prefs_file(domain, true, false),
    ];
}

// The argument domain: -key value pairs of the command line.
static NSDictionary *argument_domain(void) {
    darwin_libc *libc = darwin_libc_current();
    NSMutableDictionary *arguments = [NSMutableDictionary dictionary];
    for (int index = 1; index + 1 < libc->argc; ++index) {
        const char *argument = libc->argv[index];
        if (argument[0] != '-' || argument[1] == '\0' || argument[1] == '-') {
            continue;
        }
        NSString *key = @(argument + 1);
        NSString *text = @(libc->argv[index + 1]);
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

@interface DarwinUserDefaults : NSUserDefaults
@end

@implementation DarwinUserDefaults {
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

- (NSArray<NSDictionary *> *)searchList {
    NSMutableArray<NSDictionary *> *list = [NSMutableArray arrayWithObject:_arguments];
    NSMutableArray<NSString *> *domains = [NSMutableArray arrayWithObject:_domain];
    @synchronized(self) {
        [domains addObjectsFromArray:_suites];
    }
    [domains addObject:global_domain];
    for (NSString *domain in domains) {
        for (DarwinPrefsFile *file in search_files(domain)) {
            [list addObject:prefs_snapshot(file)];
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
    NSMutableArray<NSString *> *domains = [NSMutableArray arrayWithObject:_domain];
    @synchronized(self) {
        [domains addObjectsFromArray:_suites];
    }
    [domains addObject:global_domain];
    for (NSString *domain in domains) {
        for (DarwinPrefsFile *file in search_files(domain)) {
            value = prefs_get(file, key);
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
    prefs_set(prefs_file(_domain, false, false), key, value);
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
        return [path isAbsolutePath] ? darwin_host_url(path, NO) : [NSURL URLWithString:value];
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
    NSString *directory = darwin_host_path([darwin_guest_home() stringByAppendingPathComponent:@"Library/Preferences"], true);
    NSMutableArray *names = [NSMutableArray array];
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:directory error:nil]) {
        if ([name.pathExtension isEqualToString:@"plist"]) {
            [names addObject:name.stringByDeletingPathExtension];
        }
    }
    return names;
}

- (NSDictionary<NSString *, id> *)persistentDomainForName:(NSString *)name {
    NSDictionary *values = prefs_snapshot(prefs_file(domain_name(name), false, false));
    return values.count == 0 ? nil : values;
}

- (void)setPersistentDomain:(NSDictionary<NSString *, id> *)domain forName:(NSString *)name {
    prefs_replace(prefs_file(domain_name(name), false, false), domain);
    [NSNotificationCenter.defaultCenter postNotificationName:NSUserDefaultsDidChangeNotification object:self];
}

- (void)removePersistentDomainForName:(NSString *)name {
    prefs_replace(prefs_file(domain_name(name), false, false), nil);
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
    prefs_sync(prefs_file(_domain, false, false));
    return YES;
}

@end

// MARK: - CFPreferences

static bool any_user(CFStringRef user) {
    return user != nullptr && CFEqual(user, kCFPreferencesAnyUser);
}

static bool current_host(CFStringRef host) {
    return host != nullptr && CFEqual(host, kCFPreferencesCurrentHost);
}

static DarwinPrefsFile *cf_file(CFStringRef application, CFStringRef user, CFStringRef host) {
    return prefs_file(domain_name((__bridge NSString *)application), any_user(user), current_host(host));
}

static NSArray<DarwinPrefsFile *> *cf_app_search(CFStringRef application) {
    NSString *domain = domain_name((__bridge NSString *)application);
    NSMutableArray<DarwinPrefsFile *> *files = [search_files(domain) mutableCopy];
    if (![domain isEqualToString:global_domain]) {
        [files addObjectsFromArray:search_files(global_domain)];
    }
    return files;
}

static bool cf_is_current(CFStringRef application) {
    return CFEqual(application, kCFPreferencesCurrentApplication) ||
           [(__bridge NSString *)application isEqualToString:current_application()];
}

static CFPropertyListRef cf_copy_app_value(CFStringRef key, CFStringRef application) {
    if (key == nullptr) {
        return nullptr;
    }
    if (cf_is_current(application)) {
        id value = argument_domain()[(__bridge NSString *)key];
        if (value != nil) {
            return (__bridge_retained CFPropertyListRef)value;
        }
    }
    for (DarwinPrefsFile *file in cf_app_search(application)) {
        id value = prefs_get(file, (__bridge NSString *)key);
        if (value != nil) {
            return (__bridge_retained CFPropertyListRef)value;
        }
    }
    return nullptr;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesCopyAppValue", cf_copy_app_value)

static Boolean cf_get_app_boolean_value(CFStringRef key, CFStringRef application, Boolean *valid) {
    id value = CFBridgingRelease(cf_copy_app_value(key, application));
    bool ok = [value isKindOfClass:NSNumber.class] || [value isKindOfClass:NSString.class];
    if (valid != nullptr) {
        *valid = ok;
    }
    if ([value isKindOfClass:NSString.class]) {
        NSString *text = [value lowercaseString];
        return [text isEqualToString:@"yes"] || [text isEqualToString:@"true"] || [text integerValue] != 0;
    }
    return ok && [value boolValue];
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesGetAppBooleanValue", cf_get_app_boolean_value)

static CFIndex cf_get_app_integer_value(CFStringRef key, CFStringRef application, Boolean *valid) {
    id value = CFBridgingRelease(cf_copy_app_value(key, application));
    bool ok = [value isKindOfClass:NSNumber.class] || [value isKindOfClass:NSString.class];
    if (valid != nullptr) {
        *valid = ok;
    }
    return ok ? [value integerValue] : 0;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesGetAppIntegerValue", cf_get_app_integer_value)

static void cf_set_app_value(CFStringRef key, CFPropertyListRef value, CFStringRef application) {
    prefs_set(cf_file(application, kCFPreferencesCurrentUser, kCFPreferencesAnyHost), (__bridge NSString *)key,
              (__bridge id)value);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesSetAppValue", cf_set_app_value)

static void cf_add_suite_preferences_to_app(CFStringRef application, CFStringRef suite) {
    (void)application, (void)suite;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesAddSuitePreferencesToApp", cf_add_suite_preferences_to_app)

static void cf_remove_suite_preferences_from_app(CFStringRef application, CFStringRef suite) {
    (void)application, (void)suite;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesRemoveSuitePreferencesFromApp", cf_remove_suite_preferences_from_app)

static Boolean cf_app_synchronize(CFStringRef application) {
    prefs_sync(cf_file(application, kCFPreferencesCurrentUser, kCFPreferencesAnyHost));
    return true;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesAppSynchronize", cf_app_synchronize)

static Boolean cf_app_value_is_forced(CFStringRef key, CFStringRef application) {
    (void)key, (void)application;
    return false;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesAppValueIsForced", cf_app_value_is_forced)

static CFPropertyListRef cf_copy_value(CFStringRef key, CFStringRef application, CFStringRef user, CFStringRef host) {
    return key == nullptr ? nullptr
                          : (__bridge_retained CFPropertyListRef)prefs_get(cf_file(application, user, host),
                                                                           (__bridge NSString *)key);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesCopyValue", cf_copy_value)

static CFDictionaryRef cf_copy_multiple(CFArrayRef keys, CFStringRef application, CFStringRef user, CFStringRef host) {
    NSDictionary *values = prefs_snapshot(cf_file(application, user, host));
    if (keys != nullptr) {
        NSMutableDictionary *selected = [NSMutableDictionary dictionary];
        for (NSString *key in (__bridge NSArray *)keys) {
            selected[key] = values[key];
        }
        values = selected;
    }
    return (__bridge_retained CFDictionaryRef)values;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesCopyMultiple", cf_copy_multiple)

static void cf_set_value(CFStringRef key, CFPropertyListRef value, CFStringRef application, CFStringRef user,
                         CFStringRef host) {
    prefs_set(cf_file(application, user, host), (__bridge NSString *)key, (__bridge id)value);
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesSetValue", cf_set_value)

static void cf_set_multiple(CFDictionaryRef values, CFArrayRef remove, CFStringRef application, CFStringRef user,
                            CFStringRef host) {
    DarwinPrefsFile *file = cf_file(application, user, host);
    [(__bridge NSDictionary *)values enumerateKeysAndObjectsUsingBlock:^(id key, id value, BOOL *stop) {
        (void)stop;
        prefs_set(file, key, value);
    }];
    for (NSString *key in (__bridge NSArray *)remove) {
        prefs_set(file, key, nil);
    }
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesSetMultiple", cf_set_multiple)

static Boolean cf_synchronize(CFStringRef application, CFStringRef user, CFStringRef host) {
    prefs_sync(cf_file(application, user, host));
    return true;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesSynchronize", cf_synchronize)

static CFArrayRef cf_copy_key_list(CFStringRef application, CFStringRef user, CFStringRef host) {
    NSArray *keys = prefs_snapshot(cf_file(application, user, host)).allKeys;
    return keys.count == 0 ? nullptr : (__bridge_retained CFArrayRef)keys;
}
DARWIN_OVERRIDE(DARWIN_CORE_FOUNDATION, "_CFPreferencesCopyKeyList", cf_copy_key_list)

// MARK: - Init

void darwin_foundation_defaults_init(void) {
    prefs_files = [NSMutableDictionary dictionary];
    Class defaults = NSUserDefaults.class;
    darwin_hook_alloc(defaults, DarwinUserDefaults.class);
    darwin_hook(defaults, @selector(standardUserDefaults), true, ^id(IMP original) {
        return ^NSUserDefaults *(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            if (state == nil) {
                return ((NSUserDefaults * (*)(id, SEL)) original)(self, @selector(standardUserDefaults));
            }
            @synchronized(state) {
                if (state.standardUserDefaults == nil) {
                    state.standardUserDefaults = [[DarwinUserDefaults alloc] initWithSuiteName:nil];
                }
                return state.standardUserDefaults;
            }
        };
    });
    darwin_hook(defaults, @selector(resetStandardUserDefaults), true, ^id(IMP original) {
        return ^(id self) {
            DarwinProcessState *state = DARWIN_GUEST_THREAD() ? darwin_objc_state() : nil;
            if (state == nil) {
                ((void (*)(id, SEL))original)(self, @selector(resetStandardUserDefaults));
                return;
            }
            [state.standardUserDefaults synchronize];
            @synchronized(state) {
                state.standardUserDefaults = nil;
            }
        };
    });
}
