#import "control/storage/storage.h"
#include "shared/log.h"
#import <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/xattr.h>

static NSDictionary *read_plist(NSString *directory, NSString *name) {
    return [NSDictionary dictionaryWithContentsOfFile:[directory stringByAppendingPathComponent:name]];
}

static NSString *expansion_path(NSString *state, NSDictionary *record) {
    NSString *key = [record[@"_Measurement-SHA256"] base64EncodedStringWithOptions:0];
    key = [key stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
    return [state stringByAppendingPathComponent:[key stringByAppendingPathExtension:@"size"]];
}

static int asset_space(NSDictionary *record, NSString *state, NSString *identifier, uint64_t *shortfall,
                       NSError **error) {
    uint64_t download = [record[@"_DownloadSize"] unsignedLongLongValue];
    uint64_t unpacked = [record[@"_UnarchivedSize"] unsignedLongLongValue];
    if (!download || !unpacked || [record[@"_Measurement-SHA256"] length] != 32) {
        return EINVAL;
    }
    NSString *partial = [state stringByAppendingPathComponent:[identifier stringByAppendingPathExtension:@"partial"]];
    struct stat file;
    if (!lstat(partial.fileSystemRepresentation, &file)) {
        if (!S_ISREG(file.st_mode) || file.st_size < 0) {
            return EINVAL;
        }
        if ((uint64_t)file.st_size <= download) {
            download -= file.st_size;
        }
    } else if (errno != ENOENT) {
        return errno;
    }
    NSString *path = expansion_path(state, record);
    uint64_t expanded = 0;
    if ([NSFileManager.defaultManager fileExistsAtPath:path]) {
        NSDictionary *measured = [NSDictionary dictionaryWithContentsOfURL:[NSURL fileURLWithPath:path] error:error];
        if (![measured[@"bytes"] isKindOfClass:NSNumber.class]) {
            return EINVAL;
        }
        expanded = [measured[@"bytes"] unsignedLongLongValue];
    }
    uint64_t total;
    if (__builtin_add_overflow(download, unpacked, &total) || __builtin_add_overflow(total, expanded, &total)) {
        return EFBIG;
    }
    return darwin_storage_space(state, total, shortfall, error);
}

static const uid_t nsurlsessiond = 242;

static bool asset_metadata(darwin_container *container, NSString *directory, NSMutableDictionary *record,
                           NSError **error) {
    NSArray *paths = [NSFileManager.defaultManager subpathsOfDirectoryAtPath:directory error:error];
    if (!paths) {
        return false;
    }
    for (NSString *path in [paths arrayByAddingObject:@""]) {
        NSString *file = path.length ? [directory stringByAppendingPathComponent:path] : directory;
        NSString *relative = [file substringFromIndex:strlen(container->data_path) + 1];
        uid_t owner;
        gid_t group;
        mode_t mode;
        int code = swipterm_darwin_data_get_attributes(container->data_path, relative.fileSystemRepresentation, &owner,
                                                       &group, &mode);
        if (!code && (owner != nsurlsessiond || group)) {
            code = swipterm_darwin_data_set_attributes(container->data_path, relative.fileSystemRepresentation,
                                                       nsurlsessiond, 0, mode);
        }
        if (code) {
            storage_failure(error, code);
            return false;
        }
    }
    if (!record[@"modified"]) {
        record[@"modified"] = [NSDate date];
    }
    double modified = [record[@"modified"] timeIntervalSinceReferenceDate];
    if (!record[@"installed"]) {
        record[@"installed"] = [NSDate date];
    }
    NSDate *installed = record[@"installed"];
    NSData *usage = [NSKeyedArchiver archivedDataWithRootObject:@(installed.timeIntervalSince1970)
                                          requiringSecureCoding:YES
                                                          error:error];
    if (!usage) {
        return false;
    }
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
    return darwin_storage_string(path) && !path.isAbsolutePath && ![path.pathComponents containsObject:@".."];
}

static bool remove_if_present(NSString *path, NSError **error) {
    struct stat st;
    if (!lstat(path.fileSystemRepresentation, &st)) {
        return [NSFileManager.defaultManager removeItemAtPath:path error:error];
    }
    if (errno == ENOENT) {
        return true;
    }
    if (error) {
        storage_failure(error, errno);
    }
    return false;
}

static int publish(NSString *from, NSString *to) {
    if (!renamex_np(from.fileSystemRepresentation, to.fileSystemRepresentation, RENAME_EXCL)) {
        return 0;
    }
    if (errno != EEXIST) {
        return errno;
    }
    return renamex_np(from.fileSystemRepresentation, to.fileSystemRepresentation, RENAME_SWAP) ? errno : 0;
}

static bool matches_receipt(NSDictionary *entry, NSString *receipt) {
    if (![entry isKindOfClass:NSDictionary.class] || ![entry[@"AssetType"] isKindOfClass:NSString.class]) {
        return false;
    }
    NSString *type = [entry[@"AssetType"] stringByReplacingOccurrencesOfString:@"." withString:@"_"];
    return [type isEqual:receipt.stringByDeletingLastPathComponent.lastPathComponent] &&
           [darwin_asset_identifier(entry) isEqual:receipt.lastPathComponent];
}

static bool same_file(NSDictionary *record, const struct stat *st) {
    return st->st_ino == [record[@"inode"] unsignedLongLongValue] && st->st_size == [record[@"size"] longLongValue] &&
           st->st_mtimespec.tv_sec == [record[@"mtime"] longLongValue] &&
           st->st_mtimespec.tv_nsec == [record[@"nsec"] longValue];
}

static int check_directory(NSString *path) {
    int fd = open(path.fileSystemRepresentation, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY);
    if (fd < 0) {
        return errno;
    }
    close(fd);
    return 0;
}

NSDictionary *darwin_asset_record(darwin_container *container, NSString *receipt, NSString *asset, NSError **error) {
    if (check_directory(receipt)) {
        return storage_failure(error, EAUTH);
    }
    NSString *metadata = [receipt stringByAppendingPathComponent:@"Record.plist"];
    NSString *volume = [receipt stringByAppendingPathComponent:@"Volume"];
    NSDictionary *record = [NSDictionary dictionaryWithContentsOfFile:metadata];
    NSDictionary *component = record[@"component"];
    if (![component isKindOfClass:NSDictionary.class] || !matches_receipt(record[@"attributes"], receipt) ||
        !valid_component_path(component[@"image"]) || ![component[@"digest"] isKindOfClass:NSData.class] ||
        [component[@"digest"] length] != CC_SHA384_DIGEST_LENGTH) {
        return storage_failure(error, EAUTH);
    }
    NSString *data = [asset stringByAppendingPathComponent:@"AssetData"];
    NSString *image = [data stringByAppendingPathComponent:component[@"image"]];
    struct stat st, directory;
    char resolved[PATH_MAX];
    if (!realpath(image.fileSystemRepresentation, resolved) || strcmp(resolved, image.fileSystemRepresentation) ||
        lstat(resolved, &st) || !S_ISREG(st.st_mode)) {
        return storage_failure(error, EAUTH);
    }
    bool current =
        same_file(record, &st) && !lstat(volume.fileSystemRepresentation, &directory) && S_ISDIR(directory.st_mode);
    if (current && record[@"installed"]) {
        return record;
    }
    NSMutableDictionary *updated = [record mutableCopy];
    if (!updated[@"installed"]) {
        if (lstat(metadata.fileSystemRepresentation, &directory)) {
            return storage_failure(error, errno);
        }
        updated[@"installed"] = [NSDate dateWithTimeIntervalSince1970:directory.st_mtimespec.tv_sec];
        updated[@"modified"] = updated[@"installed"];
    }
    if (current) {
        if (!asset_metadata(container, asset, updated, error) || ![updated writeToURL:[NSURL fileURLWithPath:metadata]
                                                                                error:error]) {
            return nil;
        }
        return updated;
    }
    static NSCache *rejected;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ rejected = [NSCache new]; });
    NSArray *stamp = @[
        @(st.st_dev), @(st.st_ino), @(st.st_size), @(st.st_ctimespec.tv_sec), @(st.st_ctimespec.tv_nsec),
        component[@"digest"]
    ];
    if ([[rejected objectForKey:image] isEqual:stamp]) {
        return storage_failure(error, EAUTH);
    }
    NSData *actual = darwin_component_digest(image, error);
    if (!actual) {
        return nil;
    }
    if (![actual isEqual:component[@"digest"]]) {
        [rejected setObject:stamp forKey:image];
        return storage_failure(error, EAUTH);
    }
    if (darwin_image_attached(container, volume)) {
        return storage_failure(error, EBUSY);
    }
    NSString *next = [receipt stringByAppendingPathComponent:@"Rebuild"];
    if (!remove_if_present(next, error)) {
        return nil;
    }
    int code = darwin_image_extract(container, image, next, nil, error);
    if (!code && !asset_metadata(container, asset, updated, error)) {
        code = EIO;
    }
    if (!code) {
        code = publish(next, volume);
    }
    if (code) {
        [NSFileManager.defaultManager removeItemAtPath:next error:NULL];
        if (!*error) {
            storage_failure(error, code);
        }
        return nil;
    }
    if (!remove_if_present(next, error)) {
        return nil;
    }
    save_identity(updated, &st);
    if (![updated writeToURL:[NSURL fileURLWithPath:metadata] error:error]) {
        return nil;
    }
    return updated;
}

