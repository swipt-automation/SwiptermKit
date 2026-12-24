#include "darwin_signer.h"
#include "runner/loader/macho.h"
#include "shared/log.h"
#include "signer/macho.h"

#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "%s:%d: %s (errno %d)\n", __FILE__, __LINE__, #condition, errno);                          \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static const uint64_t unlimited = UINT64_MAX;

// The runner's descriptor and path translation, which its Mach-O reader refers to.
bool darwin_fd_visible(int fd) {
    return fd >= 0;
}

int shim_open(const char *path, int flags, ...) {
    return open(path, flags);
}

static int run(const char *format, ...) {
    char command[4096];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(command, sizeof(command), format, arguments);
    va_end(arguments);
    int status = system(command);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static struct stat status_of(int fd) {
    struct stat status;
    CHECK(fstat(fd, &status) == 0);
    return status;
}

static int verify(const char *path) {
    return run("codesign --verify --strict --verbose=4 '%s'", path);
}

static bool untrusted_issuer;

// Lets codesign judge the signatures that the kernel refuses for their test certificate.
int test_register(int fd, char **error_message) {
    char path[PATH_MAX];
    int error = darwin_macho_register(fd, nullptr);
    if (error != EPERM || untrusted_issuer) {
        return error == EPERM ? 0 : error;
    }
    CHECK(fcntl(fd, F_GETPATH, path) == 0);
    if (run("codesign --verify --strict '%s' 2>/dev/null", path) == 0) {
        return 0;
    }
    darwin_set_error(error_message, "invalid signature");
    return EPERM;
}

static int import(const char *path, const char *password, const char *team, darwin_signer **signer) {
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    size_t size = (size_t)status_of(fd).st_size;
    void *bytes = malloc(size);
    CHECK(read(fd, bytes, size) == (ssize_t)size);
    close(fd);
    char *message = nullptr;
    int error = darwin_signer_import(bytes, size, password, team, signer, &message);
    CHECK((error == 0) == (message == nullptr));
    if (message != nullptr) {
        printf("  %s: %s\n", path, message);
    }
    free(message);
    free(bytes);
    return error;
}

static darwin_signed_cache *create_cache(uint64_t capacity, const darwin_signer *signer) {
    darwin_signed_cache *cache = nullptr;
    CHECK(run("rm -rf cache && mkdir cache") == 0);
    CHECK(darwin_signed_cache_create("cache", capacity, signer, &cache, nullptr) == 0);
    return cache;
}

static int open_signed(darwin_signed_cache *cache, const char *path, char signed_path[PATH_MAX]) {
    int source = open(path, O_RDONLY);
    CHECK(source >= 0);
    int fd = -1;
    uint8_t digest[32] = {};
    char *message = nullptr;
    int error = darwin_signed_cache_open(cache, source, 0, 0, &fd, digest, &message);
    if (error != 0) {
        fprintf(stderr, "%s: %d %s\n", path, error, message);
    }
    CHECK(error == 0);
    close(source);
    CHECK(fcntl(fd, F_GETPATH, signed_path) == 0);
    return fd;
}

static off_t private_size(int fd) {
    struct attrlist attributes = {.bitmapcount = ATTR_BIT_MAP_COUNT, .forkattr = ATTR_CMNEXT_PRIVATESIZE};

    struct __attribute__((packed)) {
        uint32_t length;
        off_t size;
    } result;

    CHECK(fgetattrlist(fd, &attributes, &result, sizeof(result), FSOPT_ATTR_CMN_EXTENDED) == 0);
    return result.size;
}

static void test_import(void) {
    puts("import");
    darwin_signer *signer = nullptr;
    CHECK(import("test.p12", "wrong", "ABCDE12345", &signer) == EAUTH);
    CHECK(import("test.p12", "secret", "OTHERTEAM1", &signer) == EPERM);
    CHECK(import("incomplete.p12", "secret", "ABCDE12345", &signer) == EINVAL);
    CHECK(import("info.plist", "secret", "ABCDE12345", &signer) == EINVAL);
}

static bool contains_certificate(int fd, const char *name) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), CERTIFICATES "/%s.cer", name);
    int certificate = open(path, O_RDONLY);
    CHECK(certificate >= 0);
    size_t size = (size_t)status_of(certificate).st_size, file_size = (size_t)status_of(fd).st_size;
    void *bytes = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, certificate, 0);
    void *file = mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(bytes != MAP_FAILED && file != MAP_FAILED);
    bool found = memmem(file, file_size, bytes, size) != nullptr;
    munmap(file, file_size);
    munmap(bytes, size);
    close(certificate);
    return found;
}

