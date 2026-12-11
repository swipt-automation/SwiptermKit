#import "darwin_foundation.h"

#include "darwin_libc.h"

#import <objc/message.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>

#if !TARGET_OS_OSX
typedef NS_ENUM(NSInteger, NSTaskTerminationReason) {
    NSTaskTerminationReasonExit = 1,
    NSTaskTerminationReasonUncaughtSignal = 2,
};
#endif

int shim_open(const char *path, int flags, ...);
int shim_close(int fd);
int shim_pipe(int fds[2]);
ssize_t shim_read(int fd, void *buffer, size_t size);
ssize_t shim_write(int fd, const void *buffer, size_t size);
off_t shim_lseek(int fd, off_t offset, int whence);
int shim_poll(struct pollfd *descriptors, nfds_t count, int timeout);
int shim_fsync(int fd);
int shim_ftruncate(int fd, off_t length);
int shim_fstat(int fd, struct stat *info);
int shim_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                     const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]);
int shim_posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions);
int shim_posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions);
int shim_posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int other);
int shim_posix_spawn_file_actions_addinherit_np(posix_spawn_file_actions_t *actions, int fd);
int shim_posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *actions, const char *path);
int shim_posix_spawnattr_init(posix_spawnattr_t *attributes);
int shim_posix_spawnattr_destroy(posix_spawnattr_t *attributes);
int shim_posix_spawnattr_setflags(posix_spawnattr_t *attributes, short flags);
int shim_posix_spawnattr_setsigdefault(posix_spawnattr_t *attributes, const sigset_t *mask);
pid_t shim_waitpid(pid_t pid, int *status, int options);
int shim_kill(pid_t pid, int signal);

// Runs `block` on a new host thread as a thread of the current process.
static void *detached_main(void *argument) {
    void (^block)(void) = (__bridge_transfer void (^)(void))argument;
    block();
    return nullptr;
}

static void run_detached(void (^block)(void)) {
    void *wrapped = darwin_context_wrap_block((__bridge const void *)block);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    pthread_create(&thread, &attributes, detached_main, wrapped);
    pthread_attr_destroy(&attributes);
}

