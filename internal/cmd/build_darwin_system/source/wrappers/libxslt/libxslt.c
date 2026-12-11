// Stylesheets and results by file name, which the host library opens as host paths.
#include <dlfcn.h>
#include <libxslt/transform.h>
#include <libxslt/xsltutils.h>
#include <string.h>

#include "swipterm.h"

#define HOST(name)                                                                                                     \
    ({                                                                                                                 \
        static typeof(&name) function;                                                                                 \
        if (function == nullptr) {                                                                                     \
            function = (typeof(&name))dlsym(dlopen("@host/usr/lib/libxslt.1.dylib", RTLD_LAZY), #name);               \
        }                                                                                                              \
        function;                                                                                                      \
    })

static const char *host_path(const char *name, const char *dash, char host[PATH_MAX]) {
    if (name == nullptr) {
        return name;
    }
    const char *path = strcmp(name, "-") == 0 ? dash : name;
    if (strncmp(path, "file://", 7) == 0) {
        path += 7;
        if (strncmp(path, "localhost/", 10) == 0) {
            path += 9;
        }
    } else if (strstr(path, "://") != nullptr) {
        return name;
    }
    return path[0] != '\0' && swipterm_path_to_host(path, host, true) ? host : name;
}

SWIPTERM_EXPORT xsltStylesheetPtr xsltParseStylesheetFile(const xmlChar *filename) {
    char host[PATH_MAX];
    return HOST(xsltParseStylesheetFile)((const xmlChar *)host_path((const char *)filename, "/dev/stdin", host));
}

SWIPTERM_EXPORT int xsltSaveResultToFilename(const char *URI, xmlDocPtr result, xsltStylesheetPtr style,
                                             int compression) {
    char host[PATH_MAX];
    return HOST(xsltSaveResultToFilename)(host_path(URI, "/dev/stdout", host), result, style, compression);
}

SWIPTERM_EXPORT int xsltRunStylesheetUser(xsltStylesheetPtr style, xmlDocPtr document, const char **params,
                                          const char *output, xmlSAXHandlerPtr SAX, xmlOutputBufferPtr IObuf,
                                          FILE *profile, xsltTransformContextPtr userCtxt) {
    char host[PATH_MAX];
    return HOST(xsltRunStylesheetUser)(style, document, params, host_path(output, "/dev/stdout", host), SAX, IObuf,
                                       profile, userCtxt);
}

SWIPTERM_EXPORT int xsltRunStylesheet(xsltStylesheetPtr style, xmlDocPtr document, const char **params,
                                      const char *output, xmlSAXHandlerPtr SAX, xmlOutputBufferPtr IObuf) {
    char host[PATH_MAX];
    return HOST(xsltRunStylesheet)(style, document, params, host_path(output, "/dev/stdout", host), SAX, IObuf);
}
