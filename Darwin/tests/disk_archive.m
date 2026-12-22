#import "darwin_storage.h"
#include <errno.h>
#include <stdio.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 4) return 2;
        darwin_container container = {.runner_path = argv[1]};
        NSString *volume = @(argv[3]);
        int code = darwin_image_extract(&container, @(argv[2]), volume);
        printf("%s: %d (%s)\n", argv[2], code, strerror(code));
        return code == ENOTSUP && ![NSFileManager.defaultManager fileExistsAtPath:volume] ? 0 : 1;
    }
}
