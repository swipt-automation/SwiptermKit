#import "store.h"
#import <Security/SecRequirementPriv.h>

extern CFArrayRef SecCertificateCopyOrganizationalUnit(SecCertificateRef);
extern OSStatus SecCertificateIsSelfSigned(SecCertificateRef, Boolean *);
extern SecPolicyRef SecPolicyCreateAppleSoftwareSigning(void);
extern SecPolicyRef SecPolicyCreateCodeSigning(void);
extern void SecPolicySetOptionsValue(SecPolicyRef, CFStringRef, CFTypeRef);
extern OSStatus SecTrustedApplicationValidateWithPath(SecTrustedApplicationRef, const char *);

static SecTrustSettingsResult codeSigningSetting(SecCertificateRef certificate, SecTrustSettingsDomain last,
                                                SecTrustSettingsKeyUsage keyUsage) {
    for (SecTrustSettingsDomain domain = kSecTrustSettingsDomainUser; domain <= last; domain++) {
        CFArrayRef values = NULL;
        OSStatus status = SecTrustSettingsCopyTrustSettings(certificate, domain, &values);
        if (status == errSecItemNotFound || status == errSecNoTrustSettings) continue;
        if (status) return kSecTrustSettingsResultDeny;
        NSArray *settings = CFBridgingRelease(values);
        if (!settings.count) return kSecTrustSettingsResultTrustRoot;

        for (NSDictionary *setting in settings) {
            if (setting[Obj(kSecTrustSettingsPolicyString)]) continue;
            NSNumber *usage = setting[Obj(kSecTrustSettingsKeyUsage)];
            if (usage && usage.unsignedIntValue != kSecTrustSettingsKeyUseAny && usage.unsignedIntValue != keyUsage) continue;
            SecPolicyRef policy = Ref(SecPolicyRef, setting[Obj(kSecTrustSettingsPolicy)]);
            if (policy) {
                NSDictionary *properties = CFBridgingRelease(SecPolicyCopyProperties(policy));
                if (![properties[Obj(kSecPolicyOid)] isEqual:Obj(kSecPolicyAppleCodeSigning)]) continue;
            }
            id app = setting[Obj(kSecTrustSettingsApplication)];
            if (app && SecTrustedApplicationValidateWithPath(Ref(SecTrustedApplicationRef, app), NULL)) continue;
            unsigned result = [setting[Obj(kSecTrustSettingsResult)] unsignedIntValue] ?: kSecTrustSettingsResultTrustRoot;
            if (result != kSecTrustSettingsResultUnspecified) return result;
        }
    }
    return kSecTrustSettingsResultUnspecified;
}

SecTrustSettingsResult requirementTrustSetting(SecCertificateRef certificate, bool isAnchor) {
    SecTrustSettingsDomain last = isAnchor ? kSecTrustSettingsDomainSystem : kSecTrustSettingsDomainAdmin;
    return codeSigningSetting(certificate, last, kSecTrustSettingsKeyUseAny);
}

static OSStatus verifyTeam(SecTrustRef trust, CFStringRef teamID) {
    // SecStaticCode::isAppleDeveloperCert limits team ID checks to these Apple signing identities.
    static SecRequirementRef developer;
    static OSStatus parseStatus;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        parseStatus = SecRequirementCreateWithString(CFSTR(
            "anchor apple generic and (certificate leaf[field.1.2.840.113635.100.6.1.2] exists"
            " or certificate leaf[field.1.2.840.113635.100.6.1.12] exists"
            " or (certificate 1[field.1.2.840.113635.100.6.2.6] exists"
            " and certificate leaf[field.1.2.840.113635.100.6.1.13] exists)"
            " or certificate leaf[field.1.2.840.113635.100.6.1.7] exists"
            " or certificate leaf[field.1.2.840.113635.100.6.1.4] exists)"), 0, &developer);
    });
    if (parseStatus) return parseStatus;
    NSArray *chain = CFBridgingRelease(SecTrustCopyCertificateChain(trust));
    if (!chain.count) return errSecCSSignatureFailed;
    OSStatus status = SecRequirementEvaluate(developer, Ref(CFArrayRef, chain), NULL, 0);
    if (status == errSecCSReqFailed) return errSecSuccess;
    if (status) return status;
    SecCertificateRef leaf = Ref(SecCertificateRef, chain.firstObject);
    NSArray *units = CFBridgingRelease(SecCertificateCopyOrganizationalUnit(leaf));
    return units.count && ![units.firstObject isEqual:Obj(teamID)] ? errSecCSBadTeamIdentifier : errSecSuccess;
}

