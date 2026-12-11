#import <TargetConditionals.h>

#if !TARGET_OS_OSX

#include "darwin_internal.h"

#import <Foundation/Foundation.h>
#include <libxml/HTMLparser.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

typedef NS_ENUM(NSUInteger, NSXMLNodeKind) {
    NSXMLInvalidKind = 0,
    NSXMLDocumentKind,
    NSXMLElementKind,
    NSXMLAttributeKind,
    NSXMLNamespaceKind,
    NSXMLProcessingInstructionKind,
    NSXMLCommentKind,
    NSXMLTextKind,
    NSXMLDTDKind,
    NSXMLEntityDeclarationKind,
    NSXMLAttributeDeclarationKind,
    NSXMLElementDeclarationKind,
    NSXMLNotationDeclarationKind,
};

typedef NS_OPTIONS(NSUInteger, NSXMLNodeOptions) {
    NSXMLNodeOptionsNone = 0,
    NSXMLNodeIsCDATA = 1UL << 0,
    NSXMLNodeExpandEmptyElement = 1UL << 1,
    NSXMLNodeCompactEmptyElement = 1UL << 2,
    NSXMLNodeUseSingleQuotes = 1UL << 3,
    NSXMLNodeUseDoubleQuotes = 1UL << 4,
    NSXMLNodeNeverEscapeContents = 1UL << 5,
    NSXMLDocumentTidyHTML = 1UL << 9,
    NSXMLDocumentTidyXML = 1UL << 10,
    NSXMLDocumentValidate = 1UL << 13,
    NSXMLNodeLoadExternalEntitiesAlways = 1UL << 14,
    NSXMLNodeLoadExternalEntitiesSameOriginOnly = 1UL << 15,
    NSXMLDocumentXInclude = 1UL << 16,
    NSXMLNodePrettyPrint = 1UL << 17,
    NSXMLDocumentIncludeContentTypeDeclaration = 1UL << 18,
    NSXMLNodeLoadExternalEntitiesNever = 1UL << 19,
    NSXMLNodePreserveNamespaceOrder = 1UL << 20,
    NSXMLNodePreserveAttributeOrder = 1UL << 21,
    NSXMLNodePreserveEntities = 1UL << 22,
    NSXMLNodePreservePrefixes = 1UL << 23,
    NSXMLNodePreserveCDATA = 1UL << 24,
    NSXMLNodePreserveWhitespace = 1UL << 25,
    NSXMLNodePreserveDTD = 1UL << 26,
    NSXMLNodePreserveCharacterReferences = 1UL << 27,
    NSXMLNodePromoteSignificantWhitespace = 1UL << 28,
};

typedef NS_ENUM(NSUInteger, NSXMLDocumentContentKind) {
    NSXMLDocumentXMLKind = 0,
    NSXMLDocumentXHTMLKind,
    NSXMLDocumentHTMLKind,
    NSXMLDocumentTextKind,
};

@class NSXMLDocument, NSXMLElement;

@interface NSXMLNode : NSObject <NSCopying> {
  @package
    NSXMLNodeKind _kind;
    NSUInteger _options;
    NSString *_name;
    id _objectValue;
    NSString *_URI;
    __unsafe_unretained NSXMLNode *_parent;
    NSMutableArray<NSXMLNode *> *_children;
    NSMutableArray<NSXMLNode *> *_attributes;
    NSMutableArray<NSXMLNode *> *_namespaces;
    NSString *_version;
    NSString *_characterEncoding;
    NSString *_MIMEType;
    id _DTD;
    BOOL _standalone;
    NSXMLDocumentContentKind _documentContentKind;
    NSString *_doctype;
    NSString *_leadingWhitespace;
    NSString *_trailingWhitespace;
}
- (instancetype)initWithKind:(NSXMLNodeKind)kind options:(NSUInteger)options;
- (NSString *)stringValue;
- (NSString *)XMLStringWithOptions:(NSUInteger)options;
- (NSArray *)nodesForXPath:(NSString *)xpath error:(NSError **)error;
@end

@interface NSXMLElement : NSXMLNode
- (instancetype)initWithName:(NSString *)name URI:(NSString *)URI;
- (void)addAttribute:(NSXMLNode *)attribute;
- (void)addNamespace:(NSXMLNode *)aNamespace;
- (void)addChild:(NSXMLNode *)child;
- (void)setAttributes:(NSArray<NSXMLNode *> *)attributes;
- (void)setAttributesWithDictionary:(NSDictionary<NSString *, NSString *> *)attributes;
@end

@interface NSXMLDocument : NSXMLNode
+ (Class)replacementClassForClass:(Class)cls;
- (instancetype)initWithData:(NSData *)data options:(NSUInteger)mask error:(NSError **)error;
- (NSXMLElement *)rootElement;
- (void)setRootElement:(NSXMLNode *)root;
@end

static id xml_new(Class cls, NSXMLNodeKind kind, NSString *name, id value) {
    NSXMLNode *node = [[cls alloc] initWithKind:kind options:0];
    node->_name = [name copy];
    node->_objectValue = value;
    return node;
}

static NSMutableArray<NSXMLNode *> *xml_owner_array(NSXMLNode *parent, NSXMLNode *node) {
    switch (node->_kind) {
    case NSXMLAttributeKind:
        return parent->_attributes;
    case NSXMLNamespaceKind:
        return parent->_namespaces;
    default:
        return parent->_children;
    }
}

static void xml_detach(NSXMLNode *node) {
    NSXMLNode *parent = node->_parent;
    if (parent == nil) {
        return;
    }
    NSMutableArray<NSXMLNode *> *array = xml_owner_array(parent, node);
    NSUInteger index = [array indexOfObjectIdenticalTo:node];
    node->_parent = nil;
    if (index != NSNotFound) {
        [array removeObjectAtIndex:index];
    }
}

static void xml_insert_children(NSXMLNode *parent, NSArray<NSXMLNode *> *children, NSUInteger index) {
    if (parent->_children == nil) {
        parent->_children = [NSMutableArray array];
    }
    for (NSXMLNode *child in children) {
        child->_parent = parent;
    }
    [parent->_children insertObjects:children atIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(index, children.count)]];
}

static void xml_remove_child(NSXMLNode *parent, NSUInteger index) {
    parent->_children[index]->_parent = nil;
    [parent->_children removeObjectAtIndex:index];
}

static void xml_set_children(NSXMLNode *parent, NSArray<NSXMLNode *> *children) {
    for (NSXMLNode *child in parent->_children) {
        child->_parent = nil;
    }
    parent->_children = [NSMutableArray array];
    parent->_trailingWhitespace = nil;
    xml_insert_children(parent, children ?: @[], 0);
}

