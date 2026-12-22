#include "LibSwiptermDarwin.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static const char name[] = "com.swipterm.metadata";
static const uint8_t tmp_v1[] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 3, 0, 0};
static const uint8_t users[] = {0, 0, 0, 0, 80, 0, 0, 0, 0xed, 1, 0, 0};

static void check(const void *bytes, size_t size, uid_t owner, gid_t group, mode_t permissions) {
    assert(setxattr("dir", name, bytes, size, 0, 0) == 0);
    for (int i = 0; i < 3; ++i) {
        uid_t uid;
        gid_t gid;
        mode_t mode;
        assert(swipterm_darwin_data_get_attributes(".", "dir", &uid, &gid, &mode) == 0);
        assert(uid == owner && gid == group && mode == (S_IFDIR | permissions));
    }
    uint8_t actual[32];
    assert(getxattr("dir", name, actual, sizeof(actual), 0, 0) == (ssize_t)size);
    assert(memcmp(actual, bytes, size) == 0);
}

int main(void) {
    umask(0);
    assert(mkdir("dir", 0777) == 0);
    assert(swipterm_darwin_data_set_attributes(".", "dir", 0, 80, 0755) == 0);
    uint8_t actual[32];
    assert(getxattr("dir", name, actual, sizeof(actual), 0, 0) == (ssize_t)sizeof(users));
    assert(memcmp(actual, users, sizeof(users)) == 0);
    check(users, sizeof(users), 0, 80, 0755);
    check(tmp_v1, sizeof(tmp_v1), 0, 0, 01777);
    uint8_t unknown[sizeof(tmp_v1)];
    memcpy(unknown, tmp_v1, sizeof(unknown));
    unknown[0] = 2;
    check(unknown, sizeof(unknown), 501, 20, 0755);
    check(users, sizeof(users) - 1, 501, 20, 0755);
    check((uint8_t[20]){}, 20, 501, 20, 0755);
    check(tmp_v1, sizeof(tmp_v1), 0, 0, 01777);
}
