#import <DiskArbitration/DiskArbitration.h>
#import <Foundation/Foundation.h>
#include "swipterm.h"

// On macOS 26C60 DMNSError returns nil for every disk status.
SWIPTERM_EXPORT NSError *DMNSError(int) {
    return nil;
}

SWIPTERM_EXPORT
@interface DMManager : NSObject
@property(nonatomic) DASessionRef defaultDASession;
- (DADiskRef)copyDiskForMountPoint:(NSString *)path error:(int *)error CF_RETURNS_RETAINED;
@end

@implementation DMManager {
    id _session;
}

- (void)setDefaultDASession:(DASessionRef)session {
    _session = (__bridge id)session;
}

- (DASessionRef)defaultDASession {
    return (__bridge DASessionRef)_session;
}

- (DADiskRef)copyDiskForMountPoint:(NSString *)path error:(int *)error {
    id session = _session ?: CFBridgingRelease(DASessionCreate(NULL));
    NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
    DADiskRef disk = DADiskCreateFromVolumePath(NULL, (__bridge DASessionRef)session, (__bridge CFURLRef)url);
    // Disk Arbitration also accepts a directory inside a volume. DiskManagement requires the mount point.
    int status = disk ? 0 : -69878;
    if (disk) {
        NSDictionary *description = CFBridgingRelease(DADiskCopyDescription(disk));
        NSURL *mount = description[(__bridge NSString *)kDADiskDescriptionVolumePathKey];
        if (![mount.path.stringByStandardizingPath isEqualToString:url.path.stringByStandardizingPath]) {
            CFRelease(disk);
            disk = NULL;
            status = -69854;
        }
    }
    if (error) {
        *error = status;
    }
    return disk;
}
@end