static void xml_replace_child(NSXMLNode *parent, NSUInteger index, NSXMLNode *node) {
    parent->_children[index]->_parent = nil;
    node->_parent = parent;
    parent->_children[index] = node;
}

static void xml_normalize_text(NSXMLNode *parent, BOOL preserveCDATA) {
    NSMutableArray<NSXMLNode *> *children = parent->_children;
    for (NSUInteger index = 1; index < children.count;) {
        NSXMLNode *previous = children[index - 1];
        NSXMLNode *current = children[index];
        BOOL mergeable = previous->_kind == NSXMLTextKind && current->_kind == NSXMLTextKind &&
                         (!preserveCDATA || ((previous->_options | current->_options) & NSXMLNodeIsCDATA) == 0);
        if (mergeable) {
            previous->_objectValue = [previous.stringValue stringByAppendingString:current.stringValue];
            xml_remove_child(parent, index);
        } else {
            index++;
        }
    }
}

static NSString *xml_local_name(NSString *name) {
    NSRange colon = [name rangeOfString:@":"];
    return colon.location == NSNotFound ? name : [name substringFromIndex:NSMaxRange(colon)];
}

static NSString *xml_prefix(NSString *name) {
    NSRange colon = [name rangeOfString:@":"];
    return colon.location == NSNotFound ? @"" : [name substringToIndex:colon.location];
}

static NSString *xml_string_value(id value) {
    if (value == nil || [value isKindOfClass:[NSString class]]) {
        return value;
    }
    if ([value isKindOfClass:[NSDate class]]) {
        NSISO8601DateFormatter *formatter = [[NSISO8601DateFormatter alloc] init];
        return [formatter stringFromDate:value];
    }
    if ([value isKindOfClass:[NSData class]]) {
        return [value base64EncodedStringWithOptions:0];
    }
    return [value description];
}

static void xml_collect_text(NSXMLNode *node, NSMutableString *out) {
    for (NSXMLNode *child in node->_children) {
        if (child->_kind == NSXMLTextKind || child->_kind == NSXMLCommentKind || child->_kind == NSXMLProcessingInstructionKind) {
            [out appendString:xml_string_value(child->_objectValue) ?: @""];
        } else if (child->_kind == NSXMLElementKind) {
            xml_collect_text(child, out);
        }
    }
}

static void xml_append_escaped(NSMutableString *out, NSString *string, BOOL attribute, unichar quote) {
    NSUInteger length = string.length;
    NSUInteger start = 0;
    for (NSUInteger index = 0; index < length; index++) {
        unichar character = [string characterAtIndex:index];
        NSString *entity = nil;
        switch (character) {
        case '&':
            entity = @"&amp;";
            break;
        case '<':
            entity = @"&lt;";
            break;
        case '>':
            entity = @"&gt;";
            break;
        case '"':
            entity = attribute && quote == '"' ? @"&quot;" : nil;
            break;
        case '\'':
            entity = attribute && quote == '\'' ? @"&apos;" : nil;
            break;
        default:
            break;
        }
        if (entity != nil) {
            [out appendString:[string substringWithRange:NSMakeRange(start, index - start)]];
            [out appendString:entity];
            start = index + 1;
        }
    }
    [out appendString:[string substringFromIndex:start]];
}

static BOOL xml_is_whitespace_text(NSXMLNode *node) {
    if (node->_kind != NSXMLTextKind || (node->_options & NSXMLNodeIsCDATA) != 0) {
        return NO;
    }
    NSString *value = xml_string_value(node->_objectValue) ?: @"";
    return [value stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@" \t\r\n"]].length == 0;
}

static void xml_indent(NSMutableString *out, NSUInteger level) {
    [out appendString:@"\n"];
    for (NSUInteger index = 0; index < level; index++) {
        [out appendString:@"    "];
    }
}

static void xml_serialize(NSXMLNode *node, NSUInteger options, NSUInteger level, NSMutableString *out);

static void xml_serialize_value_node(NSXMLNode *node, NSUInteger options, NSString *prefix, NSMutableString *out) {
    options |= node->_options;
    unichar quote = (options & NSXMLNodeUseSingleQuotes) != 0 ? '\'' : '"';
    [out appendString:prefix];
    [out appendFormat:@"=%C", quote];
    xml_append_escaped(out, node.stringValue ?: @"", YES, quote);
    [out appendFormat:@"%C", quote];
}

static void xml_serialize_element(NSXMLNode *node, NSUInteger options, NSUInteger level, NSMutableString *out) {
    [out appendFormat:@"<%@", node->_name ?: @""];
    for (NSXMLNode *namespace in node->_namespaces) {
        [out appendString:@" "];
        xml_serialize(namespace, options, level, out);
    }
    for (NSXMLNode *attribute in node->_attributes) {
        [out appendString:@" "];
        xml_serialize(attribute, options, level, out);
    }
    BOOL pretty = (options & NSXMLNodePrettyPrint) != 0;
    NSXMLNode *previous = nil;
    BOOL opened = NO;
    for (NSXMLNode *child in node->_children) {
        if (pretty && xml_is_whitespace_text(child)) {
            continue;
        }
        if (!opened) {
            [out appendString:@">"];
            opened = YES;
        }
        if (pretty && (previous == nil ? child->_kind != NSXMLTextKind : previous->_kind != NSXMLTextKind)) {
            xml_indent(out, level + 1);
        } else if (!pretty && child->_leadingWhitespace != nil) {
            [out appendString:child->_leadingWhitespace];
        }
        xml_serialize(child, options, level + 1, out);
        previous = child;
    }
    if (!pretty && node->_trailingWhitespace != nil) {
        if (!opened) {
            [out appendString:@">"];
            opened = YES;
        }
        [out appendString:node->_trailingWhitespace];
    }
    if (!opened) {
        if (((options | node->_options) & NSXMLNodeCompactEmptyElement) != 0) {
            [out appendString:@"/>"];
            return;
        }
        [out appendString:@">"];
    } else if (pretty && previous != nil && previous->_kind != NSXMLTextKind) {
        xml_indent(out, level);
    }
    [out appendFormat:@"</%@>", node->_name ?: @""];
}

static void xml_serialize_document(NSXMLNode *node, NSUInteger options, NSMutableString *out) {
    if (node->_version != nil || node->_characterEncoding != nil || node->_standalone) {
        [out appendFormat:@"<?xml version=\"%@\"", node->_version ?: @"1.0"];
        if (node->_characterEncoding != nil) {
            [out appendFormat:@" encoding=\"%@\"", node->_characterEncoding];
        }
        if (node->_standalone) {
            [out appendString:@" standalone=\"yes\""];
        }
        [out appendString:@"?>"];
    }
    if (node->_doctype != nil) {
        [out appendFormat:@"\n%@\n", node->_doctype];
    }
    BOOL pretty = (options & NSXMLNodePrettyPrint) != 0;
    for (NSXMLNode *child in node->_children) {
        if (pretty) {
            if (xml_is_whitespace_text(child)) {
                continue;
            }
            [out appendString:@"\n"];
        }
        xml_serialize(child, options, 0, out);
    }
}

