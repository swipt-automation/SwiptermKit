#import "darwin_storage.h"
#import <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/xattr.h>

static NSURLSessionConfiguration *configuration(NSDictionary *network) {
    NSURLSessionConfiguration *config = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    config.HTTPCookieStorage = nil;
    config.URLCredentialStorage = nil;
    config.URLCache = nil;
    config.HTTPAdditionalHeaders = @{@"User-Agent":@"MobileAsset"};
    config.allowsCellularAccess = [network[@"allowsCellularAccess"] boolValue];
    config.allowsExpensiveNetworkAccess = [network[@"allowsExpensive"] boolValue];
    if (network[@"allowsConstrained"]) config.allowsConstrainedNetworkAccess = [network[@"allowsConstrained"] boolValue];
    config.discretionary = [network[@"discretionary"] boolValue];
    int64_t timeout = [network[@"timeoutIntervalForResource"] longLongValue];
    if (timeout > 0) config.timeoutIntervalForResource = timeout;
    return config;
}

static NSInteger transfer_error(NSError *error) {
    if ([error.domain isEqual:NSURLErrorDomain]) {
        switch (error.code) {
            case NSURLErrorNotConnectedToInternet: return 65;
            case NSURLErrorCannotConnectToHost: return 60;
            case NSURLErrorCannotFindHost: return 59;
            case NSURLErrorNetworkConnectionLost: return 61;
            case NSURLErrorTimedOut: return 51;
            case NSURLErrorCancelled: return 48;
            default: return 47;
        }
    }
    return 3;
}

void darwin_transfers_stop(darwin_services *server) {
    @autoreleasepool {
        NSDictionary *tasks = (__bridge id)server->transfers;
        @synchronized (tasks) {
            server->stopping = true;
            for (NSURLSessionTask *task in tasks.allValues) [task cancel];
        }
    }
}

static void run_transfer(darwin_services *server, NSString *key, NSURLSessionTask *task, dispatch_semaphore_t done) {
    NSMutableDictionary *tasks = (__bridge id)server->transfers;
    @synchronized (tasks) {
        if (server->stopping) {
            [task cancel];
        } else {
            tasks[key] = task;
            [task resume];
        }
    }
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    @synchronized (tasks) {
        [tasks removeObjectForKey:key];
    }
}

static bool cancel_transfer(darwin_services *server, NSString *key) {
    NSDictionary *tasks = (__bridge id)server->transfers;
    @synchronized (tasks) {
        NSURLSessionTask *task = tasks[key];
        if (!task || task.state != NSURLSessionTaskStateRunning) return false;
        [task cancel];
        return true;
    }
}

static NSNumber *fetch_catalog(darwin_services *server, NSString *type, NSDictionary *request, NSString *path,
                               NSString *original, NSError **error) {
    NSMutableDictionary *parameters = [@{@"AssetType":type, @"ProductName":@"macOS", @"ClientVersion":@2,
        @"AssetAudience":@"02d8e57e-dd1c-4090-aa50-b4ed2aef0062"} mutableCopy];
    if (request[@"build"]) parameters[@"RequestedBuild"] = request[@"build"];
    NSMutableURLRequest *post = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"https://gdmf.apple.com/v2/assets"]];
    post.HTTPMethod = @"POST";
    post.HTTPBody = [NSJSONSerialization dataWithJSONObject:parameters options:0 error:error];
    if (!post.HTTPBody) return @22;
    [post setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSData *body;
    __block NSError *failure;
    __block NSInteger status;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:configuration(request[@"network"])];
    NSURLSessionDataTask *task = [session dataTaskWithRequest:post completionHandler:^(NSData *data, NSURLResponse *response, NSError *issue) {
        status = [(NSHTTPURLResponse *)response statusCode];
        body = data;
        failure = issue;
        dispatch_semaphore_signal(done);
    }];
    run_transfer(server, NSUUID.UUID.UUIDString, task, done);
    [session finishTasksAndInvalidate];
    if (failure) {
        *error = failure;
        return @(transfer_error(failure));
    }
    if (status != 200) return @50;
    NSDictionary *catalog = darwin_asset_catalog(body, type);
    if (!catalog) return @5;
    NSData *xml = [NSPropertyListSerialization dataWithPropertyList:catalog format:NSPropertyListXMLFormat_v1_0
                                                          options:0 error:error];
    if (!xml) return @4;
    NSData *previous = [NSData dataWithContentsOfFile:path];
    if (previous && ![previous writeToFile:[path stringByAppendingString:@".purged"] options:NSDataWritingAtomic error:error]) return @4;
    if (![xml writeToFile:path options:NSDataWritingAtomic error:error]) return @4;
    return [body writeToFile:original options:NSDataWritingAtomic error:error] ? @0 : @4;
}