static NSError *posix_error(int code, NSString *path) {
    NSDictionary *info = path == nil ? nil : @{NSFilePathErrorKey : path};
    return [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:info];
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-designated-initializers"

// MARK: - File handles

// A file handle over a descriptor of the guest process.
@interface DarwinFileHandle : NSFileHandle
@end

static void close_descriptor(void *fd) {
    shim_close(*(int *)fd);
}

@implementation DarwinFileHandle {
    // The process whose descriptor the handle is.
    darwin_process_ref _process;
    int _fd;
    BOOL _close_on_dealloc;
    BOOL _closed;
    void (^_readability)(NSFileHandle *);
    void (^_writeability)(NSFileHandle *);
    uint64_t _readability_generation;
}

- (instancetype)initWithFileDescriptor:(int)fd closeOnDealloc:(BOOL)close {
    _process = darwin_context_current();
    _fd = fd;
    _close_on_dealloc = close;
    return self;
}

- (instancetype)initWithFileDescriptor:(int)fd {
    return [self initWithFileDescriptor:fd closeOnDealloc:NO];
}

- (instancetype)initWithCoder:(NSCoder *)coder {
    (void)coder;
    return nil;
}

// The last reference can go on any thread.
- (void)dealloc {
    if (_close_on_dealloc && !_closed) {
        darwin_context_run(_process, close_descriptor, &_fd);
    }
}

+ (instancetype)handleOpening:(NSString *)path flags:(int)flags error:(NSError **)error {
    int fd = shim_open(path.fileSystemRepresentation, flags | O_CLOEXEC, 0666);
    if (fd < 0) {
        if (error != nullptr) {
            *error = posix_error(errno, path);
        }
        return nil;
    }
    return [[DarwinFileHandle alloc] initWithFileDescriptor:fd closeOnDealloc:YES];
}

+ (instancetype)fileHandleForReadingAtPath:(NSString *)path {
    return [self handleOpening:path flags:O_RDONLY error:nullptr];
}

+ (instancetype)fileHandleForWritingAtPath:(NSString *)path {
    return [self handleOpening:path flags:O_WRONLY error:nullptr];
}

+ (instancetype)fileHandleForUpdatingAtPath:(NSString *)path {
    return [self handleOpening:path flags:O_RDWR error:nullptr];
}

+ (instancetype)fileHandleForReadingFromURL:(NSURL *)url error:(NSError **)error {
    return [self handleOpening:darwin_guest_path(url.path) flags:O_RDONLY error:error];
}

+ (instancetype)fileHandleForWritingToURL:(NSURL *)url error:(NSError **)error {
    return [self handleOpening:darwin_guest_path(url.path) flags:O_WRONLY error:error];
}

+ (instancetype)fileHandleForUpdatingURL:(NSURL *)url error:(NSError **)error {
    return [self handleOpening:darwin_guest_path(url.path) flags:O_RDWR error:error];
}

+ (NSFileHandle *)fileHandleWithStandardInput {
    return [[DarwinFileHandle alloc] initWithFileDescriptor:STDIN_FILENO closeOnDealloc:NO];
}

+ (NSFileHandle *)fileHandleWithStandardOutput {
    return [[DarwinFileHandle alloc] initWithFileDescriptor:STDOUT_FILENO closeOnDealloc:NO];
}

+ (NSFileHandle *)fileHandleWithStandardError {
    return [[DarwinFileHandle alloc] initWithFileDescriptor:STDERR_FILENO closeOnDealloc:NO];
}

+ (NSFileHandle *)fileHandleWithNullDevice {
    return [self handleOpening:@"/dev/null" flags:O_RDWR error:nullptr];
}

- (int)fileDescriptor {
    return _fd;
}

- (void)raise:(NSError *)error {
    [NSException raise:NSFileHandleOperationException format:@"%@", error.localizedDescription];
}

- (NSData *)readUpTo:(NSUInteger)limit untilEnd:(BOOL)until_end error:(NSError **)error {
    NSMutableData *data = [NSMutableData data];
    while (data.length < limit) {
        size_t chunk = MIN((size_t)(limit - data.length), (size_t)65536);
        uint8_t buffer[65536];
        ssize_t count = shim_read(_fd, buffer, chunk);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            if (error != nullptr) {
                *error = posix_error(errno, nil);
            }
            return nil;
        }
        if (count == 0) {
            break;
        }
        [data appendBytes:buffer length:(NSUInteger)count];
        if (!until_end) {
            break;
        }
    }
    return data;
}

- (NSData *)availableData {
    NSError *error = nil;
    NSData *data = [self readUpTo:65536 untilEnd:NO error:&error];
    if (data == nil) {
        [self raise:error];
    }
    return data;
}

- (NSData *)readDataToEndOfFile {
    return [self readDataOfLength:NSUIntegerMax];
}

- (NSData *)readDataOfLength:(NSUInteger)length {
    NSError *error = nil;
    NSData *data = [self readUpTo:length untilEnd:YES error:&error];
    if (data == nil) {
        [self raise:error];
    }
    return data;
}

- (NSData *)readDataToEndOfFileAndReturnError:(NSError **)error {
    return [self readUpTo:NSUIntegerMax untilEnd:YES error:error];
}

- (NSData *)readDataUpToLength:(NSUInteger)length error:(NSError **)error {
    return [self readUpTo:length untilEnd:YES error:error];
}

- (BOOL)writeData:(NSData *)data error:(NSError **)error {
    const uint8_t *bytes = data.bytes;
    NSUInteger offset = 0;
    while (offset < data.length) {
        ssize_t count = shim_write(_fd, bytes + offset, data.length - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            if (error != nullptr) {
                *error = posix_error(errno, nil);
            }
            return NO;
        }
        offset += (NSUInteger)count;
    }
    return YES;
}

- (void)writeData:(NSData *)data {
    NSError *error = nil;
    if (![self writeData:data error:&error]) {
        [self raise:error];
    }
}