static NSString *staging_path(NSString *directory, NSString *identifier) {
    NSString *staging = [directory.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"staging"];
    NSString *name = [directory.lastPathComponent stringByAppendingPathExtension:identifier];
    return [staging stringByAppendingPathComponent:name];
}

int darwin_assets_recover(darwin_container *container) {
    NSString *root = @(container->data_path);
    NSString *state = [root stringByAppendingPathComponent:ASSET_STATE];
    NSString *assets = [root stringByAppendingString:ASSET_ROOT];
    NSFileManager *manager = NSFileManager.defaultManager;
    NSError *error = nil;
    struct stat st;
    if (lstat(state.fileSystemRepresentation, &st)) {
        return errno == ENOENT ? 0 : errno;
    }
    if (!S_ISDIR(st.st_mode)) {
        return ENOTDIR;
    }
    NSArray *types = [manager contentsOfDirectoryAtPath:state error:&error];
    for (NSString *type in types) {
        NSString *group = [state stringByAppendingPathComponent:type];
        if (lstat(group.fileSystemRepresentation, &st)) {
            return errno;
        }
        if (!S_ISDIR(st.st_mode)) {
            continue;
        }
        NSString *directory = [assets stringByAppendingPathComponent:type];
        NSArray *names = [manager contentsOfDirectoryAtPath:group error:&error];
        if (!names) {
            break;
        }
        for (NSString *identifier in names) {
            NSString *receipt = [group stringByAppendingPathComponent:identifier];
            if (lstat(receipt.fileSystemRepresentation, &st)) {
                if (errno == ENOENT) {
                    continue;
                }
                return errno;
            }
            if (!S_ISDIR(st.st_mode)) {
                continue;
            }
            NSDictionary *record = read_plist(receipt, @"Record.plist");
            NSDictionary *pending = read_plist(receipt, @"Install.plist");
            bool installing = matches_receipt(pending, receipt);
            bool installed = matches_receipt(record[@"attributes"], receipt);
            if (!installed && !installing) {
                continue;
            }
            NSString *name = [identifier stringByAppendingPathExtension:@"asset"];
            NSString *target = [directory stringByAppendingPathComponent:name];
            NSString *data = [target stringByAppendingPathComponent:@"AssetData"];
            if (installing) {
                NSString *staging = staging_path(directory, identifier);
                int code = check_directory(staging.stringByDeletingLastPathComponent);
                if (code && code != ENOENT) {
                    return code;
                }
                if (!code && !remove_if_present(staging, &error)) {
                    break;
                }
            }
            int code = check_directory(data);
            if (code && code != ENOENT) {
                return code;
            }
            if (code == ENOENT || !installed) {
                if (!remove_if_present(receipt, &error)) {
                    break;
                }
                continue;
            }
            if (!remove_if_present([receipt stringByAppendingPathComponent:@"Rebuild"], &error)) {
                break;
            }
            if (installing) {
                NSString *path = record[@"component"][@"image"];
                if (!valid_component_path(path)) {
                    return EINVAL;
                }
                NSString *image = [data stringByAppendingPathComponent:path];
                if (!lstat(image.fileSystemRepresentation, &st) && same_file(record, &st) &&
                    !remove_if_present([receipt stringByAppendingPathExtension:@"partial"], &error)) {
                    break;
                }
                if (!remove_if_present([receipt stringByAppendingPathComponent:@"Install.plist"], &error)) {
                    break;
                }
            }
        }
        if (error) {
            break;
        }
    }
    if (!error) {
        return 0;
    }
    darwin_log("asset recovery: %s\n", error.description.UTF8String);
    return [error.domain isEqual:NSPOSIXErrorDomain] ? (int)error.code : EIO;
}