static OSStatus verifyChain(SecTrustRef trust, NSArray *certificates, CFDateRef timestamp, SecCSFlags flags,
                            uint32_t signatureFlags, NSArray *policies) {
    OSStatus status = 0;
    if (flags & kSecCSNoNetworkAccess) status = SecTrustSetNetworkFetchAllowed(trust, false);
    if (!status && timestamp) status = SecTrustSetVerifyDate(trust, timestamp);
    if (status) return status;

    SecTrustSettingsResult setting = kSecTrustSettingsResultUnspecified;
    if (!(flags & kSecCSUseSoftwareSigningCert)) {
        setting = codeSigningSetting(Ref(SecCertificateRef, certificates.firstObject), kSecTrustSettingsDomainAdmin,
                                     kSecTrustSettingsKeyUseSignature);
        if (setting == kSecTrustSettingsResultDeny) return errSecTrustSettingDeny;
    }

    id anchor = nil;
    if (setting == kSecTrustSettingsResultTrustRoot || setting == kSecTrustSettingsResultTrustAsRoot) {
        anchor = certificates.firstObject;
    } else if (!(flags & kSecCSCheckTrustedAnchors)) {
        // SecStaticCode::verifySignature uses CSSM_TP_ACTION_IMPLICIT_ANCHORS for static file verification.
        Boolean selfSigned = false;
        status = SecCertificateIsSelfSigned(Ref(SecCertificateRef, certificates.lastObject), &selfSigned);
        if (status) return status;
        if (selfSigned) anchor = certificates.lastObject;
    }
    if (anchor) {
        CFArrayRef existing = NULL;
        status = SecTrustCopyCustomAnchorCertificates(trust, &existing);
        if (status) return status;
        NSArray *anchors = CFBridgingRelease(existing);
        if (!anchors) return errSecInternalComponent;
        if (![anchors containsObject:anchor]) {
            NSArray *extended = [anchors arrayByAddingObject:anchor];
            status = SecTrustSetAnchorCertificates(trust, Ref(CFArrayRef, extended));
            if (status) return status;
        }
    }

    bool checkExpiration = timestamp || (flags & kSecCSConsiderExpiration) ||
                           (signatureFlags & kSecCodeSignatureForceExpiration);
    for (;;) {
        CFErrorRef error = NULL;
        if (SecTrustEvaluateWithError(trust, &error)) return errSecSuccess;
        NSError *failure = CFBridgingRelease(error);
        status = (OSStatus)failure.code ?: errSecNotTrusted;
        if (checkExpiration || (status != errSecCertificateExpired && status != errSecCertificateNotValidYet))
            return status;

        // Without a secure timestamp macOS retries a date failure with CSSM_TP_ACTION_ALLOW_EXPIRED.
        checkExpiration = true;
        SecPolicySetOptionsValue(Ref(SecPolicyRef, policies.firstObject), CFSTR("TemporalValidity"), kCFBooleanFalse);
        status = SecTrustSetPolicies(trust, Ref(CFArrayRef, policies));
        if (status) return status;
    }
}

SEC OSStatus swipterm_codesign_verify_trust(CFArrayRef certificates, CFDateRef timestamp, SecCSFlags flags,
                                            uint32_t signatureFlags, CFStringRef teamID) {
    if (!certificates || !CFArrayGetCount(certificates)) return errSecCSSignatureFailed;
    bool software = flags & kSecCSUseSoftwareSigningCert;
    id policy = CFBridgingRelease(software ? SecPolicyCreateAppleSoftwareSigning() : SecPolicyCreateCodeSigning());
    if (!policy) return errSecInternalComponent;
    if (!software) {
        // SecPolicyCreateCodeSigning also accepts anyExtendedKeyUsage on iOS.
        SecPolicySetOptionsValue(Ref(SecPolicyRef, policy), CFSTR("ExtendedKeyUsage"), CFSTR("1.3.6.1.5.5.7.3.3"));
    }
    NSArray *policies = @[policy];
    if (!software && (flags & (kSecCSNoNetworkAccess | kSecCSEnforceRevocationChecks))) {
        CFOptionFlags options = (flags & kSecCSNoNetworkAccess) ? kSecRevocationNetworkAccessDisabled
                                                               : kSecRevocationUseAnyAvailableMethod;
        id revocation = CFBridgingRelease(SecPolicyCreateRevocation(options));
        if (!revocation) return errSecInternalComponent;
        policies = @[policy, revocation];
    }
    SecTrustRef trust = NULL;
    OSStatus status = SecTrustCreateWithCertificates(certificates, Ref(CFArrayRef, policies), &trust);
    if (status) return status;
    status = verifyChain(trust, Obj(certificates), timestamp, flags, signatureFlags, policies);
    if (!status && teamID) status = verifyTeam(trust, teamID);
    CFRelease(trust);
    return status;
}