- (BOOL)seek:(off_t)offset whence:(int)whence result:(unsigned long long *)result error:(NSError **)error {
    off_t position = shim_lseek(_fd, offset, whence);
    if (position < 0) {
        if (error != nullptr) {
            *error = posix_error(errno, nil);
        }
        return NO;
    }
    if (result != nullptr) {
        *result = (unsigned long long)position;
    }
    return YES;
}

- (unsigned long long)offsetInFile {
    unsigned long long offset = 0;
    NSError *error = nil;
    if (![self seek:0 whence:SEEK_CUR result:&offset error:&error]) {
        [self raise:error];
    }
    return offset;
}

- (unsigned long long)seekToEndOfFile {
    unsigned long long offset = 0;
    NSError *error = nil;
    if (![self seek:0 whence:SEEK_END result:&offset error:&error]) {
        [self raise:error];
    }
    return offset;
}

- (void)seekToFileOffset:(unsigned long long)offset {
    NSError *error = nil;
    if (![self seek:(off_t)offset whence:SEEK_SET result:nullptr error:&error]) {
        [self raise:error];
    }
}

- (BOOL)getOffset:(unsigned long long *)offset error:(NSError **)error {
    return [self seek:0 whence:SEEK_CUR result:offset error:error];
}

- (BOOL)seekToEndReturningOffset:(unsigned long long *)offset error:(NSError **)error {
    return [self seek:0 whence:SEEK_END result:offset error:error];
}

- (BOOL)seekToOffset:(unsigned long long)offset error:(NSError **)error {
    return [self seek:(off_t)offset whence:SEEK_SET result:nullptr error:error];
}

- (BOOL)truncateAtOffset:(unsigned long long)offset error:(NSError **)error {
    if (shim_ftruncate(_fd, (off_t)offset) != 0 || shim_lseek(_fd, (off_t)offset, SEEK_SET) < 0) {
        if (error != nullptr) {
            *error = posix_error(errno, nil);
        }
        return NO;
    }
    return YES;
}

- (void)truncateFileAtOffset:(unsigned long long)offset {
    NSError *error = nil;
    if (![self truncateAtOffset:offset error:&error]) {
        [self raise:error];
    }
}

- (BOOL)synchronizeAndReturnError:(NSError **)error {
    if (shim_fsync(_fd) != 0) {
        if (error != nullptr) {
            *error = posix_error(errno, nil);
        }
        return NO;
    }
    return YES;
}

- (void)synchronizeFile {
    [self synchronizeAndReturnError:nullptr];
}

- (BOOL)closeAndReturnError:(NSError **)error {
    @synchronized(self) {
        if (_closed) {
            return YES;
        }
        _closed = YES;
        _readability = nil;
        _writeability = nil;
        ++_readability_generation;
    }
    if (shim_close(_fd) != 0) {
        if (error != nullptr) {
            *error = posix_error(errno, nil);
        }
        return NO;
    }
    return YES;
}

- (void)closeFile {
    [self closeAndReturnError:nullptr];
}

// Calls the handler of `self` while it stays set and the descriptor becomes ready for `events`.
- (void)watch:(short)events generation:(uint64_t)generation readable:(BOOL)readable {
    __weak DarwinFileHandle *weak = self;
    int fd = _fd;
    run_detached(^{
        for (;;) {
            struct pollfd descriptor = {.fd = fd, .events = events};
            int ready = shim_poll(&descriptor, 1, 100);
            DarwinFileHandle *handle = weak;
            if (handle == nil) {
                return;
            }
            void (^handler)(NSFileHandle *);
            @synchronized(handle) {
                if (handle->_readability_generation != generation) {
                    return;
                }
                handler = readable ? handle->_readability : handle->_writeability;
            }
            if (handler == nil) {
                return;
            }
            if (ready > 0) {
                handler(handle);
            }
        }
    });
}

- (void (^)(NSFileHandle *))readabilityHandler {
    @synchronized(self) {
        return _readability;
    }
}

- (void)setReadabilityHandler:(void (^)(NSFileHandle *))handler {
    uint64_t generation;
    @synchronized(self) {
        _readability = [handler copy];
        generation = ++_readability_generation;
    }
    if (handler != nil) {
        [self watch:POLLIN generation:generation readable:YES];
    }
}