static asset_status install_asset(darwin_container *container, NSDictionary *record, NSString *directory,
                                  NSString *state, NSString *identifier, NSDictionary *network,
                                  bool (^progress)(uint64_t), NSError **error) {
    NSFileManager *manager = NSFileManager.defaultManager;
    NSString *target = [directory stringByAppendingPathComponent:[identifier stringByAppendingString:@".asset"]];
    NSString *receipt = [state stringByAppendingPathComponent:identifier];
    NSString *metadata = [receipt stringByAppendingPathComponent:@"Record.plist"];
    NSString *partial = [receipt stringByAppendingPathExtension:@"partial"];
    NSString *staging = staging_path(directory, identifier);
    NSString *volume = [receipt stringByAppendingPathComponent:@"Volume"];
    @synchronized(storage_images(container)) {
        if ([manager fileExistsAtPath:target]) {
            NSError *issue = nil;
            NSDictionary *current = darwin_asset_record(container, receipt, target, &issue);
            if (current) {
                return remove_if_present(partial, error) ? ASSET_OK : ASSET_IO_ERROR;
            }
            if (![issue.domain isEqual:NSPOSIXErrorDomain] || issue.code != EAUTH) {
                *error = issue;
                return issue.code == ENOSPC ? ASSET_NO_SPACE : ASSET_IO_ERROR;
            }
            darwin_log("invalid asset %s, reinstalling\n", identifier.UTF8String);
        }
    }
    int space = asset_space(record, state, identifier, NULL, error);
    if (space) {
        if (!*error) {
            storage_failure(error, space);
        }
        return space == ENOSPC ? ASSET_NO_SPACE : ASSET_IO_ERROR;
    }
    asset_status status = darwin_asset_transfer(container->services, record, partial, network, progress, error);
    if (status) {
        if (status == ASSET_CORRUPT) {
            [manager removeItemAtPath:partial error:NULL];
        }
        return status;
    }
    @synchronized(storage_images(container)) {
        if (darwin_image_attached(container, volume)) {
            storage_failure(error, EBUSY);
            return ASSET_IO_ERROR;
        }
        if (!remove_if_present(receipt, error) || ![manager createDirectoryAtPath:receipt
                                                      withIntermediateDirectories:NO
                                                                       attributes:nil
                                                                            error:error]) {
            return ASSET_IO_ERROR;
        }
        NSString *pending = [receipt stringByAppendingPathComponent:@"Install.plist"];
        int stage = check_directory(staging.stringByDeletingLastPathComponent);
        if (stage && stage != ENOENT) {
            storage_failure(error, stage);
            return ASSET_IO_ERROR;
        }
        if (![record writeToURL:[NSURL fileURLWithPath:pending] error:error] || !remove_if_present(staging, error) ||
            ![manager createDirectoryAtPath:staging withIntermediateDirectories:YES attributes:nil error:error]) {
            return ASSET_IO_ERROR;
        }
        status = darwin_asset_extract(record, partial, staging);
        NSString *data = [staging stringByAppendingPathComponent:@"AssetData"];
        if (!status) {
            NSDictionary *info = read_plist(staging, @"Info.plist");
            if (![info[@"CFBundleIdentifier"] isEqual:record[@"AssetType"]] || ![manager fileExistsAtPath:data]) {
                status = ASSET_BAD_FORMAT;
            }
        }
        NSDictionary *component = status ? nil : darwin_component_verify(data, error);
        if (!status && !component) {
            status = ASSET_CORRUPT;
        }
        NSMutableDictionary *saved = [@{@"attributes" : record} mutableCopy];
        if (!status && component.count) {
            NSString *image = [data stringByAppendingPathComponent:component[@"image"]];
            struct stat st;
            int (^measured)(uint64_t, NSError **) = ^int(uint64_t bytes, NSError **issue) {
                NSURL *url = [NSURL fileURLWithPath:expansion_path(state, record)];
                return [@{@"bytes" : @(bytes)} writeToURL:url error:issue] ? 0 : EIO;
            };
            int code = lstat(image.fileSystemRepresentation, &st)
                           ? errno
                           : darwin_image_extract(container, image, volume, measured, error);
            if (code) {
                if (!*error) {
                    storage_failure(error, code);
                }
                status = code == ENOSPC ? ASSET_NO_SPACE : ASSET_EXTRACT_FAILED;
            } else {
                saved[@"component"] = component;
                save_identity(saved, &st);
            }
        }
        if (!status && !asset_metadata(container, staging, saved, error)) {
            status = ASSET_IO_ERROR;
        }
        if (!status && ![saved writeToURL:[NSURL fileURLWithPath:metadata] error:error]) {
            status = ASSET_IO_ERROR;
        }
        if (!status) {
            int code = publish(staging, target);
            if (code) {
                storage_failure(error, code);
                status = code == ENOSPC ? ASSET_NO_SPACE : ASSET_PUBLISH_FAILED;
            }
        }
        if (status) {
            if (status != ASSET_NO_SPACE) {
                [manager removeItemAtPath:partial error:NULL];
            }
            if (remove_if_present(staging, NULL)) {
                [manager removeItemAtPath:receipt error:NULL];
            }
            return status;
        }
        if (!remove_if_present(staging, error) || !remove_if_present(partial, error) ||
            !remove_if_present(pending, error)) {
            return ASSET_IO_ERROR;
        }
        return ASSET_OK;
    }
}