static void xml_serialize(NSXMLNode *node, NSUInteger options, NSUInteger level, NSMutableString *out) {
    switch (node->_kind) {
    case NSXMLDocumentKind:
        xml_serialize_document(node, options, out);
        break;
    case NSXMLElementKind:
        xml_serialize_element(node, options, level, out);
        break;
    case NSXMLAttributeKind:
        xml_serialize_value_node(node, options, node->_name ?: @"", out);
        break;
    case NSXMLNamespaceKind:
        xml_serialize_value_node(node, options, node->_name.length > 0 ? [@"xmlns:" stringByAppendingString:node->_name] : @"xmlns",
                                 out);
        break;
    case NSXMLProcessingInstructionKind: {
        NSString *value = node.stringValue;
        if (value.length > 0) {
            [out appendFormat:@"<?%@ %@?>", node->_name ?: @"", value];
        } else {
            [out appendFormat:@"<?%@?>", node->_name ?: @""];
        }
        break;
    }
    case NSXMLCommentKind:
        [out appendFormat:@"<!--%@-->", node.stringValue ?: @""];
        break;
    case NSXMLTextKind: {
        NSString *value = node.stringValue ?: @"";
        NSUInteger effective = options | node->_options;
        if ((node->_options & NSXMLNodeIsCDATA) != 0) {
            [out appendFormat:@"<![CDATA[%@]]>", value];
        } else if ((effective & NSXMLNodeNeverEscapeContents) != 0) {
            [out appendString:value];
        } else {
            xml_append_escaped(out, value, NO, 0);
        }
        break;
    }
    default:
        break;
    }
}

static NSString *xml_utf8(const xmlChar *string) {
    return string == NULL ? nil : [NSString stringWithUTF8String:(const char *)string];
}

static NSString *xml_qualified_name(xmlNsPtr ns, const xmlChar *name) {
    NSString *local = xml_utf8(name);
    if (ns != NULL && ns->prefix != NULL) {
        return [NSString stringWithFormat:@"%s:%@", ns->prefix, local];
    }
    return local;
}

static void xml_import_children(xmlNodePtr first, NSXMLNode *parent, Class elementClass, NSUInteger options) {
    NSMutableArray<NSXMLNode *> *children = [NSMutableArray array];
    NSMutableString *whitespace = nil;
    for (xmlNodePtr source = first; source != NULL; source = source->next) {
        NSXMLNode *node = nil;
        switch (source->type) {
        case XML_ELEMENT_NODE: {
            node = xml_new(elementClass, NSXMLElementKind, xml_qualified_name(source->ns, source->name), nil);
            if (source->ns != NULL) {
                node->_URI = xml_utf8(source->ns->href);
            }
            NSMutableArray<NSXMLNode *> *namespaces = [NSMutableArray array];
            for (xmlNsPtr ns = source->nsDef; ns != NULL; ns = ns->next) {
                NSXMLNode *namespace = xml_new([NSXMLNode class], NSXMLNamespaceKind, xml_utf8(ns->prefix) ?: @"", xml_utf8(ns->href) ?: @"");
                namespace->_parent = node;
                [namespaces addObject:namespace];
            }
            if (namespaces.count > 0) {
                node->_namespaces = namespaces;
            }
            NSMutableArray<NSXMLNode *> *attributes = [NSMutableArray array];
            for (xmlAttrPtr attr = source->properties; attr != NULL; attr = attr->next) {
                xmlChar *value = xmlNodeGetContent((xmlNodePtr)attr);
                NSXMLNode *attribute = xml_new([NSXMLNode class], NSXMLAttributeKind, xml_qualified_name(attr->ns, attr->name), xml_utf8(value) ?: @"");
                xmlFree(value);
                if (attr->ns != NULL) {
                    attribute->_URI = xml_utf8(attr->ns->href);
                }
                attribute->_parent = node;
                [attributes addObject:attribute];
            }
            if (attributes.count > 0) {
                node->_attributes = attributes;
            }
            xml_import_children(source->children, node, elementClass, options);
            break;
        }
        case XML_TEXT_NODE:
            node = xml_new([NSXMLNode class], NSXMLTextKind, nil, xml_utf8(source->content) ?: @"");
            if (xml_is_whitespace_text(node)) {
                if ((options & NSXMLNodePreserveWhitespace) != 0) {
                    whitespace = whitespace ?: [NSMutableString string];
                    [whitespace appendString:node.stringValue];
                }
                node = nil;
            }
            break;
        case XML_CDATA_SECTION_NODE:
            node = xml_new([NSXMLNode class], NSXMLTextKind, nil, xml_utf8(source->content) ?: @"");
            node->_options = NSXMLNodeIsCDATA;
            break;
        case XML_COMMENT_NODE:
            node = xml_new([NSXMLNode class], NSXMLCommentKind, nil, xml_utf8(source->content) ?: @"");
            break;
        case XML_PI_NODE:
            node = xml_new([NSXMLNode class], NSXMLProcessingInstructionKind, xml_utf8(source->name), xml_utf8(source->content) ?: @"");
            break;
        case XML_ENTITY_REF_NODE:
            xml_import_children(source->children, parent, elementClass, options);
            break;
        default:
            break;
        }
        if (node != nil) {
            node->_leadingWhitespace = [whitespace copy];
            whitespace = nil;
            [children addObject:node];
        }
    }
    if (children.count > 0) {
        xml_insert_children(parent, children, parent->_children.count);
    }
    parent->_trailingWhitespace = [whitespace copy];
}