- (void (^)(NSFileHandle *))writeabilityHandler {
    @synchronized(self) {
        return _writeability;
    }
}

- (void)setWriteabilityHandler:(void (^)(NSFileHandle *))handler {
    uint64_t generation;
    @synchronized(self) {
        _writeability = [handler copy];
        generation = ++_readability_generation;
    }
    if (handler != nil) {
        [self watch:POLLOUT generation:generation readable:NO];
    }
}

// Background reads notify on the main queue of the process, which its main run loop drains.
- (void)notify:(NSString *)name info:(NSDictionary *)info {
    darwin_process *process = darwin_process_current();
    dispatch_queue_t queue = (__bridge dispatch_queue_t)darwin_dispatch_main_queue(process);
    void (^post)(void) = ^{
        [NSNotificationCenter.defaultCenter postNotificationName:name object:self userInfo:info];
    };
    dispatch_async(queue, (__bridge_transfer id)darwin_dispatch_wrap((__bridge const void *)post));
}

- (void)readInBackgroundAndNotify:(BOOL)until_end name:(NSString *)name {
    run_detached(^{
        NSError *error = nil;
        NSData *data = [self readUpTo:until_end ? NSUIntegerMax : 65536 untilEnd:until_end error:&error];
        NSMutableDictionary *info = [NSMutableDictionary dictionary];
        info[NSFileHandleNotificationDataItem] = data ?: [NSData data];
        if (error != nil) {
            info[@"NSFileHandleError"] = @(error.code);
        }
        [self notify:name info:info];
    });
}

- (void)readInBackgroundAndNotifyForModes:(NSArray<NSRunLoopMode> *)modes {
    (void)modes;
    [self readInBackgroundAndNotify:NO name:NSFileHandleReadCompletionNotification];
}

- (void)readInBackgroundAndNotify {
    [self readInBackgroundAndNotify:NO name:NSFileHandleReadCompletionNotification];
}

- (void)readToEndOfFileInBackgroundAndNotifyForModes:(NSArray<NSRunLoopMode> *)modes {
    (void)modes;
    [self readInBackgroundAndNotify:YES name:NSFileHandleReadToEndOfFileCompletionNotification];
}

- (void)readToEndOfFileInBackgroundAndNotify {
    [self readInBackgroundAndNotify:YES name:NSFileHandleReadToEndOfFileCompletionNotification];
}

- (void)waitForDataInBackgroundAndNotifyForModes:(NSArray<NSRunLoopMode> *)modes {
    (void)modes;
    [self waitForDataInBackgroundAndNotify];
}

- (void)waitForDataInBackgroundAndNotify {
    int fd = _fd;
    run_detached(^{
        struct pollfd descriptor = {.fd = fd, .events = POLLIN};
        while (shim_poll(&descriptor, 1, -1) < 0 && errno == EINTR) {
        }
        [self notify:NSFileHandleDataAvailableNotification info:nil];
    });
}

@end

// MARK: - Pipes

@interface DarwinPipe : NSPipe
@end

@implementation DarwinPipe {
    DarwinFileHandle *_reading;
    DarwinFileHandle *_writing;
}

+ (NSPipe *)pipe {
    return [[DarwinPipe alloc] init];
}

- (instancetype)init {
    int fds[2];
    if (shim_pipe(fds) != 0) {
        return nil;
    }
    _reading = [[DarwinFileHandle alloc] initWithFileDescriptor:fds[0] closeOnDealloc:YES];
    _writing = [[DarwinFileHandle alloc] initWithFileDescriptor:fds[1] closeOnDealloc:YES];
    return self;
}

- (NSFileHandle *)fileHandleForReading {
    return _reading;
}

- (NSFileHandle *)fileHandleForWriting {
    return _writing;
}

@end

// MARK: - Tasks

// The NSTask of guests, which bind the class and its notification name here: the system NSTask is no interface of iOS.
@interface DarwinTask : NSObject
@end