static asset_status purge_asset(darwin_container *container, NSString *directory, NSString *receipt, NSString *type,
                                const darwin_cred *cred, NSError **error) {
    NSString *identifier = receipt.lastPathComponent;
    NSDictionary *record = read_plist(receipt, @"Record.plist");
    if (!record) {
        NSString *partial = [receipt stringByAppendingPathExtension:@"partial"];
        struct stat file;
        if (lstat(partial.fileSystemRepresentation, &file)) {
            if (errno == ENOENT) {
                return ASSET_ABSENT;
            }
            storage_failure(error, errno);
            return ASSET_IO_ERROR;
        }
        NSString *catalog = [receipt.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"Catalog.jwt"];
        NSDictionary *index = darwin_asset_catalog([NSData dataWithContentsOfFile:catalog], type);
        for (NSDictionary *entry in index[@"Assets"]) {
            if (matches_receipt(entry, receipt)) {
                return remove_if_present(partial, error) ? ASSET_OK : ASSET_IO_ERROR;
            }
        }
        storage_failure(error, EAUTH);
        return ASSET_IO_ERROR;
    }
    if (!matches_receipt(record[@"attributes"], receipt) || ![record[@"attributes"][@"AssetType"] isEqual:type]) {
        storage_failure(error, EAUTH);
        return ASSET_IO_ERROR;
    }
    NSString *asset = [directory stringByAppendingPathComponent:[identifier stringByAppendingPathExtension:@"asset"]];
    NSString *image = record[@"component"][@"image"];
    @synchronized(storage_images(container)) {
        if (image) {
            if (!valid_component_path(image)) {
                storage_failure(error, EAUTH);
                return ASSET_IO_ERROR;
            }
            NSString *guest = [asset substringFromIndex:[@(container->data_path) length]];
            NSString *data = [guest stringByAppendingPathComponent:@"AssetData"];
            NSString *source = [data stringByAppendingPathComponent:image];
            NSError *issue = nil;
            darwin_image_request(
                container,
                @{@"operation" : @"eject",
                  @"source" : source,
                  @"unmount" : @YES},
                cred, &issue);
            if (issue && !([issue.domain isEqual:NSPOSIXErrorDomain] && issue.code == ENODEV)) {
                *error = issue;
                return ASSET_IO_ERROR;
            }
        }
        for (NSString *path in @[ asset, [receipt stringByAppendingPathExtension:@"partial"], receipt ]) {
            if (!remove_if_present(path, error)) {
                return ASSET_IO_ERROR;
            }
        }
    }
    return ASSET_OK;
}

