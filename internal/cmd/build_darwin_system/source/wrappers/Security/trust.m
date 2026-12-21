#import "store.h"
#include <sys/stat.h>
#include <dlfcn.h>

extern OSStatus SecTrustSetKeychainsAllowed(SecTrustRef, Boolean);
extern OSStatus SecCertificateIsSelfSigned(SecCertificateRef, Boolean *);
extern OSStatus SecTrustedApplicationValidateWithPath(SecTrustedApplicationRef, const char *);

static const unsigned char anchors[] = {
#embed SECURITY_ANCHORS
};

NSData *certificateData(SecCertificateRef cert) {
    return CFBridgingRelease(SecCertificateCopyData(cert));
}

SecCertificateRef certificateFromData(NSData *data) {
    return data ? SecCertificateCreateWithData(NULL, Ref(CFDataRef, data)) : NULL;
}

static NSDictionary *trustRecord(SecCertificateRef cert, NSArray *settings, NSDate *date) {
    NSData *issuer = CFBridgingRelease(SecCertificateCopyNormalizedIssuerSequence(cert));
    NSData *serial = CFBridgingRelease(SecCertificateCopySerialNumberData(cert, NULL));
    if (!issuer || !serial) return nil;
    return @{@"issuerName": issuer, @"serialNumber": serial, @"modDate": date,
             @"certificate": certificateData(cert), @"trustSettings": settings};
}

static NSDictionary *systemTrust(void) {
    static NSDictionary *roots;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *pem = [[NSString alloc] initWithBytes:anchors length:sizeof(anchors) encoding:NSUTF8StringEncoding];
        NSMutableDictionary *entries = [NSMutableDictionary dictionary];
        for (NSString *part in [pem componentsSeparatedByString:@"-----BEGIN CERTIFICATE-----"]) {
            NSRange end = [part rangeOfString:@"-----END CERTIFICATE-----"];
            if (end.location == NSNotFound) continue;
            NSData *der = [[NSData alloc] initWithBase64EncodedString:[part substringToIndex:end.location]
                                                            options:NSDataBase64DecodingIgnoreUnknownCharacters];
            SecCertificateRef cert = certificateFromData(der);
            if (!cert) return;
            NSDictionary *record = trustRecord(cert, @[], [NSDate dateWithTimeIntervalSinceReferenceDate:0]);
            CFRelease(cert);
            if (!record) return;
            entries[digestString(der)] = record;
        }
        if (entries.count) roots = [entries copy];
    });
    return roots;
}

static NSString *trustPath(SecTrustSettingsDomain domain) {
    if (domain > kSecTrustSettingsDomainAdmin) return nil;
    return [storeDirectory(domain == kSecTrustSettingsDomainAdmin) stringByAppendingPathComponent:@"TrustSettings.plist"];
}

static NSDictionary *trustList(SecTrustSettingsDomain domain) {
    if (domain == kSecTrustSettingsDomainSystem) return systemTrust();
    return decodeStore(storeRead(trustPath(domain)))[@"trustList"];
}

static NSData *representation(NSDictionary *entries) {
    return [NSPropertyListSerialization dataWithPropertyList:@{@"trustVersion": @1, @"trustList": entries}
                                                     format:NSPropertyListXMLFormat_v1_0 options:0 error:NULL];
}

static OSStatus updateTrust(SecTrustSettingsDomain domain, OSStatus (^body)(NSMutableDictionary *entries)) {
    if (domain > kSecTrustSettingsDomainSystem) return errSecParam;
    if (domain == kSecTrustSettingsDomainSystem) return errSecReadOnly;
    if (domain == kSecTrustSettingsDomainAdmin && geteuid()) return errSecAuthFailed;
    NSString *path = trustPath(domain);
    return storeLocked(path, ^OSStatus{
        NSMutableDictionary *entries = [trustList(domain) mutableCopy] ?: [NSMutableDictionary dictionary];
        OSStatus status = body(entries);
        if (status) return status;
        status = storeWrite(path, representation(entries));
        if (!status && domain == kSecTrustSettingsDomainAdmin && chmod(path.fileSystemRepresentation, 0644)) return errSecIO;
        return status;
    });
}