@interface SwiptermAssetTransfer : NSObject <NSURLSessionDataDelegate>
@property(nonatomic) int file;
@property(nonatomic) uint64_t received;
@property(nonatomic) uint64_t size;
@property(nonatomic) NSInteger status;
@property(nonatomic) dispatch_semaphore_t done;
@property(nonatomic,copy) bool (^progress)(uint64_t);
@property(nonatomic) NSTimeInterval lastUpdate;
@property(nonatomic,strong) NSError *error;
@end

@implementation SwiptermAssetTransfer
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task
didReceiveResponse:(NSHTTPURLResponse *)response completionHandler:(void (^)(NSURLSessionResponseDisposition))completion {
    (void)session;
    (void)task;
    if (response.statusCode == 200) {
        if (ftruncate(_file, 0) || lseek(_file, 0, SEEK_SET) < 0) _status = 4;
        _received = 0;
    } else if (response.statusCode != 206 ||
               ![[response valueForHTTPHeaderField:@"Content-Range"] hasPrefix:[NSString stringWithFormat:@"bytes %llu-", _received]]) {
        _status = 50;
    }
    completion(_status ? NSURLSessionResponseCancel : NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveData:(NSData *)data {
    (void)session;
    if (_status) return;
    if (_received + data.length > _size) _status = 46;
    for (size_t i = 0; !_status && i < data.length;) {
        ssize_t n = write(_file, (const char *)data.bytes + i, data.length - i);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            _status = errno == ENOSPC ? 37 : 4;
            break;
        }
        _received += n;
        i += n;
    }
    NSTimeInterval now = NSDate.timeIntervalSinceReferenceDate;
    if (!_status && (now - _lastUpdate >= 0.5 || _received == _size)) {
        if (!_progress(_received)) _status = 48;
        _lastUpdate = now;
    }
    if (_status) [task cancel];
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    (void)session;
    (void)task;
    if (!_status && error) {
        _error = error;
        _status = transfer_error(error);
    }
    dispatch_semaphore_signal(_done);
}
@end

static NSInteger transfer(darwin_services *server, NSDictionary *record, NSString *path, NSDictionary *network,
                          bool (^progress)(uint64_t), NSError **error) {
    NSURL *url = [NSURL URLWithString:[record[@"__BaseURL"] stringByAppendingString:record[@"__RelativePath"]]];
    if (![url.scheme isEqual:@"https"]) return 49;
    SwiptermAssetTransfer *transfer = [SwiptermAssetTransfer new];
    transfer.size = [record[@"_DownloadSize"] unsignedLongLongValue];
    int fd = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return errno == ENOSPC ? 37 : 4;
    off_t offset = lseek(fd, 0, SEEK_END);
    if (offset < 0 || (uint64_t)offset > transfer.size) {
        close(fd);
        return 46;
    }
    transfer.file = fd;
    transfer.received = offset;
    if (transfer.received < transfer.size) {
        transfer.progress = progress;
        transfer.done = dispatch_semaphore_create(0);
        NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:url];
        if (offset) [request setValue:[NSString stringWithFormat:@"bytes=%lld-", offset] forHTTPHeaderField:@"Range"];
        NSURLSession *session = [NSURLSession sessionWithConfiguration:configuration(network) delegate:transfer delegateQueue:nil];
        run_transfer(server, path, [session dataTaskWithRequest:request], transfer.done);
        [session finishTasksAndInvalidate];
        *error = transfer.error;
    }
    close(fd);
    return transfer.status ?: (transfer.received == transfer.size ? 0 : 32);
}