static void test_apple_chain(const char *generation, const char *root) {
    printf("apple chain %s\n", generation);
    char path[PATH_MAX], signed_path[PATH_MAX];
    snprintf(path, sizeof(path), "%s.p12", generation);
    darwin_signer *signer = nullptr;
    CHECK(import(path, "secret", "ABCDE12345", &signer) == 0);
    darwin_signed_cache *cache = create_cache(unlimited, signer);
    int fd = open_signed(cache, "thin", signed_path);
    char intermediate[PATH_MAX];
    snprintf(intermediate, sizeof(intermediate), "AppleWWDRCA%s", generation);
    CHECK(contains_certificate(fd, intermediate) && contains_certificate(fd, root));
    CHECK(!contains_certificate(fd, "AppleWWDRCAG4"));
    close(fd);
    darwin_signed_cache_destroy(cache);
    darwin_signer_free(signer);
}

static uint32_t file_type(int fd) {
    struct mach_header_64 header;
    CHECK(pread(fd, &header, sizeof(header), 0) == sizeof(header));
    CHECK(header.magic == MH_MAGIC_64);
    return header.filetype;
}

static void test_formats(const darwin_signer *signer) {
    puts("formats");
    darwin_signed_cache *cache = create_cache(unlimited, signer);

    static const struct {
        const char *path;
        uint32_t type;
    } files[] = {{"thin", MH_BUNDLE},
                 {"universal", MH_BUNDLE},
                 {"arm64e", MH_BUNDLE},
                 {"unsigned", MH_BUNDLE},
                 {"library.dylib", MH_DYLIB}};

    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        char signed_path[PATH_MAX];
        int fd = open_signed(cache, files[i].path, signed_path);
        CHECK(file_type(fd) == files[i].type);
        CHECK(verify(signed_path) == 0);
        close(fd);
    }
    // The slice of the universal file has the same content as the thin file.
    char thin[PATH_MAX], universal[PATH_MAX];
    close(open_signed(cache, "thin", thin));
    close(open_signed(cache, "universal", universal));
    CHECK(strcmp(thin, universal) == 0);
    CHECK(run("codesign -dvvv '%s' 2>&1 | grep -q 'CodeDirectory v=20400 .*flags=0x0(none) hashes=[0-9]*+1 '", thin) ==
          0);
    CHECK(run("codesign -dvvv '%s' 2>&1 | grep -q 'TeamIdentifier=ABCDE12345'", thin) == 0);

    int source = open("x86_64", O_RDONLY), fd = -1;
    CHECK(darwin_signed_cache_open(cache, -1, 0, 0, &fd, nullptr, nullptr) == EBADF);
    CHECK(darwin_signed_cache_open(cache, source, 0, 0, &fd, nullptr, nullptr) == ENOEXEC);
    close(source);
    source = open("thin", O_RDONLY);
    CHECK(darwin_signed_cache_open(cache, source, 0, (size_t)status_of(source).st_size + 1, &fd, nullptr, nullptr) ==
          EINVAL);
    close(source);
    CHECK(run("test $(ls -A cache | wc -l) -eq 4") == 0);
    darwin_signed_cache_destroy(cache);
}

