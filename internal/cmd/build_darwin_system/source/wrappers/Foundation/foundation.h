// Shared parts of the Foundation of the container, which adapts the host's Foundation to guest processes. It is one
// image for every process (it extends host classes), so what belongs to a process lives in its process objects.
#pragma once

#import <Foundation/Foundation.h>

#include "swipterm.h"

// Routes `selector` of `cls` (its metaclass for class methods) that `cls` itself defines: guest code reaches the block
// `factory` makes with `guest` set, and host code on a guest thread the one it makes with `guest` clear. `original` is
// the implementation the method had, which the host keeps reaching, as do callers whose block is nil.
typedef id (^hook_factory)(IMP original, bool guest);
void hook(Class cls, SEL selector, bool class_method, hook_factory factory);
void hook_cluster(NSArray<Class> *classes, SEL selector, bool class_method, hook_factory factory);
// The classes of the cluster of `cls` and its mutable variant (Nil for none), including the placeholders of both.
NSArray<Class> *cluster_classes(Class cls, Class mutable_class);
// Makes guest threads that allocate an instance of `cls` itself get an instance of `replacement`, a subclass of it.
void hook_alloc(Class cls, Class replacement);
// Sends the class messages `names` that guest threads send to `cls` itself to `replacement` instead.
void redirect_class_methods(Class cls, Class replacement, NSArray<NSString *> *names);

// Path translation of Foundation values, which pass other values through.
NSString *host_path(NSString *path, bool follow);
NSString *guest_path(NSString *host);
const char *host_cpath(const char *path, bool follow, char host[PATH_MAX]);
NSArray *guest_paths(NSArray *hosts);
// A file URL of the host file that the guest path names.
NSURL *host_url(NSString *path, BOOL directory);

// The object of the current process under `key`, made by `create` on first use; nil on threads of no process.
id process_object(NSString *key, id (^create)(void));

// Directories of the current process's user, as guest paths.
NSString *guest_home(void);
NSString *guest_user_name(void);
NSString *guest_full_user_name(void);
NSString *guest_temporary_directory(void);
NSArray<NSString *> *guest_search_paths(NSUInteger directory, NSUInteger domains, BOOL expand_tilde);
NSString *expand_tilde(NSString *path);

void paths_init(void);
void process_init(void);
void bundles_init(void);
void defaults_init(void);
void task_init(void);