static NSString *expansion_path(NSString *state, NSDictionary *record) {
    NSString *key = [record[@"_Measurement-SHA256"] base64EncodedStringWithOptions:0];
    key = [key stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
    return [state stringByAppendingPathComponent:[key stringByAppendingPathExtension:@"size"]];
}

static int asset_space(NSDictionary *record, NSString *state, NSString *identifier, uint64_t *shortfall, NSError **error) {
    uint64_t download = [record[@"_DownloadSize"] unsignedLongLongValue];
    uint64_t unpacked = [record[@"_UnarchivedSize"] unsignedLongLongValue];
    if (!download || !unpacked || [record[@"_Measurement-SHA256"] length] != 32) return EINVAL;
    NSString *partial = [state stringByAppendingPathComponent:[identifier stringByAppendingPathExtension:@"partial"]];
    struct stat file;
    if (!lstat(partial.fileSystemRepresentation, &file)) {
        if (!S_ISREG(file.st_mode) || file.st_size < 0) return EINVAL;
        if ((uint64_t)file.st_size <= download) download -= file.st_size;
    } else if (errno != ENOENT) return errno;
    NSString *path = expansion_path(state, record);
    uint64_t expanded = 0;
    if ([NSFileManager.defaultManager fileExistsAtPath:path]) {
        NSDictionary *measured = [NSDictionary dictionaryWithContentsOfURL:[NSURL fileURLWithPath:path] error:error];
        if (![measured[@"bytes"] isKindOfClass:NSNumber.class]) return EINVAL;
        expanded = [measured[@"bytes"] unsignedLongLongValue];
    }
    uint64_t total;
    if (__builtin_add_overflow(download, unpacked, &total) || __builtin_add_overflow(total, expanded, &total)) return EFBIG;
    return darwin_storage_space(state, total, shortfall, error);
}

// The download service owns the published asset. Directory stats and the data archive read
// the same guest metadata as the mounted filesystem, without changing host ownership.
static bool asset_metadata(darwin_container *container, NSString *directory, NSMutableDictionary *record, NSError **error) {
    NSArray *paths = [NSFileManager.defaultManager subpathsOfDirectoryAtPath:directory error:error];
    if (!paths) return false;
    for (NSString *path in [paths arrayByAddingObject:@""]) {
        NSString *file = path.length ? [directory stringByAppendingPathComponent:path] : directory;
        NSString *relative = [file substringFromIndex:strlen(container->data_path) + 1];
        uid_t owner;
        gid_t group;
        mode_t mode;
        int code = swipterm_darwin_data_get_attributes(container->data_path, relative.fileSystemRepresentation,
                                                       &owner, &group, &mode);
        if (!code && (owner != 242 || group)) {
            code = swipterm_darwin_data_set_attributes(container->data_path, relative.fileSystemRepresentation, 242, 0, mode);
        }
        if (code) {
            storage_failure(error, code);
            return false;
        }
    }
    if (!record[@"modified"]) record[@"modified"] = [NSDate date];
    double modified = [record[@"modified"] timeIntervalSinceReferenceDate];
    if (!record[@"installed"]) record[@"installed"] = [NSDate date];
    NSDate *installed = record[@"installed"];
    NSData *usage = [NSKeyedArchiver archivedDataWithRootObject:@(installed.timeIntervalSince1970)
                                          requiringSecureCoding:YES error:error];
    if (!usage) return false;
    // The two timestamps use different epochs. Component downloads have no originating GUI agent.
    const char quarantine[] = "0086;00000000;;";
    const char *path = directory.fileSystemRepresentation;
    if (setxattr(path, "com.apple.nsurlsessiond.szmodtime", &modified, sizeof(modified), 0, XATTR_NOFOLLOW) ||
        setxattr(path, "ClientUsage", usage.bytes, usage.length, 0, XATTR_NOFOLLOW) ||
        setxattr(path, "com.apple.quarantine", quarantine, sizeof(quarantine) - 1, 0, XATTR_NOFOLLOW)) {
        storage_failure(error, errno);
        return false;
    }
    return true;
}

static void save_identity(NSMutableDictionary *record, const struct stat *info) {
    record[@"inode"] = @(info->st_ino);
    record[@"size"] = @(info->st_size);
    record[@"mtime"] = @(info->st_mtimespec.tv_sec);
    record[@"nsec"] = @(info->st_mtimespec.tv_nsec);
}

static bool valid_component_path(NSString *path) {
    return [path isKindOfClass:NSString.class] && path.length && !path.isAbsolutePath &&
           ![path.pathComponents containsObject:@".."] && strlen(path.UTF8String) == [path lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
}

static bool remove_if_present(NSString *path, NSError **error) {
    struct stat st;
    if (!lstat(path.fileSystemRepresentation, &st)) {
        return [NSFileManager.defaultManager removeItemAtPath:path error:error];
    }
    if (errno == ENOENT) return true;
    if (error) storage_failure(error, errno);
    return false;
}

static int publish(NSString *from, NSString *to) {
    if (!renamex_np(from.fileSystemRepresentation, to.fileSystemRepresentation, RENAME_EXCL)) return 0;
    if (errno != EEXIST) return errno;
    return renamex_np(from.fileSystemRepresentation, to.fileSystemRepresentation, RENAME_SWAP) ? errno : 0;
}

static bool matches_receipt(NSDictionary *entry, NSString *receipt) {
    if (![entry isKindOfClass:NSDictionary.class] || ![entry[@"AssetType"] isKindOfClass:NSString.class]) return false;
    NSString *type = [entry[@"AssetType"] stringByReplacingOccurrencesOfString:@"." withString:@"_"];
    return [type isEqual:receipt.stringByDeletingLastPathComponent.lastPathComponent] &&
           [darwin_asset_identifier(entry) isEqual:receipt.lastPathComponent];
}

static bool same_file(NSDictionary *record, const struct stat *st) {
    return st->st_ino == [record[@"inode"] unsignedLongLongValue] && st->st_size == [record[@"size"] longLongValue] &&
           st->st_mtimespec.tv_sec == [record[@"mtime"] longLongValue] && st->st_mtimespec.tv_nsec == [record[@"nsec"] longValue];
}

static int check_directory(NSString *path) {
    int fd = open(path.fileSystemRepresentation, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY);
    if (fd < 0) return errno;
    close(fd);
    return 0;
}

// An exported data volume retains the signed image contents, but not APFS identities or expanded-file attributes.
NSDictionary *darwin_asset_record(darwin_container *container, NSString *receipt, NSString *asset, NSError **error) {
    if (check_directory(receipt)) return storage_failure(error, EAUTH);
    NSString *metadata = [receipt stringByAppendingPathComponent:@"Record.plist"];
    NSString *volume = [receipt stringByAppendingPathComponent:@"Volume"];
    NSDictionary *record = [NSDictionary dictionaryWithContentsOfFile:metadata];
    NSDictionary *component = record[@"component"];
    if (![component isKindOfClass:NSDictionary.class] || !matches_receipt(record[@"attributes"], receipt) ||
        !valid_component_path(component[@"image"]) || ![component[@"digest"] isKindOfClass:NSData.class] ||
        [component[@"digest"] length] != CC_SHA384_DIGEST_LENGTH) return storage_failure(error, EAUTH);
    NSString *image = [[asset stringByAppendingPathComponent:@"AssetData"] stringByAppendingPathComponent:component[@"image"]];
    struct stat st, directory;
    char resolved[PATH_MAX];
    if (!realpath(image.fileSystemRepresentation, resolved) || strcmp(resolved, image.fileSystemRepresentation) ||
        lstat(resolved, &st) || !S_ISREG(st.st_mode)) return storage_failure(error, EAUTH);
    bool current = same_file(record, &st) && !lstat(volume.fileSystemRepresentation, &directory) && S_ISDIR(directory.st_mode);
    if (current && record[@"installed"]) return record;
    NSMutableDictionary *updated = [record mutableCopy];
    if (!updated[@"installed"]) {
        if (lstat(metadata.fileSystemRepresentation, &directory)) return storage_failure(error, errno);
        updated[@"installed"] = [NSDate dateWithTimeIntervalSince1970:directory.st_mtimespec.tv_sec];
        updated[@"modified"] = updated[@"installed"];
    }
    if (current) {
        if (!asset_metadata(container, asset, updated, error) ||
            ![updated writeToURL:[NSURL fileURLWithPath:metadata] error:error]) return nil;
        return updated;
    }
    // Concurrent catalog queries can all encounter the same damaged image during a repair.
    // Remember only rejections, and only until the file or expected digest changes.
    static NSCache *rejected;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ rejected = [NSCache new]; });
    NSArray *stamp = @[@(st.st_dev), @(st.st_ino), @(st.st_size), @(st.st_ctimespec.tv_sec),
                       @(st.st_ctimespec.tv_nsec), component[@"digest"]];
    if ([[rejected objectForKey:image] isEqual:stamp]) return storage_failure(error, EAUTH);
    NSData *actual = darwin_component_digest(image, error);
    if (!actual) return nil;
    if (![actual isEqual:component[@"digest"]]) {
        [rejected setObject:stamp forKey:image];
        return storage_failure(error, EAUTH);
    }
    if (darwin_image_attached(container, volume)) return storage_failure(error, EBUSY);
    NSString *next = [receipt stringByAppendingPathComponent:@"Rebuild"];
    if (!remove_if_present(next, error)) return nil;
    int code = darwin_image_extract(container, image, next, nil, error);
    if (!code && !asset_metadata(container, asset, updated, error)) code = EIO;
    if (!code) code = publish(next, volume);
    if (code) {
        [NSFileManager.defaultManager removeItemAtPath:next error:NULL];
        if (!*error) storage_failure(error, code);
        return nil;
    }
    if (!remove_if_present(next, error)) return nil;
    save_identity(updated, &st);
    if (![updated writeToURL:[NSURL fileURLWithPath:metadata] error:error]) return nil;
    return updated;
}

