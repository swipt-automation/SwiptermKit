#import "darwin_storage.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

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

static NSNumber *fetch_catalog(NSString *type, NSDictionary *request, NSString *path, NSString *original, NSError **error) {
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
    [[session dataTaskWithRequest:post completionHandler:^(NSData *data, NSURLResponse *response, NSError *issue) {
        status = [(NSHTTPURLResponse *)response statusCode];
        body = data;
        failure = issue;
        dispatch_semaphore_signal(done);
    }] resume];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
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

static NSInteger transfer(NSDictionary *record, NSString *path, NSDictionary *network, bool (^progress)(uint64_t), NSError **error) {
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
        [[session dataTaskWithRequest:request] resume];
        dispatch_semaphore_wait(transfer.done, DISPATCH_TIME_FOREVER);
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

static NSNumber *install_asset(darwin_container *container, NSDictionary *record, NSString *directory,
                               NSString *state, NSString *identifier, NSDictionary *network,
                               bool (^progress)(uint64_t), NSError **error) {
    NSFileManager *manager = NSFileManager.defaultManager;
    NSString *target = [directory stringByAppendingPathComponent:[identifier stringByAppendingString:@".asset"]];
    NSString *receipt = [state stringByAppendingPathComponent:identifier];
    NSString *metadata = [receipt stringByAppendingPathComponent:@"Record.plist"];
    if ([manager fileExistsAtPath:target]) {
        return [manager fileExistsAtPath:[target stringByAppendingPathComponent:@"AssetData"]] &&
               [manager fileExistsAtPath:metadata] ? @0 : @23;
    }
    NSString *partial = [receipt stringByAppendingString:@".partial"];
    NSString *staging = [[directory.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"staging"]
        stringByAppendingPathComponent:[directory.lastPathComponent stringByAppendingPathExtension:identifier]];
    for (NSString *path in @[staging, receipt]) {
        if ([manager fileExistsAtPath:path] && ![manager removeItemAtPath:path error:error]) return @4;
    }
    int space = asset_space(record, state, identifier, NULL, error);
    if (space) {
        if (!*error) storage_failure(error, space);
        return space == ENOSPC ? @37 : @4;
    }
    NSInteger status = transfer(record, partial, network, progress, error);
    if (status) {
        if (status == 46) [manager removeItemAtPath:partial error:NULL];
        return @(status);
    }
    if (![manager createDirectoryAtPath:staging withIntermediateDirectories:YES attributes:nil error:error]) return @4;
    status = darwin_asset_extract(record, partial, staging);
    NSString *data = [staging stringByAppendingPathComponent:@"AssetData"];
    if (!status) {
        NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[staging stringByAppendingPathComponent:@"Info.plist"]];
        if (![info[@"CFBundleIdentifier"] isEqual:record[@"AssetType"]] || ![manager fileExistsAtPath:data]) status = 23;
    }
    NSDictionary *component = status ? nil : darwin_component_verify(data, error);
    if (!status && !component) status = 46;
    if (!status && ![manager createDirectoryAtPath:receipt withIntermediateDirectories:NO attributes:nil error:error]) status = 4;
    NSMutableDictionary *saved = [@{@"attributes":record} mutableCopy];
    if (!status && component.count) {
        NSString *image = [data stringByAppendingPathComponent:component[@"image"]];
        NSString *directory = [receipt stringByAppendingPathComponent:@"Volume"];
        struct stat st;
        int code = lstat(image.fileSystemRepresentation, &st) ? errno : darwin_image_extract(container, image, directory,
            ^int(uint64_t bytes, NSError **issue) {
                NSURL *url = [NSURL fileURLWithPath:expansion_path(state, record)];
                return [@{@"bytes":@(bytes)} writeToURL:url error:issue] ? 0 : EIO;
            }, error);
        if (code) {
            if (!*error) storage_failure(error, code);
            status = code == ENOSPC ? 37 : 87;
        } else {
            saved[@"component"] = component;
            saved[@"inode"] = @(st.st_ino);
            saved[@"size"] = @(st.st_size);
            saved[@"mtime"] = @(st.st_mtimespec.tv_sec);
            saved[@"nsec"] = @(st.st_mtimespec.tv_nsec);
        }
    }
    if (status != 37 && ![manager removeItemAtPath:partial error:status ? NULL : error] && !status) status = 4;
    if (!status && ![saved writeToURL:[NSURL fileURLWithPath:metadata] error:error]) status = 4;
    if (!status && ![manager moveItemAtPath:staging toPath:target error:error]) status = 7;
    if (status) {
        [manager removeItemAtPath:staging error:NULL];
        [manager removeItemAtPath:receipt error:NULL];
    }
    return @(status);
}

id darwin_asset_request(darwin_container *container, NSDictionary *request, bool (^progress)(uint64_t), NSError **error) {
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
    if ([op isEqual:@"asset.catalog"]) {
        if (![manager createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:error] ||
            ![manager createDirectoryAtPath:state withIntermediateDirectories:YES attributes:nil error:error]) return @4;
        return fetch_catalog(type, request, catalog, original, error);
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
        int lock = open(directory.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_EXLOCK | O_CLOEXEC);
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
            NSDictionary *record = [NSDictionary dictionaryWithContentsOfFile:[receipt stringByAppendingPathComponent:@"Record.plist"]][@"attributes"];
            if (!record || ![manager fileExistsAtPath:[path stringByAppendingPathComponent:@"AssetData"]]) return nil;
            results[key] = @{@"attributes":record, @"state":entries[key] ? @2 : @3};
        }
    }
    if (![request[@"installed"] boolValue]) {
        for (NSString *key in entries) {
            if (!results[key]) results[key] = @{@"attributes":entries[key], @"state":@1};
        }
    }
    return results;
}
