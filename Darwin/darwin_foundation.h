#ifndef DARWIN_FOUNDATION_H
#define DARWIN_FOUNDATION_H

#import <Foundation/Foundation.h>

#include "darwin_internal.h"

// Host Foundation serves guests and the app alike, so its methods change behavior only for guests. Calls that act on
// the identity of the calling process check the thread; calls that take or return paths check the caller, since host
// code that runs on a guest thread works with host paths. Callers are guest code or the Swift overlay of Foundation,
// which only forwards calls of guest Swift code.
bool darwin_objc_guest_code(const void *address);
#define DARWIN_GUEST_THREAD() (darwin_thread_current() != nullptr)
#define DARWIN_GUEST_CALLER() (DARWIN_GUEST_THREAD() && darwin_objc_guest_code(__builtin_return_address(0)))

// Replaces the implementation of `selector` that `cls` itself defines (not one it inherits) with the block that
// `factory` makes from the current implementation.
typedef id (^darwin_hook_factory)(IMP original);
void darwin_hook(Class cls, SEL selector, bool class_method, darwin_hook_factory factory);
// darwin_hook for each class of a class cluster that defines `selector`: the public classes and their placeholders.
void darwin_hook_cluster(NSArray<Class> *classes, SEL selector, bool class_method, darwin_hook_factory factory);
// The classes of the cluster of `cls` and its mutable variant (Nil for none), including the placeholders of both.
NSArray<Class> *darwin_cluster(Class cls, Class mutable_class);
// Makes guest threads that allocate an instance of `cls` itself get an instance of `replacement`, a subclass of it.
void darwin_hook_alloc(Class cls, Class replacement);

// Path translation of Foundation values, which pass other values through.
NSString *darwin_host_path(NSString *path, bool follow);
NSString *darwin_guest_path(NSString *host);
const char *darwin_host_cpath(const char *path, bool follow, char host[PATH_MAX]);
NSArray *darwin_guest_paths(NSArray *hosts);
// A file URL of the host file that the guest path names.
NSURL *darwin_host_url(NSString *path, BOOL directory);

// Per-process state of Foundation.
@interface DarwinProcessState : NSObject
@property(nonatomic) darwin_process_ref process;
@property(nonatomic, copy) NSString *executablePath;
@property(nonatomic, copy) NSString *bundlePath;
@property(nonatomic, strong) NSBundle *mainBundle;
@property(nonatomic) CFBundleRef mainCFBundle;
@property(nonatomic, copy) NSDictionary *infoDictionary;
@property(nonatomic, copy) NSString *processName;
@property(nonatomic, strong) NSThread *mainThread;
@property(nonatomic, strong) NSRunLoop *mainRunLoop;
@property(nonatomic, strong) NSOperationQueue *mainOperationQueue;
@property(nonatomic, strong) NSUserDefaults *standardUserDefaults;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSValue *> *loadedBundles;
@end

// The state of the current process, created on first use; nil on threads of no process.
DarwinProcessState *darwin_objc_state(void);

// Directories of the current process's user, as guest paths.
NSString *darwin_guest_home(void);
NSString *darwin_guest_user_name(void);
NSString *darwin_guest_temporary_directory(void);
NSArray<NSString *> *darwin_guest_search_paths(NSUInteger directory, NSUInteger domains, BOOL expand_tilde);

// Loads the guest library at the guest path into the current process, as NSBundle and CFBundle loading does.
darwin_image *darwin_objc_load_image(NSString *guest_path, NSError **error);

void darwin_foundation_paths_init(void);
void darwin_foundation_defaults_init(void);
void darwin_foundation_task_init(void);
void darwin_foundation_threads_init(void);
void darwin_foundation_defaults_flush(void);

#endif