static NSArray *serializeSettings(id value, bool encode) {
    if (!value) return @[];
    if ([value isKindOfClass:NSDictionary.class]) value = @[value];
    if (![value isKindOfClass:NSArray.class]) return nil;
    NSMutableArray *settings = [NSMutableArray array];
    for (NSDictionary *constraint in value) {
        if (![constraint isKindOfClass:NSDictionary.class]) return nil;
        NSMutableDictionary *entry = [constraint mutableCopy];
        NSNumber *result = entry[Obj(kSecTrustSettingsResult)];
        if (result && (![result isKindOfClass:NSNumber.class] || result.unsignedIntValue < kSecTrustSettingsResultTrustRoot ||
                       result.unsignedIntValue > kSecTrustSettingsResultUnspecified)) return nil;
        id policy = entry[Obj(kSecTrustSettingsPolicy)];
        if (policy) {
            if (encode) {
                if (CFGetTypeID(Ref(CFTypeRef, policy)) != SecPolicyGetTypeID()) return nil;
                policy = CFBridgingRelease(SecPolicyCopyProperties(Ref(SecPolicyRef, policy)));
            } else {
                if (![policy isKindOfClass:NSDictionary.class] || !policy[Obj(kSecPolicyOid)]) return nil;
                policy = CFBridgingRelease(SecPolicyCreateWithProperties(Ref(CFTypeRef, policy[Obj(kSecPolicyOid)]),
                                                                         Ref(CFDictionaryRef, policy)));
            }
            if (!policy) return nil;
            entry[Obj(kSecTrustSettingsPolicy)] = policy;
        }
        [settings addObject:entry];
    }
    return settings;
}