static NSDictionary *catalog_entries(NSString *catalog, NSString *type, NSError **error) {
    NSMutableDictionary *entries = [NSMutableDictionary dictionary];
    if (![NSFileManager.defaultManager fileExistsAtPath:catalog]) {
        return entries;
    }
    NSData *data = [NSData dataWithContentsOfFile:catalog options:0 error:error];
    if (!data) {
        return nil;
    }
    NSDictionary *index = darwin_asset_catalog(data, type);
    if (!index) {
        return storage_failure(error, EAUTH);
    }
    for (NSDictionary *item in index[@"Assets"]) {
        NSString *identifier = darwin_asset_identifier(item);
        if (!identifier) {
            return nil;
        }
        entries[identifier] = item;
    }
    return entries;
}

static NSDictionary *query_assets(darwin_container *container, NSString *directory, NSString *state,
                                  NSDictionary *entries, bool installed, NSError **error) {
    NSMutableDictionary *results = [NSMutableDictionary dictionary];
    NSFileManager *manager = NSFileManager.defaultManager;
    NSArray *files = @[];
    if ([manager fileExistsAtPath:directory]) {
        files = [manager contentsOfDirectoryAtPath:directory error:error];
        if (!files) {
            return nil;
        }
    }
    for (NSString *file in files) {
        if (![file.pathExtension isEqual:@"asset"]) {
            continue;
        }
        NSString *identifier = file.stringByDeletingPathExtension;
        NSError *issue = nil;
        NSDictionary *record;
        @synchronized(storage_images(container)) {
            record = darwin_asset_record(container, [state stringByAppendingPathComponent:identifier],
                                         [directory stringByAppendingPathComponent:file], &issue);
        }
        if (record) {
            results[identifier] = @{@"attributes" : record[@"attributes"], @"state" : entries[identifier] ? @2 : @3};
        } else if ([issue.domain isEqual:NSPOSIXErrorDomain] && issue.code == EAUTH) {
            darwin_log("invalid asset %s excluded from installed results\n", identifier.UTF8String);
        } else {
            *error = issue;
            return nil;
        }
    }
    for (NSString *identifier in installed ? @{} : entries) {
        if (!results[identifier]) {
            results[identifier] = @{@"attributes" : entries[identifier], @"state" : @1};
        }
    }
    return results;
}