static NSString *xml_doctype(xmlDocPtr doc, xmlDtdPtr dtd) {
    NSMutableString *out = [NSMutableString stringWithFormat:@"<!DOCTYPE %s", (const char *)dtd->name];
    if (dtd->ExternalID != NULL) {
        [out appendFormat:@" PUBLIC \"%s\"", (const char *)dtd->ExternalID];
        if (dtd->SystemID != NULL) {
            [out appendFormat:@" \"%s\"", (const char *)dtd->SystemID];
        }
    } else if (dtd->SystemID != NULL) {
        [out appendFormat:@" SYSTEM \"%s\"", (const char *)dtd->SystemID];
    }
    if (dtd->children != NULL) {
        [out appendString:@" [\n"];
        for (xmlNodePtr declaration = dtd->children; declaration != NULL; declaration = declaration->next) {
            xmlBufferPtr buffer = xmlBufferCreate();
            xmlNodeDump(buffer, doc, declaration, 0, 0);
            NSString *text = [xml_utf8(xmlBufferContent(buffer)) stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            xmlBufferFree(buffer);
            [out appendFormat:@"    %@\n", text];
        }
        [out appendString:@"]"];
    }
    [out appendString:@">"];
    return out;
}

static void xml_capture_error(void *context, xmlErrorPtr error) {
    xmlParserCtxtPtr parser = context;
    xmlError *first = parser->_private;
    if (first->code == 0) {
        first->code = error->code;
        first->message = error->message != NULL ? strdup(error->message) : NULL;
    }
}

static NSString *const xml_error_domain = @"NSXMLParserErrorDomain";

static NSError *xml_error(NSInteger code, NSString *description) {
    return [NSError errorWithDomain:xml_error_domain code:code userInfo:@{NSLocalizedDescriptionKey : description ?: @""}];
}

static BOOL xml_parse(NSXMLDocument *document, NSData *data, NSUInteger options, NSString *defaultEncoding, NSError **error) {
    xmlDocPtr source = NULL;
    NSInteger errorCode = 0;
    NSString *errorDescription = nil;
    if ((options & NSXMLDocumentTidyHTML) != 0) {
        htmlParserCtxtPtr context = htmlNewParserCtxt();
        source = htmlCtxtReadMemory(context, data.bytes, (int)data.length, NULL, NULL,
                                    HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING | HTML_PARSE_NONET);
        htmlFreeParserCtxt(context);
    } else {
        int parseOptions = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_HUGE;
        if ((options & NSXMLNodePreserveCDATA) == 0) {
            parseOptions |= XML_PARSE_NOCDATA;
        }
        if ((options & NSXMLNodePreserveEntities) == 0) {
            parseOptions |= XML_PARSE_NOENT;
        }
        if ((options & NSXMLDocumentTidyXML) != 0) {
            parseOptions |= XML_PARSE_RECOVER;
        }
        xmlParserCtxtPtr context = xmlNewParserCtxt();
        xmlError first = {0};
        context->_private = &first;
        context->sax->serror = xml_capture_error;
        source = xmlCtxtReadMemory(context, data.bytes, (int)data.length, NULL, NULL, parseOptions);
        if (source == NULL || !context->wellFormed) {
            errorCode = first.code;
            errorDescription = xml_utf8((const xmlChar *)first.message);
            if ((options & NSXMLDocumentTidyXML) == 0 && source != NULL) {
                xmlFreeDoc(source);
                source = NULL;
            }
        }
        free(first.message);
        xmlFreeParserCtxt(context);
    }
    if (source == NULL) {
        if (error != NULL) {
            *error = xml_error(errorCode, errorDescription);
        }
        return NO;
    }
    document->_version = xml_utf8(source->version);
    document->_characterEncoding = xml_utf8(source->encoding) ?: defaultEncoding;
    document->_standalone = source->standalone == 1 || source->standalone == -2;
    if (source->intSubset != NULL) {
        document->_doctype = xml_doctype(source, source->intSubset);
    }
    if ((options & NSXMLDocumentTidyHTML) != 0) {
        document->_documentContentKind = NSXMLDocumentHTMLKind;
    }
    Class elementClass = [[document class] replacementClassForClass:[NSXMLElement class]];
    xml_import_children(source->children, document, elementClass, options);
    xmlFreeDoc(source);
    return YES;
}

static void xml_link(xmlNodePtr parent, xmlNodePtr child) {
    child->parent = parent;
    child->doc = parent->doc;
    if (parent->children == NULL) {
        parent->children = child;
    } else {
        parent->last->next = child;
        child->prev = parent->last;
    }
    parent->last = child;
}

static xmlNsPtr xml_find_ns(xmlDocPtr doc, xmlNodePtr element, NSString *prefix) {
    return xmlSearchNs(doc, element, prefix.length > 0 ? (const xmlChar *)prefix.UTF8String : NULL);
}

static void xml_mirror(NSXMLNode *node, xmlNodePtr parent, NSXMLNode *target, xmlNodePtr *found) {
    xmlDocPtr doc = parent->doc;
    xmlNodePtr mirror = NULL;
    NSString *value = node.stringValue ?: @"";
    switch (node->_kind) {
    case NSXMLElementKind: {
        mirror = xmlNewDocNode(doc, NULL, (const xmlChar *)xml_local_name(node->_name ?: @"").UTF8String, NULL);
        xml_link(parent, mirror);
        for (NSXMLNode *namespace in node->_namespaces) {
            NSString *prefix = namespace->_name;
            xmlNewNs(mirror, (const xmlChar *)namespace.stringValue.UTF8String, prefix.length > 0 ? (const xmlChar *)prefix.UTF8String : NULL);
        }
        xmlSetNs(mirror, xml_find_ns(doc, mirror, xml_prefix(node->_name ?: @"")));
        for (NSXMLNode *attribute in node->_attributes) {
            NSString *prefix = xml_prefix(attribute->_name ?: @"");
            xmlNsPtr ns = prefix.length > 0 ? xml_find_ns(doc, mirror, prefix) : NULL;
            xmlAttrPtr attr = xmlNewNsProp(mirror, ns, (const xmlChar *)xml_local_name(attribute->_name ?: @"").UTF8String,
                                           (const xmlChar *)(attribute.stringValue ?: @"").UTF8String);
            attr->_private = (__bridge void *)attribute;
            if (attribute == target) {
                *found = (xmlNodePtr)attr;
            }
        }
        for (NSXMLNode *child in node->_children) {
            xml_mirror(child, mirror, target, found);
        }
        break;
    }
    case NSXMLTextKind:
        mirror = (node->_options & NSXMLNodeIsCDATA) != 0 ? xmlNewCDataBlock(doc, (const xmlChar *)value.UTF8String, (int)strlen(value.UTF8String))
                                                          : xmlNewDocText(doc, (const xmlChar *)value.UTF8String);
        xml_link(parent, mirror);
        break;
    case NSXMLCommentKind:
        mirror = xmlNewDocComment(doc, (const xmlChar *)value.UTF8String);
        xml_link(parent, mirror);
        break;
    case NSXMLProcessingInstructionKind:
        mirror = xmlNewDocPI(doc, (const xmlChar *)(node->_name ?: @"").UTF8String, (const xmlChar *)value.UTF8String);
        xml_link(parent, mirror);
        break;
    default:
        return;
    }
    mirror->_private = (__bridge void *)node;
    if (node == target) {
        *found = mirror;
    }
}

static NSArray *xml_evaluate_xpath(NSXMLNode *context, NSString *xpath, NSError **error) {
    NSXMLNode *top = context;
    while (top->_parent != nil) {
        top = top->_parent;
    }
    xmlDocPtr doc = xmlNewDoc((const xmlChar *)"1.0");
    xmlNodePtr contextNode = NULL;
    if (top->_kind == NSXMLDocumentKind) {
        doc->_private = (__bridge void *)top;
        if (context == top) {
            contextNode = (xmlNodePtr)doc;
        }
        for (NSXMLNode *child in top->_children) {
            xml_mirror(child, (xmlNodePtr)doc, context, &contextNode);
        }
    } else {
        xml_mirror(top, (xmlNodePtr)doc, context, &contextNode);
    }
    xmlXPathContextPtr xpathContext = xmlXPathNewContext(doc);
    xmlNodePtr scope = contextNode != NULL && contextNode->type == XML_ELEMENT_NODE ? contextNode : xmlDocGetRootElement(doc);
    if (contextNode != NULL && contextNode->type != XML_ELEMENT_NODE && contextNode->type != XML_DOCUMENT_NODE && contextNode->parent != NULL &&
        contextNode->parent->type == XML_ELEMENT_NODE) {
        scope = contextNode->parent;
    }
    xmlNsPtr *namespaces = scope != NULL ? xmlGetNsList(doc, scope) : NULL;
    for (xmlNsPtr *ns = namespaces; ns != NULL && *ns != NULL; ns++) {
        if ((*ns)->prefix != NULL) {
            xmlXPathRegisterNs(xpathContext, (*ns)->prefix, (*ns)->href);
        }
    }
    xmlFree(namespaces);
    xpathContext->node = contextNode;
    xmlXPathObjectPtr object = xmlXPathEvalExpression((const xmlChar *)xpath.UTF8String, xpathContext);
    NSMutableArray *result = nil;
    if (object == NULL) {
        if (error != NULL) {
            const xmlError *last = xmlGetLastError();
            *error = xml_error(last != NULL ? last->code : 0, last != NULL ? xml_utf8((const xmlChar *)last->message) : nil);
        }
    } else if (object->type == XPATH_NODESET) {
        result = [NSMutableArray array];
        xmlNodeSetPtr set = object->nodesetval;
        for (int index = 0; set != NULL && index < set->nodeNr; index++) {
            xmlNodePtr node = set->nodeTab[index];
            if (node->type != XML_NAMESPACE_DECL && node->_private != NULL) {
                [result addObject:(__bridge NSXMLNode *)node->_private];
            }
        }
    }
    xmlXPathFreeObject(object);
    xmlXPathFreeContext(xpathContext);
    xmlFreeDoc(doc);
    return result;
}

static NSStringEncoding xml_encoding(NSString *name) {
    if (name == nil) {
        return NSUTF8StringEncoding;
    }
    CFStringEncoding encoding = CFStringConvertIANACharSetNameToEncoding((__bridge CFStringRef)name);
    return encoding == kCFStringEncodingInvalidId ? NSUTF8StringEncoding : CFStringConvertEncodingToNSStringEncoding(encoding);
}

@implementation NSXMLNode

+ (id)document {
    return [[NSXMLDocument alloc] initWithKind:NSXMLDocumentKind options:0];
}

+ (id)documentWithRootElement:(NSXMLElement *)element {
    NSXMLDocument *document = [[NSXMLDocument alloc] initWithKind:NSXMLDocumentKind options:0];
    [document setRootElement:element];
    return document;
}

+ (id)elementWithName:(NSString *)name {
    return xml_new([NSXMLElement class], NSXMLElementKind, name, nil);
}

+ (id)elementWithName:(NSString *)name URI:(NSString *)URI {
    return [[NSXMLElement alloc] initWithName:name URI:URI];
}

+ (id)elementWithName:(NSString *)name stringValue:(NSString *)string {
    NSXMLElement *element = xml_new([NSXMLElement class], NSXMLElementKind, name, nil);
    [element setStringValue:string];
    return element;
}

+ (id)elementWithName:(NSString *)name children:(NSArray<NSXMLNode *> *)children attributes:(NSArray<NSXMLNode *> *)attributes {
    NSXMLElement *element = xml_new([NSXMLElement class], NSXMLElementKind, name, nil);
    if (children.count > 0) {
        xml_insert_children(element, children, 0);
    }
    [element setAttributes:attributes];
    return element;
}

+ (id)attributeWithName:(NSString *)name stringValue:(NSString *)string {
    return xml_new([NSXMLNode class], NSXMLAttributeKind, name, [string copy]);
}

+ (id)attributeWithName:(NSString *)name URI:(NSString *)URI stringValue:(NSString *)string {
    NSXMLNode *attribute = xml_new([NSXMLNode class], NSXMLAttributeKind, name, [string copy]);
    attribute->_URI = [URI copy];
    return attribute;
}

+ (id)namespaceWithName:(NSString *)name stringValue:(NSString *)string {
    return xml_new([NSXMLNode class], NSXMLNamespaceKind, name, [string copy]);
}

+ (id)processingInstructionWithName:(NSString *)name stringValue:(NSString *)string {
    return xml_new([NSXMLNode class], NSXMLProcessingInstructionKind, name, [string copy]);
}

+ (id)commentWithStringValue:(NSString *)string {
    return xml_new([NSXMLNode class], NSXMLCommentKind, nil, [string copy]);
}

+ (id)textWithStringValue:(NSString *)string {
    return xml_new([NSXMLNode class], NSXMLTextKind, nil, [string copy]);
}

+ (NSString *)localNameForName:(NSString *)name {
    return xml_local_name(name);
}

+ (NSString *)prefixForName:(NSString *)name {
    return xml_prefix(name);
}

+ (NSXMLNode *)predefinedNamespaceForPrefix:(NSString *)name {
    if ([name isEqualToString:@"xml"]) {
        return [self namespaceWithName:@"xml" stringValue:@"http://www.w3.org/XML/1998/namespace"];
    }
    return nil;
}

- (instancetype)init {
    return [self initWithKind:NSXMLInvalidKind options:0];
}

- (instancetype)initWithKind:(NSXMLNodeKind)kind {
    return [self initWithKind:kind options:0];
}

- (instancetype)initWithKind:(NSXMLNodeKind)kind options:(NSUInteger)options {
    if ([self class] == [NSXMLNode class]) {
        if (kind == NSXMLElementKind) {
            return [[NSXMLElement alloc] initWithKind:kind options:options];
        }
        if (kind == NSXMLDocumentKind) {
            return [[NSXMLDocument alloc] initWithKind:kind options:options];
        }
    }
    self = [super init];
    if (self != nil) {
        _kind = kind;
        _options = options;
        if (kind == NSXMLTextKind || kind == NSXMLAttributeKind || kind == NSXMLCommentKind || kind == NSXMLNamespaceKind ||
            kind == NSXMLProcessingInstructionKind) {
            _objectValue = @"";
        }
    }
    return self;
}

- (void)dealloc {
    for (NSXMLNode *child in _children) {
        child->_parent = nil;
    }
    for (NSXMLNode *attribute in _attributes) {
        attribute->_parent = nil;
    }
    for (NSXMLNode *namespace in _namespaces) {
        namespace->_parent = nil;
    }
}

- (id)copyWithZone:(NSZone *)zone {
    NSXMLNode *copy = [[[self class] allocWithZone:zone] initWithKind:_kind options:_options];
    copy->_name = _name;
    copy->_objectValue = [_objectValue copy];
    copy->_URI = _URI;
    copy->_version = _version;
    copy->_characterEncoding = _characterEncoding;
    copy->_MIMEType = _MIMEType;
    copy->_DTD = _DTD;
    copy->_standalone = _standalone;
    copy->_documentContentKind = _documentContentKind;
    copy->_doctype = _doctype;
    copy->_leadingWhitespace = _leadingWhitespace;
    copy->_trailingWhitespace = _trailingWhitespace;
    NSMutableArray *(^copies)(NSArray<NSXMLNode *> *) = ^NSMutableArray *(NSArray<NSXMLNode *> *nodes) {
        if (nodes == nil) {
            return nil;
        }
        NSMutableArray<NSXMLNode *> *result = [NSMutableArray arrayWithCapacity:nodes.count];
        for (NSXMLNode *node in nodes) {
            NSXMLNode *child = [node copy];
            child->_parent = copy;
            [result addObject:child];
        }
        return result;
    };
    copy->_children = copies(_children);
    copy->_attributes = copies(_attributes);
    copy->_namespaces = copies(_namespaces);
    return copy;
}

- (NSXMLNodeKind)kind {
    return _kind;
}

- (NSString *)name {
    return _name;
}

- (void)setName:(NSString *)name {
    _name = [name copy];
}

- (id)objectValue {
    if (_kind == NSXMLElementKind || _kind == NSXMLDocumentKind) {
        return self.stringValue;
    }
    return _objectValue;
}

- (void)setObjectValue:(id)value {
    if (_kind == NSXMLElementKind || _kind == NSXMLDocumentKind) {
        [self setStringValue:xml_string_value(value)];
        return;
    }
    _objectValue = value;
}

- (NSString *)stringValue {
    if (_kind == NSXMLElementKind || _kind == NSXMLDocumentKind) {
        NSMutableString *value = [NSMutableString string];
        xml_collect_text(self, value);
        return value;
    }
    return xml_string_value(_objectValue);
}

- (void)setStringValue:(NSString *)string {
    if (_kind == NSXMLElementKind || _kind == NSXMLDocumentKind) {
        xml_set_children(self, string.length > 0 ? @[ [NSXMLNode textWithStringValue:string] ] : nil);
        return;
    }
    _objectValue = [string copy] ?: @"";
}

- (void)setStringValue:(NSString *)string resolvingEntities:(BOOL)resolve {
    [self setStringValue:string];
}

- (NSUInteger)index {
    if (_parent == nil || _kind == NSXMLAttributeKind) {
        return 0;
    }
    return [xml_owner_array(_parent, self) indexOfObjectIdenticalTo:self];
}

- (NSUInteger)level {
    NSUInteger level = 0;
    for (NSXMLNode *node = _parent; node != nil; node = node->_parent) {
        level++;
    }
    return level;
}

- (NSXMLDocument *)rootDocument {
    NSXMLNode *top = self;
    while (top->_parent != nil) {
        top = top->_parent;
    }
    return top->_kind == NSXMLDocumentKind ? (NSXMLDocument *)top : nil;
}

- (NSXMLNode *)parent {
    return _parent;
}

- (NSUInteger)childCount {
    return _children.count;
}

- (NSArray<NSXMLNode *> *)children {
    return [_children copy];
}

- (NSXMLNode *)childAtIndex:(NSUInteger)index {
    return index < _children.count ? _children[index] : nil;
}

- (NSXMLNode *)previousSibling {
    if (_parent == nil || _kind == NSXMLAttributeKind || _kind == NSXMLNamespaceKind) {
        return nil;
    }
    NSUInteger index = self.index;
    return index > 0 ? _parent->_children[index - 1] : nil;
}

- (NSXMLNode *)nextSibling {
    if (_parent == nil || _kind == NSXMLAttributeKind || _kind == NSXMLNamespaceKind) {
        return nil;
    }
    NSUInteger index = self.index;
    return index + 1 < _parent->_children.count ? _parent->_children[index + 1] : nil;
}

- (NSXMLNode *)previousNode {
    NSXMLNode *previous = self.previousSibling;
    if (previous == nil) {
        return _parent;
    }
    while (previous->_children.count > 0) {
        previous = previous->_children.lastObject;
    }
    return previous;
}

- (NSXMLNode *)nextNode {
    if (_children.count > 0) {
        return _children[0];
    }
    for (NSXMLNode *node = self; node != nil; node = node->_parent) {
        NSXMLNode *next = node.nextSibling;
        if (next != nil) {
            return next;
        }
    }
    return nil;
}

- (void)detach {
    xml_detach(self);
}

- (NSString *)XPath {
    if (_kind == NSXMLDocumentKind) {
        return @"";
    }
    if (_parent == nil) {
        return nil;
    }
    NSString *base = _parent->_kind == NSXMLDocumentKind ? @"" : _parent.XPath;
    if (_kind == NSXMLAttributeKind) {
        return [NSString stringWithFormat:@"%@/@%@", base, _name];
    }
    if (_kind == NSXMLElementKind) {
        NSUInteger position = 1;
        for (NSXMLNode *sibling in _parent->_children) {
            if (sibling == self) {
                break;
            }
            if (sibling->_kind == NSXMLElementKind && [sibling->_name isEqualToString:_name]) {
                position++;
            }
        }
        return [NSString stringWithFormat:@"%@/%@[%lu]", base, _name, (unsigned long)position];
    }
    return [NSString stringWithFormat:@"%@/node()[%lu]", base, (unsigned long)(self.index + 1)];
}

- (NSString *)localName {
    return _name == nil ? nil : xml_local_name(_name);
}

- (NSString *)prefix {
    return _name == nil ? nil : xml_prefix(_name);
}

- (NSString *)URI {
    return _URI;
}

- (void)setURI:(NSString *)URI {
    _URI = [URI copy];
}

- (NSString *)description {
    return self.XMLString;
}

- (NSString *)XMLString {
    return [self XMLStringWithOptions:0];
}

- (NSString *)XMLStringWithOptions:(NSUInteger)options {
    NSMutableString *out = [NSMutableString string];
    xml_serialize(self, options, 0, out);
    return out;
}

- (NSString *)canonicalXMLStringPreservingComments:(BOOL)comments {
    return [self XMLStringWithOptions:NSXMLNodeExpandEmptyElement];
}

- (NSArray *)nodesForXPath:(NSString *)xpath error:(NSError **)error {
    return xml_evaluate_xpath(self, xpath, error);
}

@end

@implementation NSXMLElement

- (instancetype)init {
    return [self initWithKind:NSXMLElementKind options:0];
}

- (instancetype)initWithName:(NSString *)name {
    return [self initWithName:name URI:nil];
}

- (instancetype)initWithName:(NSString *)name URI:(NSString *)URI {
    self = [self initWithKind:NSXMLElementKind options:0];
    if (self != nil) {
        _name = [name copy];
        _URI = [URI copy];
    }
    return self;
}

- (instancetype)initWithName:(NSString *)name stringValue:(NSString *)string {
    self = [self initWithName:name URI:nil];
    if (self != nil) {
        [self setStringValue:string];
    }
    return self;
}

- (instancetype)initWithXMLString:(NSString *)string error:(NSError **)error {
    NSXMLDocument *document = [[NSXMLDocument alloc] initWithKind:NSXMLDocumentKind options:0];
    if (!xml_parse(document, [string dataUsingEncoding:NSUTF8StringEncoding], 0, @"UTF-8", error)) {
        return nil;
    }
    NSXMLElement *root = document.rootElement;
    xml_detach(root);
    return root;
}

- (NSArray<NSXMLElement *> *)elementsForName:(NSString *)name {
    NSMutableArray<NSXMLElement *> *result = [NSMutableArray array];
    for (NSXMLNode *child in _children) {
        if (child->_kind == NSXMLElementKind && [child->_name isEqualToString:name]) {
            [result addObject:(NSXMLElement *)child];
        }
    }
    return result;
}

- (NSArray<NSXMLElement *> *)elementsForLocalName:(NSString *)localName URI:(NSString *)URI {
    NSMutableArray<NSXMLElement *> *result = [NSMutableArray array];
    for (NSXMLNode *child in _children) {
        if (child->_kind == NSXMLElementKind && [child.localName isEqualToString:localName] &&
            (child->_URI == URI || [child->_URI isEqualToString:URI])) {
            [result addObject:(NSXMLElement *)child];
        }
    }
    return result;
}

- (void)addAttribute:(NSXMLNode *)attribute {
    if (_attributes == nil) {
        _attributes = [NSMutableArray array];
    }
    NSXMLNode *existing = [self attributeForName:attribute->_name];
    attribute->_parent = self;
    if (existing != nil) {
        existing->_parent = nil;
        _attributes[[_attributes indexOfObjectIdenticalTo:existing]] = attribute;
    } else {
        [_attributes addObject:attribute];
    }
}

- (void)removeAttributeForName:(NSString *)name {
    NSXMLNode *attribute = [self attributeForName:name];
    if (attribute != nil) {
        xml_detach(attribute);
    }
}

- (NSArray<NSXMLNode *> *)attributes {
    return _attributes.count > 0 ? [_attributes copy] : nil;
}

- (void)setAttributes:(NSArray<NSXMLNode *> *)attributes {
    for (NSXMLNode *attribute in _attributes) {
        attribute->_parent = nil;
    }
    _attributes = nil;
    for (NSXMLNode *attribute in attributes) {
        [self addAttribute:attribute];
    }
}

- (void)setAttributesWithDictionary:(NSDictionary<NSString *, NSString *> *)attributes {
    NSMutableArray<NSXMLNode *> *nodes = [NSMutableArray arrayWithCapacity:attributes.count];
    for (NSString *name in attributes) {
        [nodes addObject:[NSXMLNode attributeWithName:name stringValue:attributes[name]]];
    }
    [self setAttributes:nodes];
}

- (void)setAttributesAsDictionary:(NSDictionary *)attributes {
    [self setAttributesWithDictionary:attributes];
}

- (NSXMLNode *)attributeForName:(NSString *)name {
    for (NSXMLNode *attribute in _attributes) {
        if ([attribute->_name isEqualToString:name]) {
            return attribute;
        }
    }
    return nil;
}

- (NSXMLNode *)attributeForLocalName:(NSString *)localName URI:(NSString *)URI {
    for (NSXMLNode *attribute in _attributes) {
        if ([attribute.localName isEqualToString:localName] && (attribute->_URI == URI || [attribute->_URI isEqualToString:URI])) {
            return attribute;
        }
    }
    return nil;
}

- (void)addNamespace:(NSXMLNode *)aNamespace {
    for (NSXMLNode *namespace in _namespaces) {
        if ([namespace->_name ?: @"" isEqualToString:aNamespace->_name ?: @""]) {
            return;
        }
    }
    if (_namespaces == nil) {
        _namespaces = [NSMutableArray array];
    }
    aNamespace->_parent = self;
    [_namespaces addObject:aNamespace];
}

- (void)removeNamespaceForPrefix:(NSString *)name {
    for (NSXMLNode *namespace in _namespaces) {
        if ([namespace->_name ?: @"" isEqualToString:name ?: @""]) {
            xml_detach(namespace);
            return;
        }
    }
}

- (NSArray<NSXMLNode *> *)namespaces {
    return _namespaces.count > 0 ? [_namespaces copy] : @[];
}

- (void)setNamespaces:(NSArray<NSXMLNode *> *)namespaces {
    for (NSXMLNode *namespace in _namespaces) {
        namespace->_parent = nil;
    }
    _namespaces = nil;
    for (NSXMLNode *namespace in namespaces) {
        [self addNamespace:namespace];
    }
}

- (NSXMLNode *)namespaceForPrefix:(NSString *)name {
    for (NSXMLNode *element = self; element != nil; element = element->_parent) {
        for (NSXMLNode *namespace in element->_namespaces) {
            if ([namespace->_name ?: @"" isEqualToString:name ?: @""]) {
                return namespace;
            }
        }
    }
    return [NSXMLNode predefinedNamespaceForPrefix:name];
}

- (NSXMLNode *)resolveNamespaceForName:(NSString *)name {
    return [self namespaceForPrefix:xml_prefix(name)];
}

- (NSString *)resolvePrefixForNamespaceURI:(NSString *)namespaceURI {
    for (NSXMLNode *element = self; element != nil; element = element->_parent) {
        for (NSXMLNode *namespace in element->_namespaces) {
            if ([namespace.stringValue isEqualToString:namespaceURI]) {
                return namespace->_name ?: @"";
            }
        }
    }
    return nil;
}

- (void)insertChild:(NSXMLNode *)child atIndex:(NSUInteger)index {
    xml_insert_children(self, @[ child ], index);
}

- (void)insertChildren:(NSArray<NSXMLNode *> *)children atIndex:(NSUInteger)index {
    xml_insert_children(self, children, index);
}

- (void)removeChildAtIndex:(NSUInteger)index {
    xml_remove_child(self, index);
}

- (void)setChildren:(NSArray<NSXMLNode *> *)children {
    xml_set_children(self, children);
}

- (void)addChild:(NSXMLNode *)child {
    xml_insert_children(self, @[ child ], _children.count);
}

- (void)replaceChildAtIndex:(NSUInteger)index withNode:(NSXMLNode *)node {
    xml_replace_child(self, index, node);
}

- (void)normalizeAdjacentTextNodesPreservingCDATA:(BOOL)preserve {
    xml_normalize_text(self, preserve);
}

@end

@implementation NSXMLDocument

+ (Class)replacementClassForClass:(Class)cls {
    return cls;
}

- (instancetype)init {
    return [self initWithKind:NSXMLDocumentKind options:0];
}

- (instancetype)initWithXMLString:(NSString *)string options:(NSUInteger)mask error:(NSError **)error {
    self = [self initWithKind:NSXMLDocumentKind options:mask];
    if (self != nil && !xml_parse(self, [string dataUsingEncoding:NSUTF8StringEncoding], mask, @"UTF-8", error)) {
        return nil;
    }
    return self;
}

- (instancetype)initWithContentsOfURL:(NSURL *)url options:(NSUInteger)mask error:(NSError **)error {
    NSData *data = [NSData dataWithContentsOfURL:url options:0 error:error];
    if (data == nil) {
        return nil;
    }
    return [self initWithData:data options:mask error:error];
}

- (instancetype)initWithData:(NSData *)data options:(NSUInteger)mask error:(NSError **)error {
    self = [self initWithKind:NSXMLDocumentKind options:mask];
    if (self != nil && !xml_parse(self, data, mask, nil, error)) {
        return nil;
    }
    return self;
}

- (instancetype)initWithRootElement:(NSXMLElement *)element {
    self = [self initWithKind:NSXMLDocumentKind options:0];
    if (self != nil && element != nil) {
        [self setRootElement:element];
    }
    return self;
}

- (NSString *)characterEncoding {
    return _characterEncoding;
}

- (void)setCharacterEncoding:(NSString *)encoding {
    _characterEncoding = [encoding copy];
}

- (NSString *)version {
    return _version;
}

- (void)setVersion:(NSString *)version {
    _version = [version copy];
}

- (BOOL)isStandalone {
    return _standalone;
}

- (void)setStandalone:(BOOL)standalone {
    _standalone = standalone;
}

- (NSXMLDocumentContentKind)documentContentKind {
    return _documentContentKind;
}

- (void)setDocumentContentKind:(NSXMLDocumentContentKind)kind {
    _documentContentKind = kind;
}

- (NSString *)MIMEType {
    return _MIMEType;
}

- (void)setMIMEType:(NSString *)MIMEType {
    _MIMEType = [MIMEType copy];
}

- (id)DTD {
    return _DTD;
}

- (void)setDTD:(id)DTD {
    _DTD = DTD;
    _doctype = nil;
}

- (NSXMLElement *)rootElement {
    for (NSXMLNode *child in _children) {
        if (child->_kind == NSXMLElementKind) {
            return (NSXMLElement *)child;
        }
    }
    return nil;
}

- (void)setRootElement:(NSXMLNode *)root {
    xml_set_children(self, root != nil ? @[ root ] : nil);
}

- (void)insertChild:(NSXMLNode *)child atIndex:(NSUInteger)index {
    xml_insert_children(self, @[ child ], index);
}

- (void)insertChildren:(NSArray<NSXMLNode *> *)children atIndex:(NSUInteger)index {
    xml_insert_children(self, children, index);
}

- (void)removeChildAtIndex:(NSUInteger)index {
    xml_remove_child(self, index);
}

- (void)setChildren:(NSArray<NSXMLNode *> *)children {
    xml_set_children(self, children);
}

- (void)addChild:(NSXMLNode *)child {
    xml_insert_children(self, @[ child ], _children.count);
}

- (void)replaceChildAtIndex:(NSUInteger)index withNode:(NSXMLNode *)node {
    xml_replace_child(self, index, node);
}

- (NSData *)XMLData {
    return [self XMLDataWithOptions:0];
}

- (NSData *)XMLDataWithOptions:(NSUInteger)options {
    return [[self XMLStringWithOptions:options] dataUsingEncoding:xml_encoding(_characterEncoding) allowLossyConversion:YES];
}

- (BOOL)validateAndReturnError:(NSError **)error {
    return YES;
}

- (id)objectByApplyingXSLT:(NSData *)xslt arguments:(NSDictionary<NSString *, NSString *> *)arguments error:(NSError **)error {
    if (error != NULL) {
        *error = [NSError errorWithDomain:NSCocoaErrorDomain code:NSFeatureUnsupportedError userInfo:nil];
    }
    return nil;
}

- (id)objectByApplyingXSLTString:(NSString *)xslt arguments:(NSDictionary<NSString *, NSString *> *)arguments error:(NSError **)error {
    return [self objectByApplyingXSLT:[xslt dataUsingEncoding:NSUTF8StringEncoding] arguments:arguments error:error];
}

- (id)objectByApplyingXSLTAtURL:(NSURL *)xsltURL arguments:(NSDictionary<NSString *, NSString *> *)arguments error:(NSError **)error {
    return [self objectByApplyingXSLT:[NSData data] arguments:arguments error:error];
}

@end

extern const char darwin_nsxml_node_class[] __asm__("_OBJC_CLASS_$_NSXMLNode");
extern const char darwin_nsxml_node_metaclass[] __asm__("_OBJC_METACLASS_$_NSXMLNode");
extern const char darwin_nsxml_element_class[] __asm__("_OBJC_CLASS_$_NSXMLElement");
extern const char darwin_nsxml_element_metaclass[] __asm__("_OBJC_METACLASS_$_NSXMLElement");
extern const char darwin_nsxml_document_class[] __asm__("_OBJC_CLASS_$_NSXMLDocument");
extern const char darwin_nsxml_document_metaclass[] __asm__("_OBJC_METACLASS_$_NSXMLDocument");

DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSXMLNode", darwin_nsxml_node_class)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSXMLNode", darwin_nsxml_node_metaclass)
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSXMLElement", darwin_nsxml_element_class)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSXMLElement", darwin_nsxml_element_metaclass)
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSXMLDocument", darwin_nsxml_document_class)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSXMLDocument", darwin_nsxml_document_metaclass)

#endif