SEC OSStatus SecTrustSettingsCopyCertificates(SecTrustSettingsDomain domain, CFArrayRef *out) {
    if (domain > kSecTrustSettingsDomainSystem) return errSecParam;
    NSDictionary *list = trustList(domain);
    if (!list.count) return domain == kSecTrustSettingsDomainSystem ? errSecDecode : errSecNoTrustSettings;
    NSMutableArray *certificates = [NSMutableArray arrayWithCapacity:list.count];
    for (NSString *hash in [list.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        id cert = CFBridgingRelease(certificateFromData(list[hash][@"certificate"]));
        if (!cert) return errSecDecode;
        [certificates addObject:cert];
    }
    if (out) *out = CopyRef(CFArrayRef, certificates);
    return 0;
}

SEC OSStatus SecTrustCopyAnchorCertificates(CFArrayRef *out) {
    return SecTrustSettingsCopyCertificates(kSecTrustSettingsDomainSystem, out);
}

SEC OSStatus SecTrustSettingsCopyTrustSettings(SecCertificateRef cert, SecTrustSettingsDomain domain, CFArrayRef *out) {
    NSDictionary *record = trustList(domain)[digestString(certificateData(cert))];
    if (!record) return errSecItemNotFound;
    NSArray *settings = serializeSettings(record[@"trustSettings"], false);
    if (!settings) return errSecDecode;
    *out = CopyRef(CFArrayRef, settings);
    return 0;
}

SEC OSStatus SecTrustSettingsCopyModificationDate(SecCertificateRef cert, SecTrustSettingsDomain domain, CFDateRef *out) {
    NSDate *date = trustList(domain)[digestString(certificateData(cert))][@"modDate"];
    if (!date) return errSecItemNotFound;
    *out = CopyRef(CFDateRef, date);
    return 0;
}

static OSStatus setRecord(NSMutableDictionary *entries, SecCertificateRef cert, CFTypeRef settings) {
    NSArray *values = serializeSettings(Obj(settings), true);
    if (!values || ![NSPropertyListSerialization propertyList:values isValidForFormat:NSPropertyListXMLFormat_v1_0])
        return errSecParam;
    Boolean root = false;
    OSStatus status = SecCertificateIsSelfSigned(cert, &root);
    if (status) return status;
    if (!values.count && !root) return errSecParam;
    for (NSDictionary *entry in values) {
        unsigned result = [entry[Obj(kSecTrustSettingsResult)] unsignedIntValue] ?: kSecTrustSettingsResultTrustRoot;
        if ((!root && result == kSecTrustSettingsResultTrustRoot) ||
            (root && result == kSecTrustSettingsResultTrustAsRoot)) return errSecParam;
    }
    NSDictionary *record = trustRecord(cert, values, NSDate.date);
    if (!record) return errSecDecode;
    entries[digestString(record[@"certificate"])] = record;
    return 0;
}

SEC OSStatus SecTrustSettingsSetTrustSettings(SecCertificateRef cert, SecTrustSettingsDomain domain, CFTypeRef settings) {
    return updateTrust(domain, ^OSStatus(NSMutableDictionary *entries) { return setRecord(entries, cert, settings); });
}

SEC OSStatus SecTrustSettingsRemoveTrustSettings(SecCertificateRef cert, SecTrustSettingsDomain domain) {
    return updateTrust(domain, ^OSStatus(NSMutableDictionary *entries) {
        NSString *key = digestString(certificateData(cert));
        if (!entries[key]) return errSecItemNotFound;
        [entries removeObjectForKey:key];
        return 0;
    });
}

SEC OSStatus SecTrustSettingsCreateExternalRepresentation(SecTrustSettingsDomain domain, CFDataRef *out) {
    if (domain > kSecTrustSettingsDomainSystem) return errSecParam;
    NSDictionary *entries = trustList(domain);
    if (!entries.count) return domain == kSecTrustSettingsDomainSystem ? errSecDecode : errSecNoTrustSettings;
    NSData *data = representation(entries);
    if (!data) return errSecDecode;
    *out = CopyRef(CFDataRef, data);
    return 0;
}

SEC OSStatus SecTrustSettingsSetTrustSettingsExternal(CFDataRef input, SecCertificateRef cert, CFTypeRef settings,
                                                      CFDataRef *out) {
    NSMutableDictionary *entries = input ? decodeStore(Obj(input))[@"trustList"] : [NSMutableDictionary dictionary];
    if (![entries isKindOfClass:NSMutableDictionary.class]) return errSecDecode;
    OSStatus status = cert ? setRecord(entries, cert, settings) : 0;
    if (!status) *out = CopyRef(CFDataRef, representation(entries));
    return status;
}

SEC OSStatus SecTrustSettingsImportExternalRepresentation(SecTrustSettingsDomain domain, CFDataRef input) {
    NSDictionary *document = decodeStore(Obj(input));
    NSDictionary *entries = document[@"trustList"];
    if (![document[@"trustVersion"] isEqual:@1] || ![entries isKindOfClass:NSDictionary.class]) return errSecDecode;
    for (NSString *hash in entries) {
        NSDictionary *record = entries[hash];
        if (![record isKindOfClass:NSDictionary.class] || ![record[@"modDate"] isKindOfClass:NSDate.class] ||
            !serializeSettings(record[@"trustSettings"], false)) return errSecDecode;
        NSData *bytes = record[@"certificate"] ?: systemTrust()[hash][@"certificate"];
        if (![bytes isKindOfClass:NSData.class] || ![digestString(bytes) isEqual:hash]) return errSecDecode;
        SecCertificateRef cert = certificateFromData(bytes);
        if (!cert) return errSecDecode;
        Boolean root = false;
        OSStatus status = SecCertificateIsSelfSigned(cert, &root);
        CFRelease(cert);
        if (status) return status;
        if (!root && ![record[@"trustSettings"] count]) return errSecParam;
        for (NSDictionary *constraint in record[@"trustSettings"]) {
            unsigned result = [constraint[Obj(kSecTrustSettingsResult)] unsignedIntValue] ?: kSecTrustSettingsResultTrustRoot;
            if ((!root && result == kSecTrustSettingsResultTrustRoot) ||
                (root && result == kSecTrustSettingsResultTrustAsRoot)) return errSecParam;
        }
        [entries[hash] setObject:bytes forKey:@"certificate"];
    }
    return updateTrust(domain, ^OSStatus(NSMutableDictionary *list) {
        [list setDictionary:entries];
        return 0;
    });
}

static bool matchesPolicy(NSDictionary *constraint, NSArray *policies) {
    id app = constraint[Obj(kSecTrustSettingsApplication)];
    if (app && SecTrustedApplicationValidateWithPath(Ref(SecTrustedApplicationRef, app), NULL)) return false;
    NSNumber *usage = constraint[Obj(kSecTrustSettingsKeyUsage)];
    if (usage && usage.unsignedIntValue != kSecTrustSettingsKeyUseAny &&
        !(usage.unsignedIntValue & kSecTrustSettingsKeyUseSignCert)) return false;
    NSDictionary *policy = constraint[Obj(kSecTrustSettingsPolicy)];
    NSString *name = constraint[Obj(kSecTrustSettingsPolicyString)];
    if (!policy && !name) return true;
    for (NSDictionary *properties in policies) {
        if (policy && ![properties[Obj(kSecPolicyOid)] isEqual:policy[Obj(kSecPolicyOid)]]) continue;
        if (name && ![properties[Obj(kSecPolicyName)] isEqual:name]) continue;
        return true;
    }
    return false;
}

static NSDictionary *defaultAnchors(void) {
    static NSDictionary *roots;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSDictionary *list = systemTrust();
        NSMutableDictionary *certs = [NSMutableDictionary dictionaryWithCapacity:list.count];
        for (NSString *key in list) certs[key] = CFBridgingRelease(certificateFromData(list[key][@"certificate"]));
        roots = [certs copy];
    });
    return roots;
}

