// File streams, whose host implementations open host paths: these take guest paths to host paths.
#include <climits>
#include <dlfcn.h>
#include <string>

#include "swipterm.h"

#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"

namespace {

// The host library's function `symbol`, as Mach-O names it.
template <typename Function> Function original(const char *symbol) {
    static void *library = dlopen("@host/usr/lib/libc++.1.dylib", RTLD_LAZY | RTLD_LOCAL);
    return reinterpret_cast<Function>(dlsym(library, symbol + 1));
}

const char *host_path(const char *path, bool follow, char host[PATH_MAX]) {
    return path[0] != '\0' && swipterm_path_to_host(path, host, follow) ? host : path;
}

} // namespace

// An export of the host library that this library defines as `name`, reaching the host library's implementation
// through name_original().
#define ENTRY(result, name, symbol, ...)                                                                               \
    extern "C" SWIPTERM_EXPORT result name(__VA_ARGS__) __asm__(symbol);                                               \
    static auto name##_original() {                                                                                    \
        static auto function = original<decltype(&name)>(symbol);                                                      \
        return function;                                                                                               \
    }                                                                                                                  \
    result name(__VA_ARGS__)

ENTRY(void *, filebuf_open, "__ZNSt3__113basic_filebufIcNS_11char_traitsIcEEE4openEPKcj", void *buffer,
      const char *path, unsigned mode) {
    char host[PATH_MAX];
    return filebuf_open_original()(buffer, host_path(path, true, host), mode);
}

ENTRY(void, ifstream_open, "__ZNSt3__114basic_ifstreamIcNS_11char_traitsIcEEE4openEPKcj", void *stream,
      const char *path, unsigned mode) {
    char host[PATH_MAX];
    ifstream_open_original()(stream, host_path(path, true, host), mode);
}

ENTRY(void, ofstream_open, "__ZNSt3__114basic_ofstreamIcNS_11char_traitsIcEEE4openEPKcj", void *stream,
      const char *path, unsigned mode) {
    char host[PATH_MAX];
    ofstream_open_original()(stream, host_path(path, true, host), mode);
}

ENTRY(void, ifstream_open_string,
      "__ZNSt3__114basic_ifstreamIcNS_11char_traitsIcEEE4openERKNS_12basic_stringIcS2_NS_9allocatorIcEEEEj",
      void *stream, const std::string &path, unsigned mode) {
    char host[PATH_MAX];
    ifstream_open_string_original()(stream, host_path(path.c_str(), true, host), mode);
}

ENTRY(void, ofstream_open_string,
      "__ZNSt3__114basic_ofstreamIcNS_11char_traitsIcEEE4openERKNS_12basic_stringIcS2_NS_9allocatorIcEEEEj",
      void *stream, const std::string &path, unsigned mode) {
    char host[PATH_MAX];
    ofstream_open_string_original()(stream, host_path(path.c_str(), true, host), mode);
}