static NSNotificationName const task_did_terminate[] = {@"NSTaskDidTerminateNotification"};
extern char darwin_task_class[] __asm__("_OBJC_CLASS_$_DarwinTask");
extern char darwin_task_metaclass[] __asm__("_OBJC_METACLASS_$_DarwinTask");
DARWIN_OVERRIDE_DATA(DARWIN_FOUNDATION, "_OBJC_CLASS_$_NSTask", darwin_task_class)
DARWIN_OVERRIDE_DATA(DARWIN_FOUNDATION, "_OBJC_METACLASS_$_NSTask", darwin_task_metaclass)
DARWIN_OVERRIDE_DATA(DARWIN_FOUNDATION, "_NSTaskDidTerminateNotification", task_did_terminate)

@implementation DarwinTask {
    NSURL *_executable;
    NSArray<NSString *> *_arguments;
    NSDictionary<NSString *, NSString *> *_environment;
    NSURL *_directory;
    id _standard[3];
    pid_t _pid;
    BOOL _launched;
    BOOL _running;
    int _status;
    NSTaskTerminationReason _reason;
    NSInteger _suspensions;
    NSQualityOfService _qos;
    void (^_termination)(DarwinTask *);
    dispatch_group_t _exited;
}

- (instancetype)init {
    _exited = dispatch_group_create();
    _qos = NSQualityOfServiceDefault;
    return self;
}

+ (DarwinTask *)launchedTaskWithLaunchPath:(NSString *)path arguments:(NSArray<NSString *> *)arguments {
    DarwinTask *task = [[DarwinTask alloc] init];
    task.launchPath = path;
    task.arguments = arguments;
    [task launch];
    return task;
}

+ (DarwinTask *)launchedTaskWithExecutableURL:(NSURL *)url
                                    arguments:(NSArray<NSString *> *)arguments
                                        error:(NSError **)error
                           terminationHandler:(void (^)(DarwinTask *))handler {
    DarwinTask *task = [[DarwinTask alloc] init];
    task.executableURL = url;
    task.arguments = arguments;
    task.terminationHandler = handler;
    return [task launchAndReturnError:error] ? task : nil;
}

- (NSURL *)executableURL {
    return _executable;
}

- (void)setExecutableURL:(NSURL *)url {
    _executable = [url copy];
}

- (NSString *)launchPath {
    return _executable == nil ? nil : darwin_guest_path(_executable.path);
}

- (void)setLaunchPath:(NSString *)path {
    _executable = path == nil ? nil : darwin_host_url(path, NO);
}

- (NSArray<NSString *> *)arguments {
    return _arguments;
}

- (void)setArguments:(NSArray<NSString *> *)arguments {
    _arguments = [arguments copy];
}

- (NSDictionary<NSString *, NSString *> *)environment {
    return _environment;
}

- (void)setEnvironment:(NSDictionary<NSString *, NSString *> *)environment {
    _environment = [environment copy];
}

- (NSURL *)currentDirectoryURL {
    return _directory;
}

- (void)setCurrentDirectoryURL:(NSURL *)url {
    _directory = [url copy];
}

- (NSString *)currentDirectoryPath {
    if (_directory != nil) {
        return darwin_guest_path(_directory.path);
    }
    return NSFileManager.defaultManager.currentDirectoryPath;
}

- (void)setCurrentDirectoryPath:(NSString *)path {
    _directory = path == nil ? nil : darwin_host_url(path, YES);
}

- (id)standardInput {
    return _standard[0];
}

- (void)setStandardInput:(id)value {
    _standard[0] = value;
}

- (id)standardOutput {
    return _standard[1];
}

- (void)setStandardOutput:(id)value {
    _standard[1] = value;
}

- (id)standardError {
    return _standard[2];
}

- (void)setStandardError:(id)value {
    _standard[2] = value;
}

- (NSQualityOfService)qualityOfService {
    return _qos;
}

- (void)setQualityOfService:(NSQualityOfService)qos {
    _qos = qos;
}

- (void (^)(DarwinTask *))terminationHandler {
    @synchronized(self) {
        return _termination;
    }
}

- (void)setTerminationHandler:(void (^)(DarwinTask *))handler {
    @synchronized(self) {
        _termination = [handler copy];
    }
}