SEC OSStatus SecTrustCreateWithCertificates(CFTypeRef input, CFTypeRef policy, SecTrustRef *out) {
    static typeof(&SecTrustCreateWithCertificates) create;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *library = dlopen("@host/System/Library/Frameworks/Security.framework/Versions/A/Security", RTLD_LAZY);
        if (library) create = dlsym(library, "SecTrustCreateWithCertificates");
    });
    if (!create) return errSecInternalComponent;
    SecTrustRef trust = NULL;
    OSStatus status = create(input, policy, &trust);
    if (status) return status;
    status = SecTrustSetKeychainsAllowed(trust, false);
    NSMutableDictionary *certs = [defaultAnchors() mutableCopy];
    if (!certs.count) status = errSecDecode;
    NSMutableArray *properties = [NSMutableArray array];
    CFArrayRef policies = NULL;
    if (!status) status = SecTrustCopyPolicies(trust, &policies);
    if (policies) {
        for (id entry in Obj(policies)) {
            id attributes = CFBridgingRelease(SecPolicyCopyProperties(Ref(SecPolicyRef, entry)));
            if (attributes) [properties addObject:attributes];
        }
        CFRelease(policies);
    }
    NSMutableSet *denied = [NSMutableSet set];
    for (int domain = kSecTrustSettingsDomainAdmin; domain >= 0 && !status; domain--) {
        NSDictionary *list = trustList((SecTrustSettingsDomain)domain);
        for (NSString *hash in list) {
            NSDictionary *record = list[hash];
            NSArray *constraints = record[@"trustSettings"];
            unsigned result = constraints.count ? kSecTrustSettingsResultUnspecified : kSecTrustSettingsResultTrustRoot;
            for (NSDictionary *constraint in constraints) {
                if (!matchesPolicy(constraint, properties)) continue;
                result = [constraint[Obj(kSecTrustSettingsResult)] unsignedIntValue] ?: kSecTrustSettingsResultTrustRoot;
                if (result != kSecTrustSettingsResultUnspecified) break;
            }
            if (result == kSecTrustSettingsResultDeny) {
                [denied addObject:hash];
                [certs removeObjectForKey:hash];
            } else if (result == kSecTrustSettingsResultTrustRoot || result == kSecTrustSettingsResultTrustAsRoot) {
                [denied removeObject:hash];
                certs[hash] = CFBridgingRelease(certificateFromData(record[@"certificate"]));
            }
        }
    }
    if (denied.count) {
        NSArray *chain = CFGetTypeID(input) == CFArrayGetTypeID() ? Obj(input) : @[Obj(input)];
        for (id cert in chain) {
            if ([denied containsObject:digestString(certificateData(Ref(SecCertificateRef, cert)))])
                status = errSecTrustSettingDeny;
        }
    }
    if (!status) status = SecTrustSetAnchorCertificates(trust, Ref(CFArrayRef, certs.allValues));
    if (!status) status = SecTrustSetAnchorCertificatesOnly(trust, true);
    if (status) CFRelease(trust);
    else *out = trust;
    return status;
}
