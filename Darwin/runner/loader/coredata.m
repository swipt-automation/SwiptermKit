#include "runner/filesystem/sqlite.h"
#include "runner/loader/image.h"
#include "runner/loader/symbols.h"
#include "runner/runtime.h"
#include "shared/hold.h"

#import <CoreData/CoreData.h>
#import <objc/runtime.h>
#include <string.h>

#define CORE_DATA "/System/Library/Frameworks/CoreData.framework/Versions/A/CoreData"

// The host CoreThemeDefinition can already own the class names in a guest framework's model.
static const char prefix[] = "__SwiptermManaged_";
static objc_hook_getClass previous_lookup;

static Class entity_class(const char *name) {
    Class host = objc_lookUpClass(name);
    if (host == Nil || darwin_image_containing((uintptr_t)host)) {
        return Nil;
    }
    const char *source = class_getImageName(host);
    const char *leaf = source ? strrchr(source, '/') : nullptr;
    if (!leaf) {
        return Nil;
    }
    size_t count = darwin_image_count();
    for (size_t i = 0; i < count; ++i) {
        const darwin_image *image = darwin_image_at(i);
        if (!image || !image->has_objc) {
            continue;
        }
        const char *path = strrchr(image->path, '/');
        if (!path || strcmp(path, leaf)) {
            continue;
        }
        for (uint32_t j = 0; j < image->section_count; ++j) {
            const struct section_64 *section = &image->sections[j];
            if (strncmp(section->sectname, "__objc_classlist", 16) != 0) {
                continue;
            }
            void *const *classes = (void *)darwin_section_address(image, section);
            for (size_t k = 0; k < section->size / sizeof(Class); ++k) {
                Class candidate = (__bridge Class)classes[k];
                if (candidate != Nil && strcmp(class_getName(candidate), name) == 0) {
                    return candidate;
                }
            }
        }
    }
    return Nil;
}

static BOOL lookup_entity(const char *name, Class *result) {
    if (strncmp(name, prefix, sizeof(prefix) - 1) == 0) {
        Class local = entity_class(name + sizeof(prefix) - 1);
        if (local != Nil) {
            *result = local;
            return YES;
        }
    }
    return previous_lookup != nullptr && previous_lookup(name, result);
}

typedef void *(*model_initializer)(void *, SEL, void *);
static model_initializer init_model;

static void *init_guest_model(void *receiver, SEL selector, void *url) {
    void *result = init_model(receiver, selector, url);
    NSManagedObjectModel *model = (__bridge NSManagedObjectModel *)result;
    for (NSEntityDescription *entity in model.entities) {
        NSString *name = entity.managedObjectClassName;
        if (name != nil && entity_class(name.UTF8String) != Nil) {
            NSString *namespace = [objc_lookUpClass("NSString") stringWithUTF8String:prefix];
            entity.managedObjectClassName = [namespace stringByAppendingString:name];
        }
    }
    return result;
}

static void prepare_model(void) {
    Class model = objc_lookUpClass("NSManagedObjectModel");
    SEL selector = @selector(initWithContentsOfURL:);
    Method method = class_getInstanceMethod(model, selector);
    init_model = (model_initializer)method_getImplementation(method);
    objc_setHook_getClass(lookup_entity, &previous_lookup);
    class_replaceMethod(model, selector, (IMP)init_guest_model, method_getTypeEncoding(method));
}

static const void *model_class(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    darwin_once(&once, prepare_model);
    return (__bridge const void *)objc_lookUpClass("NSManagedObjectModel");
}
DARWIN_OVERRIDE(CORE_DATA, "_OBJC_CLASS_$_NSManagedObjectModel", .resolve = model_class)

// MARK: - SQLite stores

typedef void (*store_initializer)(void *, SEL);
static store_initializer initialize_store;

// Runs before the first store opens. SQLite cannot be configured any more once it is in use, so that this is not
// earlier than Core Data would use it.
static void initialize_guest_store(void *receiver, SEL selector) {
    initialize_store(receiver, selector);
    darwin_sqlite_install();
}

typedef void *(*data_initializer)(void *, SEL, void *, void *, void *, int);
static data_initializer init_external_data;

// Large values go to files next to the database, which do not end up in the container if that is on an image. A value
// without a location is part of the database.
static void *init_guest_external_data(void *receiver, SEL selector, void *location, void *safeguard, void *data,
                                      int protection) {
    const char *path = ((__bridge NSString *)location).fileSystemRepresentation;
    size_t length = strlen(darwin_runtime.run_path);
    if (path != nullptr && strncmp(path, darwin_runtime.run_path, length) == 0 && path[length] == '/') {
        location = nullptr;
        safeguard = nullptr;
    }
    return init_external_data(receiver, selector, location, safeguard, data, protection);
}

static void prepare_store(void) {
    Class store = object_getClass(objc_lookUpClass("NSSQLCore"));
    initialize_store =
        (store_initializer)class_replaceMethod(store, @selector(initialize), (IMP)initialize_guest_store, nullptr);
    Class data = objc_lookUpClass("_PFExternalReferenceData");
    if (data != Nil) {
        SEL selector = sel_registerName("initForExternalLocation:safeguardLocation:data:protectionLevel:");
        init_external_data =
            (data_initializer)class_replaceMethod(data, selector, (IMP)init_guest_external_data, nullptr);
    }
}

static const void *store_user(const char *name) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    darwin_once(&once, prepare_store);
    return (__bridge const void *)objc_lookUpClass(name);
}

static const void *coordinator_class(void) {
    return store_user("NSPersistentStoreCoordinator");
}
DARWIN_OVERRIDE(CORE_DATA, "_OBJC_CLASS_$_NSPersistentStoreCoordinator", .resolve = coordinator_class)

static const void *container_class(void) {
    return store_user("NSPersistentContainer");
}
DARWIN_OVERRIDE(CORE_DATA, "_OBJC_CLASS_$_NSPersistentContainer", .resolve = container_class)

static const void *cloud_container_class(void) {
    return store_user("NSPersistentCloudKitContainer");
}
DARWIN_OVERRIDE(CORE_DATA, "_OBJC_CLASS_$_NSPersistentCloudKitContainer", .resolve = cloud_container_class)