static int lock_directory(NSString *directory) {
    return open(directory.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_EXLOCK | O_CLOEXEC | O_NOFOLLOW_ANY);
}

id darwin_asset_request(darwin_container *container, NSDictionary *request, const darwin_cred *cred,
                        bool (^progress)(uint64_t), NSError **error) {
    NSString *type = request[@"type"];
    if (!darwin_storage_name(type)) {
        return storage_failure(error, EINVAL);
    }
    NSString *root = @(container->data_path);
    NSString *name = [type stringByReplacingOccurrencesOfString:@"." withString:@"_"];
    NSString *directory = [[root stringByAppendingString:ASSET_ROOT] stringByAppendingPathComponent:name];
    NSString *state = [[root stringByAppendingPathComponent:ASSET_STATE] stringByAppendingPathComponent:name];
    NSString *catalog = [state stringByAppendingPathComponent:@"Catalog.jwt"];
    NSFileManager *manager = NSFileManager.defaultManager;
    NSString *op = request[@"operation"];
    NSString *identifier = request[@"id"];
    if ([op isEqual:@"asset.cancel"] || [op isEqual:@"asset.purge"]) {
        if (!darwin_storage_name(identifier)) {
            return storage_failure(error, EINVAL);
        }
        NSString *receipt = [state stringByAppendingPathComponent:identifier];
        bool cancelled =
            darwin_transfer_cancel(container->services, [receipt stringByAppendingPathExtension:@"partial"]);
        if ([op isEqual:@"asset.cancel"]) {
            return @(cancelled ? ASSET_OK : ASSET_ABSENT);
        }
        int lock = lock_directory(directory);
        if (lock < 0) {
            if (errno == ENOENT) {
                return @(ASSET_ABSENT);
            }
            storage_failure(error, errno);
            return @(ASSET_IO_ERROR);
        }
        asset_status status = purge_asset(container, directory, receipt, type, cred, error);
        close(lock);
        return @(status);
    }
    if ([op isEqual:@"asset.catalog"]) {
        if (![manager createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil error:error] ||
            ![manager createDirectoryAtPath:state withIntermediateDirectories:YES attributes:nil error:error]) {
            return @(ASSET_IO_ERROR);
        }
        NSString *list = [directory stringByAppendingPathComponent:[name stringByAppendingString:@".xml"]];
        return @(darwin_catalog_fetch(container->services, type, request, list, catalog, error));
    }
    if ([op isEqual:@"asset.download"] && ![manager fileExistsAtPath:catalog]) {
        return storage_failure(error, ENOENT);
    }
    NSDictionary *entries = catalog_entries(catalog, type, error);
    if (!entries) {
        return nil;
    }
    if ([op isEqual:@"asset.query"]) {
        return query_assets(container, directory, state, entries, [request[@"installed"] boolValue], error);
    }
    NSDictionary *entry = entries[identifier];
    if ([op isEqual:@"asset.space"]) {
        if (!entry) {
            return storage_failure(error, ENOENT);
        }
        uint64_t shortfall = 0;
        int code = asset_space(entry, state, identifier, &shortfall, error);
        return code && code != ENOSPC ? storage_failure(error, code) : @(shortfall);
    }
    if ([op isEqual:@"asset.download"]) {
        if (!entry) {
            return @(ASSET_NOT_IN_CATALOG);
        }
        int lock = lock_directory(directory);
        if (lock < 0) {
            return @(ASSET_IO_ERROR);
        }
        asset_status status = ASSET_IO_ERROR;
        if ([manager createDirectoryAtPath:state withIntermediateDirectories:YES attributes:nil error:error]) {
            status =
                install_asset(container, entry, directory, state, identifier, request[@"network"], progress, error);
        }
        close(lock);
        return @(status);
    }
    return storage_failure(error, ENOTSUP);
}