static NSString *staging_path(NSString *directory, NSString *identifier) {
    NSString *staging = [directory.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"staging"];
    return [staging stringByAppendingPathComponent:[directory.lastPathComponent stringByAppendingPathExtension:identifier]];
}

// Only controller records identify paths eligible for recovery. No directory scan of guest-visible staging.
int darwin_assets_recover(darwin_container *container) {
    NSString *root = @(container->data_path);
    NSString *state = [root stringByAppendingPathComponent:ASSET_STATE];
    NSString *assets = [root stringByAppendingString:ASSET_ROOT];
    NSFileManager *manager = NSFileManager.defaultManager;
    NSError *error = nil;
    struct stat st;
    if (lstat(state.fileSystemRepresentation, &st)) return errno == ENOENT ? 0 : errno;
    if (!S_ISDIR(st.st_mode)) return ENOTDIR;
    NSArray *types = [manager contentsOfDirectoryAtPath:state error:&error];
    for (NSString *type in types) {
        NSString *group = [state stringByAppendingPathComponent:type];
        if (lstat(group.fileSystemRepresentation, &st)) return errno;
        if (!S_ISDIR(st.st_mode)) continue;
        NSString *directory = [assets stringByAppendingPathComponent:type];
        NSArray *names = [manager contentsOfDirectoryAtPath:group error:&error];
        if (!names) break;
        for (NSString *identifier in names) {
            NSString *receipt = [group stringByAppendingPathComponent:identifier];
            if (lstat(receipt.fileSystemRepresentation, &st)) {
                if (errno == ENOENT) continue;
                return errno;
            }
            if (!S_ISDIR(st.st_mode)) continue;
            NSDictionary *record = [NSDictionary dictionaryWithContentsOfFile:[receipt stringByAppendingPathComponent:@"Record.plist"]];
            NSDictionary *pending = [NSDictionary dictionaryWithContentsOfFile:[receipt stringByAppendingPathComponent:@"Install.plist"]];
            bool installing = matches_receipt(pending, receipt);
            bool installed = matches_receipt(record[@"attributes"], receipt);
            if (!installed && !installing) continue;
            NSString *target = [directory stringByAppendingPathComponent:[identifier stringByAppendingPathExtension:@"asset"]];
            NSString *data = [target stringByAppendingPathComponent:@"AssetData"];
            if (installing) {
                NSString *staging = staging_path(directory, identifier);
                int code = check_directory(staging.stringByDeletingLastPathComponent);
                if (code && code != ENOENT) return code;
                if (!code && !remove_if_present(staging, &error)) break;
            }
            int code = check_directory(data);
            if (code && code != ENOENT) return code;
            if (code == ENOENT || !installed) {
                if (!remove_if_present(receipt, &error)) break;
                continue;
            }
            if (!remove_if_present([receipt stringByAppendingPathComponent:@"Rebuild"], &error)) break;
            if (installing) {
                // Record.plist precedes the atomic publish. An older, damaged target may still occupy its path.
                NSString *name = record[@"component"][@"image"];
                if (!valid_component_path(name)) return EINVAL;
                NSString *image = [data stringByAppendingPathComponent:name];
                if (!lstat(image.fileSystemRepresentation, &st) && same_file(record, &st) &&
                    !remove_if_present([receipt stringByAppendingPathExtension:@"partial"], &error)) break;
                if (!remove_if_present([receipt stringByAppendingPathComponent:@"Install.plist"], &error)) break;
            }
        }
        if (error) break;
    }
    if (!error) return 0;
    darwin_log("asset recovery: %s\n", error.description.UTF8String);
    return [error.domain isEqual:NSPOSIXErrorDomain] ? (int)error.code : EIO;
}