static void test_clone(const darwin_signer *signer) {
    puts("clone");
    darwin_signed_cache *cache = create_cache(unlimited, signer);
    char signed_path[PATH_MAX];
    int fd = open_signed(cache, "large", signed_path);
    CHECK(verify(signed_path) == 0);
    struct linkedit_data_command signature = {};
    struct mach_header_64 *header = mmap(nullptr, DARWIN_PAGE_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(header != MAP_FAILED);
    for (darwin_commands commands = darwin_image_commands(header); darwin_next_command(&commands);) {
        if (commands.command->cmd == LC_CODE_SIGNATURE) {
            memcpy(&signature, commands.command, sizeof(signature));
        }
    }
    off_t exclusive = private_size(fd);
    printf("  size %lld, signature %u, exclusive %lld\n", status_of(fd).st_size, signature.datasize, exclusive);
    CHECK(signature.dataoff % 16 == 0 && exclusive > 0 && exclusive <= (off_t)signature.datasize + 64 * 1024);
    munmap(header, DARWIN_PAGE_SIZE);
    close(fd);
    darwin_signed_cache_destroy(cache);
}

static void test_other_volume(const darwin_signer *signer) {
    puts("other volume");
    CHECK(run("hdiutil create -quiet -size 16m -fs HFS+ -volname SignerTest volume.dmg && mkdir -p volume && "
              "hdiutil attach -quiet -nobrowse -mountpoint volume volume.dmg && cp thin volume/thin") == 0);
    darwin_signed_cache *cache = create_cache(unlimited, signer);
    char signed_path[PATH_MAX];
    close(open_signed(cache, "volume/thin", signed_path));
    CHECK(verify(signed_path) == 0);
    darwin_signed_cache_destroy(cache);
    CHECK(run("hdiutil detach -quiet volume") == 0);
}

static void flip_byte(const char *path, off_t offset) {
    uint8_t byte;
    CHECK(chmod(path, 0600) == 0);
    int fd = open(path, O_RDWR);
    CHECK(fd >= 0 && pread(fd, &byte, 1, offset) == 1);
    byte ^= 0xff;
    CHECK(pwrite(fd, &byte, 1, offset) == 1);
    close(fd);
}

static void test_tampering(const darwin_signer *signer) {
    puts("tampering");
    darwin_signed_cache *cache = create_cache(unlimited, signer);
    char signed_path[PATH_MAX];
    close(open_signed(cache, "thin", signed_path));
    CHECK(run("cp '%s' tampered", signed_path) == 0 && verify("tampered") == 0);
    flip_byte("tampered", 8192);
    CHECK(verify("tampered") != 0);

    // A copy whose signature the kernel rejects is replaced.
    CHECK(
        run("cp '%s' broken && chmod 600 broken && printf '\\0\\0\\0\\0' | dd of=broken bs=1 conv=notrunc 2>/dev/null "
            "seek=$(otool -l broken | awk '/LC_CODE_SIGNATURE/{f=1} f&&/dataoff/{print $2; exit}') && "
            "rm -f '%s' && cp broken '%s'",
            signed_path, signed_path, signed_path) == 0);
    CHECK(verify(signed_path) != 0);
    close(open_signed(cache, "thin", signed_path));
    CHECK(verify(signed_path) == 0);
    darwin_signed_cache_destroy(cache);
}

static void test_cache(const darwin_signer *signer) {
    puts("cache");
    darwin_signed_cache *cache = create_cache(unlimited, signer);
    char first[PATH_MAX], second[PATH_MAX];
    CHECK(run("cp thin program") == 0);
    int fd = open_signed(cache, "program", first);
    ino_t inode = status_of(fd).st_ino;
    close(fd);
    fd = open_signed(cache, "program", second);
    CHECK(status_of(fd).st_ino == inode);
    close(fd);

    // A changed file with the same inode gets another copy.
    CHECK(run("cat unsigned > program") == 0);
    close(open_signed(cache, "program", second));
    CHECK(strcmp(first, second) != 0 && verify(second) == 0);

    // Copies outlast the cache object.
    darwin_signed_cache_destroy(cache);
    CHECK(run("touch cache/staging.0") == 0);
    CHECK(darwin_signed_cache_create("cache", unlimited, signer, &cache, nullptr) == 0);
    CHECK(access("cache/staging.0", F_OK) != 0);
    fd = open_signed(cache, "thin", first);
    CHECK(status_of(fd).st_ino == inode);
    close(fd);
    darwin_signed_cache_destroy(cache);
}

static void test_eviction(const darwin_signer *signer) {
    puts("eviction");
    char thin[PATH_MAX], arm64e[PATH_MAX], library[PATH_MAX];
    darwin_signed_cache *cache = create_cache(unlimited, signer);
    uint64_t capacity = 0;
    const char *files[] = {"thin", "arm64e", "library.dylib"};
    for (size_t i = 0; i < 3; ++i) {
        int fd = open_signed(cache, files[i], thin);
        capacity += (uint64_t)status_of(fd).st_size;
        close(fd);
    }
    darwin_signed_cache_destroy(cache);

    cache = create_cache(capacity - 1, signer);
    close(open_signed(cache, "thin", thin));
    int evicted = open_signed(cache, "arm64e", arm64e);
    close(open_signed(cache, "thin", thin));
    close(open_signed(cache, "library.dylib", library));
    CHECK(access(thin, F_OK) == 0 && access(arm64e, F_OK) != 0 && access(library, F_OK) == 0);
    CHECK(file_type(evicted) == MH_BUNDLE);
    close(evicted);
    darwin_signed_cache_destroy(cache);
}

typedef struct {
    darwin_signed_cache *cache;
    ino_t inode;
} request;

static void *open_concurrently(void *context) {
    request *item = context;
    char signed_path[PATH_MAX];
    int fd = open_signed(item->cache, "large", signed_path);
    item->inode = status_of(fd).st_ino;
    close(fd);
    return nullptr;
}

static void test_concurrency(const darwin_signer *signer) {
    puts("concurrency");

    enum { THREADS = 16 };

    pthread_t threads[THREADS];
    request requests[THREADS];
    darwin_signed_cache *cache = create_cache(unlimited, signer);
    for (size_t i = 0; i < THREADS; ++i) {
        requests[i] = (request){.cache = cache};
        CHECK(pthread_create(&threads[i], nullptr, open_concurrently, &requests[i]) == 0);
    }
    for (size_t i = 0; i < THREADS; ++i) {
        pthread_join(threads[i], nullptr);
        CHECK(requests[i].inode == requests[0].inode);
    }
    CHECK(run("test $(ls -A cache | wc -l) -eq 1") == 0);
    darwin_signed_cache_destroy(cache);
}

static int prepare_bundle(const darwin_image *image, int source_fd, darwin_mapping *out, char **error_message) {
    CHECK(source_fd >= 0 && image->path == nullptr);
    *out = (darwin_mapping){.fd = open("bundle", O_RDONLY)};
    return darwin_macho_register(out->fd, error_message);
}

static int prepare_denied(const darwin_image *, int, darwin_mapping *, char **error_message) {
    darwin_set_error(error_message, "denied");
    return EACCES;
}

static void map_and_run(const char *path, uint32_t mapped_type) {
    int fd = open(path, O_RDONLY);
    darwin_image *image = calloc(1, sizeof(*image));
    CHECK(darwin_image_read(image, fd) == 0);
    char *message = nullptr;
    int error = darwin_image_map(image, fd, &message);
    CHECK(error == 0 && message == nullptr);
    struct stat status = status_of(fd);
    CHECK(image->dev == status.st_dev && image->ino == status.st_ino && image->header->filetype == MH_EXECUTE);
    CHECK(((const struct mach_header_64 *)image->base)->filetype == mapped_type);
    int (*entry)(void) = (void *)(image->base + image->entry_offset);
    CHECK(entry() == 42);
    munmap((void *)image->base, image->size);
    munmap(image->file, image->file_size);
    free(image);
    close(fd);
}

static void test_kernel(const darwin_signer *signer) {
    puts("kernel");
    darwin_signed_cache *cache = create_cache(unlimited, signer);
    char signed_path[PATH_MAX];
    int fd = open_signed(cache, "thin", signed_path);
    char *message = nullptr;
    CHECK(darwin_macho_register(fd, &message) == EPERM && strstr(message, "F_") != nullptr);
    printf("  %s\n", message);
    free(message);
    message = nullptr;
    close(fd);
    // The kernel accepts the transformed file with an ad-hoc signature.
    CHECK(run("rm -f bundle && cp '%s' bundle && chmod 600 bundle && codesign --force --sign - bundle", signed_path) ==
          0);
    fd = open("bundle", O_RDONLY);
    CHECK(file_type(fd) == MH_BUNDLE && darwin_macho_register(fd, nullptr) == 0);
    close(fd);
    darwin_signed_cache_destroy(cache);

    map_and_run("thin", MH_EXECUTE);
    map_and_run("universal", MH_EXECUTE);
    darwin_mapping_prepare = prepare_bundle;
    map_and_run("thin", MH_BUNDLE);
    map_and_run("universal", MH_BUNDLE);
    darwin_mapping_prepare = prepare_denied;
    fd = open("thin", O_RDONLY);
    darwin_image image = {};
    CHECK(darwin_image_read(&image, fd) == 0 && darwin_image_map(&image, fd, &message) == EACCES);
    CHECK(strcmp(message, "denied") == 0);
    free(message);
    munmap(image.file, image.file_size);
    close(fd);
    darwin_mapping_prepare = nullptr;
}

int main(int argc, char **argv) {
    CHECK(argc == 2 && chdir(argv[1]) == 0);
    setvbuf(stdout, nullptr, _IONBF, 0);
    test_import();
    untrusted_issuer = true;
    test_apple_chain("G3", "AppleRootCA");
    test_apple_chain("G6", "AppleRootCA-G3");
    untrusted_issuer = false;
    darwin_signer *signer = nullptr;
    CHECK(import("test.p12", "secret", "ABCDE12345", &signer) == 0);
    test_formats(signer);
    test_clone(signer);
    test_other_volume(signer);
    test_tampering(signer);
    test_cache(signer);
    test_eviction(signer);
    test_concurrency(signer);
    test_kernel(signer);
    darwin_signer_free(signer);
    puts("ok");
    return 0;
}