- (int)processIdentifier {
    return _pid;
}

- (BOOL)isRunning {
    @synchronized(self) {
        return _running;
    }
}

- (int)terminationStatus {
    @synchronized(self) {
        if (!_launched || _running) {
            [NSException raise:NSInvalidArgumentException format:@"task still running"];
        }
        return _status;
    }
}

- (NSTaskTerminationReason)terminationReason {
    @synchronized(self) {
        if (!_launched || _running) {
            [NSException raise:NSInvalidArgumentException format:@"task still running"];
        }
        return _reason;
    }
}

// The descriptor `value` (a file handle or a pipe) gives the child for a standard stream; the child end of a pipe.
static int standard_descriptor(id value, int stream) {
    if (value == nil) {
        return stream;
    }
    if ([value isKindOfClass:NSPipe.class]) {
        NSPipe *pipe = value;
        value = stream == STDIN_FILENO ? pipe.fileHandleForReading : pipe.fileHandleForWriting;
    }
    return [value fileDescriptor];
}

- (char **)environmentBlock {
    NSDictionary<NSString *, NSString *> *environment = _environment;
    if (environment == nil) {
        environment = NSProcessInfo.processInfo.environment;
    }
    char **block = calloc(environment.count + 1, sizeof(char *));
    size_t index = 0;
    for (NSString *key in environment) {
        block[index++] = strdup([NSString stringWithFormat:@"%@=%@", key, environment[key]].UTF8String);
    }
    return block;
}

- (BOOL)launchAndReturnError:(NSError **)error {
    if (_launched) {
        [NSException raise:NSInvalidArgumentException format:@"task already launched"];
    }
    if (_executable == nil) {
        [NSException raise:NSInvalidArgumentException format:@"must provide launch path"];
    }
    NSString *path = darwin_guest_path(_executable.path);
    NSMutableArray<NSString *> *argument_list = [NSMutableArray arrayWithObject:path];
    [argument_list addObjectsFromArray:_arguments ?: @[]];
    char **argv = calloc(argument_list.count + 1, sizeof(char *));
    for (NSUInteger index = 0; index < argument_list.count; ++index) {
        argv[index] = strdup(argument_list[index].UTF8String);
    }
    char **envp = [self environmentBlock];

    posix_spawn_file_actions_t actions;
    shim_posix_spawn_file_actions_init(&actions);
    for (int stream = 0; stream < 3; ++stream) {
        int fd = standard_descriptor(_standard[stream], stream);
        if (fd == stream) {
            shim_posix_spawn_file_actions_addinherit_np(&actions, stream);
        } else {
            shim_posix_spawn_file_actions_adddup2(&actions, fd, stream);
        }
    }
    if (_directory != nil) {
        shim_posix_spawn_file_actions_addchdir_np(&actions, darwin_guest_path(_directory.path).fileSystemRepresentation);
    }
    posix_spawnattr_t attributes;
    shim_posix_spawnattr_init(&attributes);
    sigset_t all;
    sigfillset(&all);
    shim_posix_spawnattr_setsigdefault(&attributes, &all);
    shim_posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF);
    pid_t pid = 0;
    int result = shim_posix_spawn(&pid, path.fileSystemRepresentation, &actions, &attributes, argv, envp);
    shim_posix_spawnattr_destroy(&attributes);
    shim_posix_spawn_file_actions_destroy(&actions);
    for (char **cursor = argv; *cursor != nullptr; ++cursor) {
        free(*cursor);
    }
    free(argv);
    for (char **cursor = envp; *cursor != nullptr; ++cursor) {
        free(*cursor);
    }
    free(envp);
    if (result != 0) {
        if (error != nullptr) {
            *error = [NSError errorWithDomain:NSCocoaErrorDomain
                                         code:result == ENOENT ? NSFileNoSuchFileError : NSFileReadUnknownError
                                     userInfo:@{
                                         NSFilePathErrorKey : path,
                                         NSUnderlyingErrorKey : posix_error(result, path),
                                     }];
        }
        return NO;
    }
    // The child holds its ends of pipes now.
    for (int stream = 0; stream < 3; ++stream) {
        if ([_standard[stream] isKindOfClass:NSPipe.class]) {
            NSPipe *pipe = _standard[stream];
            [stream == STDIN_FILENO ? pipe.fileHandleForReading : pipe.fileHandleForWriting closeFile];
        }
    }
    @synchronized(self) {
        _pid = pid;
        _launched = YES;
        _running = YES;
    }
    dispatch_group_enter(_exited);
    run_detached(^{
        int status = 0;
        while (shim_waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        void (^handler)(DarwinTask *);
        @synchronized(self) {
            self->_running = NO;
            if (WIFSIGNALED(status)) {
                self->_status = WTERMSIG(status);
                self->_reason = NSTaskTerminationReasonUncaughtSignal;
            } else {
                self->_status = WEXITSTATUS(status);
                self->_reason = NSTaskTerminationReasonExit;
            }
            handler = self->_termination;
            self->_termination = nil;
        }
        if (handler != nil) {
            handler(self);
        }
        [NSNotificationCenter.defaultCenter postNotificationName:task_did_terminate[0] object:self];
        dispatch_group_leave(self->_exited);
    });
    return YES;
}