static NSNumber *install_asset(darwin_container *container, NSDictionary *record, NSString *directory,
                               NSString *state, NSString *identifier, NSDictionary *network,
                               bool (^progress)(uint64_t), NSError **error) {
    NSFileManager *manager = NSFileManager.defaultManager;
    NSString *target = [directory stringByAppendingPathComponent:[identifier stringByAppendingString:@".asset"]];
    NSString *receipt = [state stringByAppendingPathComponent:identifier];
    NSString *metadata = [receipt stringByAppendingPathComponent:@"Record.plist"];
    NSString *partial = [receipt stringByAppendingPathExtension:@"partial"];
    NSString *staging = staging_path(directory, identifier);
    NSString *volume = [receipt stringByAppendingPathComponent:@"Volume"];
    @synchronized ((__bridge id)container->services->images) {
        if ([manager fileExistsAtPath:target]) {
            NSError *issue = nil;
            NSDictionary *current = darwin_asset_record(container, receipt, target, &issue);
            if (current) return remove_if_present(partial, error) ? @0 : @4;
            if (![issue.domain isEqual:NSPOSIXErrorDomain] || issue.code != EAUTH) {
                *error = issue;
                return issue.code == ENOSPC ? @37 : @4;
            }
            darwin_log("invalid asset %s, reinstalling\n", identifier.UTF8String);
        }
    }
    int space = asset_space(record, state, identifier, NULL, error);
    if (space) {
        if (!*error) storage_failure(error, space);
        return space == ENOSPC ? @37 : @4;
    }
    NSInteger status = transfer(container->services, record, partial, network, progress, error);
    if (status) {
        if (status == 46) [manager removeItemAtPath:partial error:NULL];
        return @(status);
    }
    @synchronized ((__bridge id)container->services->images) {
        if (darwin_image_attached(container, volume)) {
            storage_failure(error, EBUSY);
            return @4;
        }
        if (!remove_if_present(receipt, error) ||
            ![manager createDirectoryAtPath:receipt withIntermediateDirectories:NO attributes:nil error:error]) return @4;
        NSString *pending = [receipt stringByAppendingPathComponent:@"Install.plist"];
        int stage = check_directory(staging.stringByDeletingLastPathComponent);
        if (stage && stage != ENOENT) {
            storage_failure(error, stage);
            return @4;
        }
        if (![record writeToURL:[NSURL fileURLWithPath:pending] error:error] ||
            !remove_if_present(staging, error) ||
            ![manager createDirectoryAtPath:staging withIntermediateDirectories:YES attributes:nil error:error]) return @4;
        status = darwin_asset_extract(record, partial, staging);
        NSString *data = [staging stringByAppendingPathComponent:@"AssetData"];
        if (!status) {
            NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[staging stringByAppendingPathComponent:@"Info.plist"]];
            if (![info[@"CFBundleIdentifier"] isEqual:record[@"AssetType"]] || ![manager fileExistsAtPath:data]) status = 23;
        }
        NSDictionary *component = status ? nil : darwin_component_verify(data, error);
        if (!status && !component) status = 46;
        NSMutableDictionary *saved = [@{@"attributes":record} mutableCopy];
        if (!status && component.count) {
            NSString *image = [data stringByAppendingPathComponent:component[@"image"]];
            struct stat st;
            int code = lstat(image.fileSystemRepresentation, &st) ? errno : darwin_image_extract(container, image, volume,
                ^int(uint64_t bytes, NSError **issue) {
                    NSURL *url = [NSURL fileURLWithPath:expansion_path(state, record)];
                    return [@{@"bytes":@(bytes)} writeToURL:url error:issue] ? 0 : EIO;
                }, error);
            if (code) {
                if (!*error) storage_failure(error, code);
                status = code == ENOSPC ? 37 : 87;
            } else {
                saved[@"component"] = component;
                save_identity(saved, &st);
            }
        }
        if (!status && !asset_metadata(container, staging, saved, error)) status = 4;
        if (!status && ![saved writeToURL:[NSURL fileURLWithPath:metadata] error:error]) status = 4;
        if (!status) {
            int code = publish(staging, target);
            if (code) {
                storage_failure(error, code);
                status = code == ENOSPC ? 37 : 7;
            }
        }
        if (status) {
            if (status != 37) [manager removeItemAtPath:partial error:NULL];
            if (remove_if_present(staging, NULL)) [manager removeItemAtPath:receipt error:NULL];
            return @(status);
        }
        if (!remove_if_present(staging, error) || !remove_if_present(partial, error) ||
            !remove_if_present(pending, error)) return @4;
        return @0;
    }
}

