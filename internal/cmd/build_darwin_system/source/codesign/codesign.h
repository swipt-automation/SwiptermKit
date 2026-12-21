#pragma once

#import "tool.h"
#import <Security/SecCodeSigner.h>
#import <Security/SecStaticCodePriv.h>

typedef struct {
    int verbose;
    const char *entitlements;
    const char *requirements;
    const char *certificates;
    const char *cms;
    const char *directory;
    bool der;
    bool xml;
    bool skip_validation;
    bool lightweight;
} display_options;

extern const char *const digest_names[];
NSString *hex_string(NSData *data);
NSData *encode_constraint(NSDictionary *requirements, int category);
OSStatus display(SecStaticCodeRef code, const display_options *options);
