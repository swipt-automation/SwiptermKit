// Documents by file name. The host library reads and writes host paths, so file names and file: URLs that are guest
// paths become host paths on the way in, "-" the host path of the process's standard input or output, and base URIs
// guest paths again on the way out.
#include <dlfcn.h>
#include <libxml/HTMLparser.h>
#include <libxml/HTMLtree.h>
#include <libxml/catalog.h>
#include <libxml/parserInternals.h>
#include <libxml/relaxng.h>
#include <libxml/schematron.h>
#include <libxml/xmlIO.h>
#include <libxml/xmlreader.h>
#include <libxml/xmlsave.h>
#include <libxml/xmlschemas.h>
#include <libxml/xmlwriter.h>
#include <stdio.h>
#include <string.h>

#include "swipterm.h"

#define HOST(name)                                                                                                     \
    ({                                                                                                                 \
        static typeof(&name) function;                                                                                 \
        if (function == nullptr) {                                                                                     \
            function = (typeof(&name))dlsym(dlopen("@host/usr/lib/libxml2.2.dylib", RTLD_LAZY), #name);               \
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

#define IN(name) host_path(name, "/dev/stdin", host)
#define OUT(name) host_path(name, "/dev/stdout", host)

// An export of the host library with a file name among its arguments.
#define ENTRY(result, name, parameters, arguments)                                                                     \
    SWIPTERM_EXPORT result name parameters {                                                                           \
        char host[PATH_MAX];                                                                                           \
        return HOST(name) arguments;                                                                                   \
    }

ENTRY(xmlDocPtr, xmlReadFile, (const char *URL, const char *encoding, int options), (IN(URL), encoding, options))
ENTRY(xmlDocPtr, xmlParseFile, (const char *filename), (IN(filename)))
ENTRY(xmlDocPtr, xmlRecoverFile, (const char *filename), (IN(filename)))
ENTRY(xmlDocPtr, xmlCtxtReadFile, (xmlParserCtxtPtr context, const char *filename, const char *encoding, int options),
      (context, IN(filename), encoding, options))
ENTRY(xmlParserCtxtPtr, xmlCreateFileParserCtxt, (const char *filename), (IN(filename)))
ENTRY(xmlParserCtxtPtr, xmlCreateURLParserCtxt, (const char *filename, int options), (IN(filename), options))
ENTRY(xmlDocPtr, xmlSAXParseFile, (xmlSAXHandlerPtr sax, const char *filename, int recovery),
      (sax, IN(filename), recovery))
ENTRY(xmlDocPtr, xmlSAXParseFileWithData, (xmlSAXHandlerPtr sax, const char *filename, int recovery, void *data),
      (sax, IN(filename), recovery, data))
ENTRY(int, xmlSAXUserParseFile, (xmlSAXHandlerPtr sax, void *user_data, const char *filename),
      (sax, user_data, IN(filename)))
ENTRY(xmlDtdPtr, xmlParseDTD, (const xmlChar *ExternalID, const xmlChar *SystemID),
      (ExternalID, (const xmlChar *)IN((const char *)SystemID)))
ENTRY(xmlDtdPtr, xmlSAXParseDTD, (xmlSAXHandlerPtr sax, const xmlChar *ExternalID, const xmlChar *SystemID),
      (sax, ExternalID, (const xmlChar *)IN((const char *)SystemID)))
ENTRY(xmlParserInputPtr, xmlNewInputFromFile, (xmlParserCtxtPtr context, const char *filename),
      (context, IN(filename)))
ENTRY(xmlParserInputBufferPtr, xmlParserInputBufferCreateFilename, (const char *URI, xmlCharEncoding encoding),
      (IN(URI), encoding))
ENTRY(int, xmlCheckFilename, (const char *path), (IN(path)))
ENTRY(void *, xmlFileOpen, (const char *filename), (IN(filename)))

ENTRY(htmlDocPtr, htmlReadFile, (const char *URL, const char *encoding, int options), (IN(URL), encoding, options))
ENTRY(htmlDocPtr, htmlParseFile, (const char *filename, const char *encoding), (IN(filename), encoding))
ENTRY(htmlDocPtr, htmlCtxtReadFile, (htmlParserCtxtPtr context, const char *filename, const char *encoding, int options),
      (context, IN(filename), encoding, options))
ENTRY(htmlDocPtr, htmlSAXParseFile,
      (const char *filename, const char *encoding, htmlSAXHandlerPtr sax, void *userData),
      (IN(filename), encoding, sax, userData))
ENTRY(htmlParserCtxtPtr, htmlCreateFileParserCtxt, (const char *filename, const char *encoding),
      (IN(filename), encoding))
ENTRY(int, htmlSaveFile, (const char *filename, xmlDocPtr document), (OUT(filename), document))
ENTRY(int, htmlSaveFileEnc, (const char *filename, xmlDocPtr document, const char *encoding),
      (OUT(filename), document, encoding))
ENTRY(int, htmlSaveFileFormat, (const char *filename, xmlDocPtr document, const char *encoding, int format),
      (OUT(filename), document, encoding, format))

ENTRY(xmlTextReaderPtr, xmlReaderForFile, (const char *filename, const char *encoding, int options),
      (IN(filename), encoding, options))
ENTRY(xmlTextReaderPtr, xmlNewTextReaderFilename, (const char *URI), (IN(URI)))
ENTRY(int, xmlReaderNewFile, (xmlTextReaderPtr reader, const char *filename, const char *encoding, int options),
      (reader, IN(filename), encoding, options))
ENTRY(int, xmlTextReaderRelaxNGValidate, (xmlTextReaderPtr reader, const char *rng), (reader, IN(rng)))
ENTRY(int, xmlTextReaderSchemaValidate, (xmlTextReaderPtr reader, const char *xsd), (reader, IN(xsd)))
ENTRY(xmlTextWriterPtr, xmlNewTextWriterFilename, (const char *uri, int compression), (OUT(uri), compression))

ENTRY(int, xmlSaveFile, (const char *filename, xmlDocPtr document), (OUT(filename), document))
ENTRY(int, xmlSaveFileEnc, (const char *filename, xmlDocPtr document, const char *encoding),
      (OUT(filename), document, encoding))
ENTRY(int, xmlSaveFormatFile, (const char *filename, xmlDocPtr document, int format), (OUT(filename), document, format))
ENTRY(int, xmlSaveFormatFileEnc, (const char *filename, xmlDocPtr document, const char *encoding, int format),
      (OUT(filename), document, encoding, format))
ENTRY(xmlSaveCtxtPtr, xmlSaveToFilename, (const char *filename, const char *encoding, int options),
      (OUT(filename), encoding, options))
ENTRY(xmlOutputBufferPtr, xmlOutputBufferCreateFilename,
      (const char *URI, xmlCharEncodingHandlerPtr encoder, int compression), (OUT(URI), encoder, compression))

ENTRY(xmlSchemaParserCtxtPtr, xmlSchemaNewParserCtxt, (const char *URL), (IN(URL)))
ENTRY(int, xmlSchemaValidateFile, (xmlSchemaValidCtxtPtr context, const char *filename, int options),
      (context, IN(filename), options))
ENTRY(xmlRelaxNGParserCtxtPtr, xmlRelaxNGNewParserCtxt, (const char *URL), (IN(URL)))
ENTRY(xmlSchematronParserCtxtPtr, xmlSchematronNewParserCtxt, (const char *URL), (IN(URL)))

ENTRY(int, xmlLoadCatalog, (const char *filename), (IN(filename)))
ENTRY(xmlCatalogPtr, xmlLoadACatalog, (const char *filename), (IN(filename)))
ENTRY(xmlCatalogPtr, xmlLoadSGMLSuperCatalog, (const char *filename), (IN(filename)))
ENTRY(xmlDocPtr, xmlParseCatalogFile, (const char *filename), (IN(filename)))

// A list of catalog files separated by colons.
SWIPTERM_EXPORT void xmlLoadCatalogs(const char *paths) {
    if (paths == nullptr) {
        HOST(xmlLoadCatalogs)(paths);
        return;
    }
    char list[PATH_MAX * 8] = "";
    size_t length = 0;
    for (const char *cursor = paths; *cursor != '\0';) {
        size_t size = strcspn(cursor, ":");
        char path[PATH_MAX];
        char host[PATH_MAX];
        snprintf(path, sizeof(path), "%.*s", (int)size, cursor);
        length += (size_t)snprintf(list + length, sizeof(list) - length, "%s%s", length == 0 ? "" : ":", IN(path));
        length = length < sizeof(list) ? length : sizeof(list) - 1;
        cursor += size + (cursor[size] == ':');
    }
    HOST(xmlLoadCatalogs)(list);
}

// MARK: - Base URIs

static xmlChar *guest_uri(xmlChar *uri) {
    if (uri == nullptr || uri[0] != '/') {
        return uri;
    }
    char guest[PATH_MAX];
    swipterm_path_to_guest((const char *)uri, guest);
    if (strcmp(guest, (const char *)uri) == 0) {
        return uri;
    }
    xmlFree(uri);
    return xmlStrdup((const xmlChar *)guest);
}

SWIPTERM_EXPORT xmlChar *xmlNodeGetBase(const xmlDoc *document, const xmlNode *node) {
    return guest_uri(HOST(xmlNodeGetBase)(document, node));
}

SWIPTERM_EXPORT xmlChar *xmlTextReaderBaseUri(xmlTextReaderPtr reader) {
    return guest_uri(HOST(xmlTextReaderBaseUri)(reader));
}

SWIPTERM_EXPORT const xmlChar *xmlTextReaderConstBaseUri(xmlTextReaderPtr reader) {
    const xmlChar *uri = HOST(xmlTextReaderConstBaseUri)(reader);
    if (uri == nullptr || uri[0] != '/') {
        return uri;
    }
    char guest[PATH_MAX];
    swipterm_path_to_guest((const char *)uri, guest);
    return strcmp(guest, (const char *)uri) == 0 ? uri : xmlTextReaderConstString(reader, (const xmlChar *)guest);
}