static NSNumber *purge_asset(darwin_container *container, NSString *directory, NSString *receipt,
                             NSString *type, const darwin_cred *cred, NSError **error) {
    NSString *identifier = receipt.lastPathComponent;
    NSDictionary *record = [NSDictionary dictionaryWithContentsOfFile:[receipt stringByAppendingPathComponent:@"Record.plist"]];
    if (!record) {
        NSString *partial = [receipt stringByAppendingPathExtension:@"partial"];
        struct stat file;
        if (lstat(partial.fileSystemRepresentation, &file)) {
            if (errno == ENOENT) return @3;
            storage_failure(error, errno);
            return @4;
        }
        NSString *catalog = [receipt.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"Catalog.jwt"];
        NSDictionary *index = darwin_asset_catalog([NSData dataWithContentsOfFile:catalog], type);
        for (NSDictionary *entry in index[@"Assets"]) {
            if (matches_receipt(entry, receipt)) return remove_if_present(partial, error) ? @0 : @4;
        }
        storage_failure(error, EAUTH);
        return @4;
    }
    if (!matches_receipt(record[@"attributes"], receipt) || ![record[@"attributes"][@"AssetType"] isEqual:type]) {
        storage_failure(error, EAUTH);
        return @4;
    }
    NSString *asset = [directory stringByAppendingPathComponent:[identifier stringByAppendingPathExtension:@"asset"]];
    NSString *image = record[@"component"][@"image"];
    @synchronized ((__bridge id)container->services->images) {
        if (image) {
            if (!valid_component_path(image)) {
                storage_failure(error, EAUTH);
                return @4;
            }
            NSString *source = [[asset substringFromIndex:[@(container->data_path) length]] stringByAppendingPathComponent:@"AssetData"];
            source = [source stringByAppendingPathComponent:image];
            NSError *issue = nil;
            darwin_image_request(container, @{@"operation":@"eject", @"source":source, @"unmount":@YES}, cred, &issue);
            if (issue && !([issue.domain isEqual:NSPOSIXErrorDomain] && issue.code == ENODEV)) {
                *error = issue;
                return @4;
            }
        }
        for (NSString *path in @[asset, [receipt stringByAppendingPathExtension:@"partial"], receipt]) {
            if (!remove_if_present(path, error)) return @4;
        }
    }
    return @0;
}