- (void)launch {
    NSError *error = nil;
    if (![self launchAndReturnError:&error]) {
        [NSException raise:NSInvalidArgumentException format:@"launch path not accessible"];
    }
}

- (void)waitUntilExit {
    if (_launched) {
        dispatch_group_wait(_exited, DISPATCH_TIME_FOREVER);
    }
}

- (void)signal:(int)signal {
    if (!_launched) {
        [NSException raise:NSInvalidArgumentException format:@"task not launched"];
    }
    if (self.isRunning) {
        shim_kill(_pid, signal);
    }
}

- (void)interrupt {
    [self signal:SIGINT];
}

- (void)terminate {
    [self signal:SIGTERM];
}

- (BOOL)suspend {
    @synchronized(self) {
        if (_suspensions++ == 0) {
            shim_kill(_pid, SIGSTOP);
        }
    }
    return YES;
}

- (BOOL)resume {
    @synchronized(self) {
        if (_suspensions > 0 && --_suspensions == 0) {
            shim_kill(_pid, SIGCONT);
        }
    }
    return YES;
}

@end

#pragma clang diagnostic pop

// MARK: - Init

// Sends class messages a guest thread sends to `cls` itself to `replacement` instead.
static void redirect_class_methods(Class cls, Class replacement, NSArray<NSString *> *names) {
    for (NSString *name in names) {
        SEL selector = NSSelectorFromString(name);
        IMP target = class_getMethodImplementation(object_getClass(replacement), selector);
        darwin_hook(cls, selector, true, ^id(IMP original) {
            return ^void *(Class self, void *a0, void *a1, void *a2, void *a3) {
                if (self == cls && DARWIN_GUEST_THREAD()) {
                    return ((void *(*)(Class, SEL, void *, void *, void *, void *))target)(replacement, selector, a0,
                                                                                         a1, a2, a3);
                }
                return ((void *(*)(Class, SEL, void *, void *, void *, void *))original)(self, selector, a0, a1, a2,
                                                                                       a3);
            };
        });
    }
}

void darwin_foundation_task_init(void) {
    darwin_hook_alloc(NSPipe.class, DarwinPipe.class);
    darwin_hook_alloc(NSFileHandle.class, DarwinFileHandle.class);
    redirect_class_methods(NSPipe.class, DarwinPipe.class, @[ @"pipe" ]);
    redirect_class_methods(NSFileHandle.class, DarwinFileHandle.class, @[
        @"fileHandleForReadingAtPath:", @"fileHandleForWritingAtPath:", @"fileHandleForUpdatingAtPath:",
        @"fileHandleForReadingFromURL:error:", @"fileHandleForWritingToURL:error:", @"fileHandleForUpdatingURL:error:",
        @"fileHandleWithStandardInput", @"fileHandleWithStandardOutput", @"fileHandleWithStandardError",
        @"fileHandleWithNullDevice"
    ]);
}