id darwin_asset_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred,
                        bool (^progress)(uint64_t), NSError **error) {
    NSString *root = @(container->data_path);
    NSString *type = request[@"type"];
    if (![type isKindOfClass:NSString.class] || !type.length || [type containsString:@"/"] || strlen(type.UTF8String) != [type lengthOfBytesUsingEncoding:NSUTF8StringEncoding]) return nil;
    NSString *name = [type stringByReplacingOccurrencesOfString:@"." withString:@"_"];
    NSString *directory = [[root stringByAppendingString:ASSET_ROOT] stringByAppendingPathComponent:name];
    NSString *state = [[root stringByAppendingPathComponent:ASSET_STATE] stringByAppendingPathComponent:name];
    NSString *catalog = [directory stringByAppendingPathComponent:[name stringByAppendingString:@".xml"]];
    NSFileManager *manager = NSFileManager.defaultManager;
    NSString *op = request[@"operation"];
    NSString *original = [state stringByAppendingPathComponent:@"Catalog.jwt"];
    if ([op isEqual:@"asset.cancel"] || [op isEqual:@"asset.purge"]) {
        NSString *identifier = request[@"id"];
        if (![identifier isKindOfClass:NSString.class] || !identifier.length ||
            ![identifier isEqual:identifier.lastPathComponent] || [identifier isEqual:@"."] || [identifier isEqual:@".."] ||
            strlen(identifier.UTF8String) != [identifier lengthOfBytesUsingEncoding:NSUTF8StringEncoding]) {
            return storage_failure(error, EINVAL);
        }
        NSString *receipt = [state stringByAppendingPathComponent:identifier];
        bool cancelled = cancel_transfer(container->services, [receipt stringByAppendingPathExtension:@"partial"]);
        if ([op isEqual:@"asset.cancel"]) return cancelled ? @0 : @3;
        int lock = open(directory.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_EXLOCK | O_CLOEXEC | O_NOFOLLOW_ANY);
        if (lock < 0) {
            if (errno == ENOENT) return @3;
            storage_failure(error, errno);
            return @4;
        }
        NSNumber *result = purge_asset(container, directory, receipt, type, cred, error);
        close(lock);
        return result;
    }
    if ([op isEqual:@"asset.catalog"]) {
        if (![manager createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:error] ||
            ![manager createDirectoryAtPath:state withIntermediateDirectories:YES attributes:nil error:error]) return @4;
        return fetch_catalog(container->services, type, request, catalog, original, error);
    }
    NSDictionary *index = nil;
    if ([manager fileExistsAtPath:original]) {
        NSData *body = [NSData dataWithContentsOfFile:original options:0 error:error];
        if (!body) return nil;
        index = darwin_asset_catalog(body, type);
        if (!index) return storage_failure(error, EAUTH);
    } else if ([op isEqual:@"asset.download"]) {
        return storage_failure(error, ENOENT);
    }
    NSMutableDictionary *entries = [NSMutableDictionary dictionary];
    for (NSDictionary *item in index[@"Assets"]) {
        NSString *identifier = darwin_asset_identifier(item);
        if (!identifier) return nil;
        entries[identifier] = item;
    }
    if ([op isEqual:@"asset.space"]) {
        NSString *identifier = request[@"id"];
        NSDictionary *entry = entries[identifier];
        if (!entry) return storage_failure(error, ENOENT);
        uint64_t shortfall = 0;
        int code = asset_space(entry, state, identifier, &shortfall, error);
        if (code && code != ENOSPC) return storage_failure(error, code);
        return @(shortfall);
    }
    if ([op isEqual:@"asset.download"]) {
        NSString *identifier = request[@"id"];
        NSDictionary *entry = entries[identifier];
        if (!entry) return @36;
        int lock = open(directory.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_EXLOCK | O_CLOEXEC | O_NOFOLLOW_ANY);
        if (lock < 0) return @4;
        NSNumber *status = [manager createDirectoryAtPath:state withIntermediateDirectories:YES attributes:nil error:error] ?
            install_asset(container, entry, directory, state, identifier, request[@"network"], progress, error) : @4;
        close(lock);
        return status;
    }
    if (![op isEqual:@"asset.query"]) return nil;
    NSMutableDictionary *results = [NSMutableDictionary dictionary];
    if ([manager fileExistsAtPath:directory]) {
        NSArray *files = [manager contentsOfDirectoryAtPath:directory error:error];
        if (!files) return nil;
        for (NSString *file in files) {
            if (![file.pathExtension isEqual:@"asset"]) continue;
            NSString *path = [directory stringByAppendingPathComponent:file];
            NSString *key = file.stringByDeletingPathExtension;
            NSString *receipt = [state stringByAppendingPathComponent:key];
            NSError *issue = nil;
            NSDictionary *record;
            @synchronized ((__bridge id)container->services->images) {
                record = darwin_asset_record(container, receipt, path, &issue);
            }
            if (!record) {
                if ([issue.domain isEqual:NSPOSIXErrorDomain] && issue.code == EAUTH) {
                    darwin_log("invalid asset %s excluded from installed results\n", key.UTF8String);
                    continue;
                }
                *error = issue;
                return nil;
            }
            results[key] = @{@"attributes":record[@"attributes"], @"state":entries[key] ? @2 : @3};
        }
    }
    if (![request[@"installed"] boolValue]) {
        for (NSString *key in entries) {
            if (!results[key]) results[key] = @{@"attributes":entries[key], @"state":@1};
        }
    }
    return results;
}
