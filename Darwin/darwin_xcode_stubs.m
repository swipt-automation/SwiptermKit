#include <TargetConditionals.h>

#if !TARGET_OS_OSX

#include "darwin_internal.h"
#include "darwin_libc.h"

#import <Foundation/Foundation.h>

#include <dlfcn.h>
#include <mach-o/loader.h>
#include <stdlib.h>
#include <string.h>

enum : OSStatus {
    procNotFound = -600,
    errAEEventNotHandled = -1708,
    kLSUnknownErr = -10810,
    kLSApplicationNotFoundErr = -10814,
    errAuthorizationSuccess = 0,
    errAuthorizationDenied = -60005,
    errAuthorizationExternalizeNotAllowed = -60009,
    errAuthorizationInternalizeNotAllowed = -60010,
    errSecCSUnimplemented = -67072,
};

enum : uint32_t {
    kAuthorizationFlagExtendRights = 1U << 1,
    sessionHasTTY = 0x0020,
    typeNull = 0x6e756c6c,
};

static void stub_set_error(CFErrorRef *error, OSStatus status) {
    if (error != NULL) {
        *error = CFErrorCreate(NULL, kCFErrorDomainOSStatus, status, NULL);
    }
}

// MARK: - libswiftCore

static bool stub_isOSVersionAtLeastOrVariantVersionAtLeast(intptr_t major, intptr_t minor, intptr_t patch, intptr_t,
                                                           intptr_t, intptr_t) {
    return shim___isPlatformVersionAtLeast(PLATFORM_MACOS, (uint32_t)major, (uint32_t)minor, (uint32_t)patch) != 0;
}
DARWIN_SUPPLEMENT("$ss042_stdlib_isOSVersionAtLeastOrVariantVersiondE0yBi1_Bw_BwBwBwBwBwtF",
                  stub_isOSVersionAtLeastOrVariantVersionAtLeast)

// MARK: - libxcselect

static bool stub_xcselect_get_developer_dir_path(char *buffer, int size, bool *from_env, bool *from_command_line,
                                                 bool *from_default) {
    const char *environment = shim_getenv("DEVELOPER_DIR");
    const char *suffix = "";
    if (environment != NULL && environment[0] != 0) {
        size_t length = strlen(environment);
        if (length > 4 && strcmp(environment + length - 4, ".app") == 0) {
            suffix = "/Contents/Developer";
        }
    }
    bool use_environment = environment != NULL && environment[0] != 0;
    *from_env = use_environment;
    *from_command_line = false;
    *from_default = !use_environment;
    int written = use_environment ? snprintf(buffer, (size_t)size, "%s%s", environment, suffix)
                                  : snprintf(buffer, (size_t)size, "/Applications/Xcode.app/Contents/Developer");
    return written < size;
}
DARWIN_SUPPLEMENT("xcselect_get_developer_dir_path", stub_xcselect_get_developer_dir_path)

// MARK: - AppleSystemInfo

static CFStringRef stub_sysctl_string(const char *name) {
    char value[256];
    size_t size = sizeof(value);
    if (shim_sysctlbyname(name, value, &size, NULL, 0) != 0) {
        return NULL;
    }
    return CFStringCreateWithCString(NULL, value, kCFStringEncodingUTF8);
}

static uint64_t stub_sysctl_number(const char *name) {
    uint64_t value = 0;
    size_t size = sizeof(value);
    shim_sysctlbyname(name, &value, &size, NULL, 0);
    return size == sizeof(uint32_t) ? (uint32_t)value : value;
}

static CFStringRef stub_ASI_CopyComputerModelName(Boolean model_code) {
    return model_code ? stub_sysctl_string("hw.model") : CFSTR("Mac");
}
DARWIN_SUPPLEMENT("ASI_CopyComputerModelName", stub_ASI_CopyComputerModelName)

static CFStringRef stub_ASI_CopyFormattedSerialNumber(void) {
    return NULL;
}
DARWIN_SUPPLEMENT("ASI_CopyFormattedSerialNumber", stub_ASI_CopyFormattedSerialNumber)

static CFStringRef stub_ASI_CopyCurrentCPUDescription(void) {
    return stub_sysctl_string("machdep.cpu.brand_string");
}
DARWIN_SUPPLEMENT("ASI_CopyCurrentCPUDescription", stub_ASI_CopyCurrentCPUDescription)

static CFStringRef stub_ASI_GetCurrentCPUDescriptionWithFormat(int) {
    return stub_sysctl_string("machdep.cpu.brand_string");
}
DARWIN_SUPPLEMENT("ASI_GetCurrentCPUDescriptionWithFormat", stub_ASI_GetCurrentCPUDescriptionWithFormat)

static int stub_ASI_NumberOfCPUs(void) {
    return (int)stub_sysctl_number("hw.packages");
}
DARWIN_SUPPLEMENT("ASI_NumberOfCPUs", stub_ASI_NumberOfCPUs)

static uint32_t stub_ASI_SpeedInHz(void) {
    return 0;
}
DARWIN_SUPPLEMENT("ASI_CPUSpeedInHz", stub_ASI_SpeedInHz)
DARWIN_SUPPLEMENT("ASI_BusSpeedInHz", stub_ASI_SpeedInHz)

static uint64_t stub_ASI_PhysicalMemorySize(void) {
    return stub_sysctl_number("hw.memsize");
}
DARWIN_SUPPLEMENT("ASI_PhysicalMemorySize", stub_ASI_PhysicalMemorySize)

// MARK: - SystemConfiguration

static CFStringRef stub_SCDynamicStoreCopyConsoleUser(CFTypeRef, uid_t *uid, gid_t *gid) {
    uid_t user = shim_getuid();
    if (uid != NULL) {
        *uid = user;
    }
    if (gid != NULL) {
        *gid = shim_getgid();
    }
    struct passwd *entry = shim_getpwuid(user);
    return entry == NULL ? NULL : CFStringCreateWithCString(NULL, entry->pw_name, kCFStringEncodingUTF8);
}
DARWIN_SUPPLEMENT("SCDynamicStoreCopyConsoleUser", stub_SCDynamicStoreCopyConsoleUser)

// MARK: - Security: sessions and authorization

typedef struct {
    const char *name;
    size_t value_length;
    void *value;
    uint32_t flags;
} stub_authorization_item;

typedef struct {
    uint32_t count;
    stub_authorization_item *items;
} stub_authorization_rights;

static OSStatus stub_SessionGetInfo(uint32_t, uint32_t *session, uint32_t *attributes) {
    if (session != NULL) {
        auditinfo_addr_t info = {0};
        shim_getaudit_addr(&info, sizeof(info));
        *session = (uint32_t)info.ai_asid;
    }
    if (attributes != NULL) {
        *attributes = sessionHasTTY;
    }
    return errSecSuccess;
}
DARWIN_SUPPLEMENT("SessionGetInfo", stub_SessionGetInfo)

static OSStatus stub_AuthorizationCreate(const stub_authorization_rights *rights, const void *, uint32_t flags,
                                         void **authorization) {
    if (rights != NULL && rights->count > 0 && (flags & kAuthorizationFlagExtendRights) != 0) {
        return errAuthorizationDenied;
    }
    if (authorization != NULL) {
        *authorization = calloc(1, sizeof(uint64_t));
    }
    return errAuthorizationSuccess;
}
DARWIN_SUPPLEMENT("AuthorizationCreate", stub_AuthorizationCreate)

static OSStatus stub_AuthorizationFree(void *authorization, uint32_t) {
    free(authorization);
    return errAuthorizationSuccess;
}
DARWIN_SUPPLEMENT("AuthorizationFree", stub_AuthorizationFree)

static OSStatus stub_AuthorizationCopyRights(void *, const stub_authorization_rights *rights, const void *, uint32_t,
                                             stub_authorization_rights **authorized) {
    if (rights->count > 0) {
        if (authorized != NULL) {
            *authorized = NULL;
        }
        return errAuthorizationDenied;
    }
    if (authorized != NULL) {
        *authorized = calloc(1, sizeof(stub_authorization_rights));
    }
    return errAuthorizationSuccess;
}
DARWIN_SUPPLEMENT("AuthorizationCopyRights", stub_AuthorizationCopyRights)

static OSStatus stub_AuthorizationFreeItemSet(stub_authorization_rights *set) {
    free(set);
    return errAuthorizationSuccess;
}
DARWIN_SUPPLEMENT("AuthorizationFreeItemSet", stub_AuthorizationFreeItemSet)

static OSStatus stub_AuthorizationMakeExternalForm(void *, void *) {
    return errAuthorizationExternalizeNotAllowed;
}
DARWIN_SUPPLEMENT("AuthorizationMakeExternalForm", stub_AuthorizationMakeExternalForm)

static OSStatus stub_AuthorizationCreateFromExternalForm(const void *, void **authorization) {
    *authorization = NULL;
    return errAuthorizationInternalizeNotAllowed;
}
DARWIN_SUPPLEMENT("AuthorizationCreateFromExternalForm", stub_AuthorizationCreateFromExternalForm)

static OSStatus stub_AuthorizationExecuteWithPrivileges(void *, const char *, uint32_t, char *const *, FILE **) {
    return errAuthorizationDenied;
}
DARWIN_SUPPLEMENT("AuthorizationExecuteWithPrivileges", stub_AuthorizationExecuteWithPrivileges)

static OSStatus stub_AuthorizationRightGet(const char *, CFDictionaryRef *definition) {
    if (definition != NULL) {
        *definition = NULL;
    }
    return errAuthorizationDenied;
}
DARWIN_SUPPLEMENT("AuthorizationRightGet", stub_AuthorizationRightGet)

static OSStatus stub_AuthorizationRightSet(void *, const char *, CFTypeRef, CFStringRef, CFBundleRef, CFStringRef) {
    return errAuthorizationDenied;
}
DARWIN_SUPPLEMENT("AuthorizationRightSet", stub_AuthorizationRightSet)

// MARK: - Security: keychains

static OSStatus stub_SecKeychainCopySearchList(CFArrayRef *list) {
    *list = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
    return errSecSuccess;
}
DARWIN_SUPPLEMENT("SecKeychainCopySearchList", stub_SecKeychainCopySearchList)

static OSStatus stub_SecKeychainSetSearchList(CFArrayRef) {
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecKeychainSetSearchList", stub_SecKeychainSetSearchList)

static OSStatus stub_SecKeychainCopyDefault(CFTypeRef *keychain) {
    *keychain = NULL;
    return errSecNoDefaultKeychain;
}
DARWIN_SUPPLEMENT("SecKeychainCopyDefault", stub_SecKeychainCopyDefault)

static OSStatus stub_SecKeychainOpen(const char *, CFTypeRef *keychain) {
    *keychain = NULL;
    return errSecNoSuchKeychain;
}
DARWIN_SUPPLEMENT("SecKeychainOpen", stub_SecKeychainOpen)

static OSStatus stub_SecKeychainCreate(const char *, uint32_t, const void *, Boolean, CFTypeRef, CFTypeRef *keychain) {
    *keychain = NULL;
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecKeychainCreate", stub_SecKeychainCreate)

static OSStatus stub_SecKeychainDelete(CFTypeRef) {
    return errSecNoSuchKeychain;
}
DARWIN_SUPPLEMENT("SecKeychainDelete", stub_SecKeychainDelete)

static OSStatus stub_SecKeychainGetPath(CFTypeRef, uint32_t *, char *) {
    return errSecNoSuchKeychain;
}
DARWIN_SUPPLEMENT("SecKeychainGetPath", stub_SecKeychainGetPath)

static OSStatus stub_SecKeychainUnlock(CFTypeRef, uint32_t, const void *, Boolean) {
    return errSecNoSuchKeychain;
}
DARWIN_SUPPLEMENT("SecKeychainUnlock", stub_SecKeychainUnlock)

static OSStatus stub_SecKeychainSetSettings(CFTypeRef, const void *) {
    return errSecNoSuchKeychain;
}
DARWIN_SUPPLEMENT("SecKeychainSetSettings", stub_SecKeychainSetSettings)

static OSStatus stub_SecKeychainSetUserInteractionAllowed(Boolean) {
    return errSecSuccess;
}
DARWIN_SUPPLEMENT("SecKeychainSetUserInteractionAllowed", stub_SecKeychainSetUserInteractionAllowed)

static OSStatus stub_SecKeychainAddCallback(void *, uint32_t, void *) {
    return errSecSuccess;
}
DARWIN_SUPPLEMENT("SecKeychainAddCallback", stub_SecKeychainAddCallback)

static OSStatus stub_SecKeychainAddGenericPassword(CFTypeRef, uint32_t, const char *, uint32_t, const char *, uint32_t,
                                                   const void *, CFTypeRef *item) {
    if (item != NULL) {
        *item = NULL;
    }
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecKeychainAddGenericPassword", stub_SecKeychainAddGenericPassword)

static OSStatus stub_SecKeychainAddInternetPassword(CFTypeRef, uint32_t, const char *, uint32_t, const char *, uint32_t,
                                                    const char *, uint32_t, const char *, uint16_t, uint32_t, uint32_t,
                                                    uint32_t, const void *, CFTypeRef *item) {
    if (item != NULL) {
        *item = NULL;
    }
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecKeychainAddInternetPassword", stub_SecKeychainAddInternetPassword)

static OSStatus stub_SecKeychainFindGenericPassword(CFTypeRef, uint32_t, const char *, uint32_t, const char *,
                                                    uint32_t *length, void **data, CFTypeRef *item) {
    if (length != NULL) {
        *length = 0;
    }
    if (data != NULL) {
        *data = NULL;
    }
    if (item != NULL) {
        *item = NULL;
    }
    return errSecItemNotFound;
}
DARWIN_SUPPLEMENT("SecKeychainFindGenericPassword", stub_SecKeychainFindGenericPassword)

static OSStatus stub_SecKeychainFindInternetPassword(CFTypeRef, uint32_t, const char *, uint32_t, const char *,
                                                     uint32_t, const char *, uint32_t, const char *, uint16_t, uint32_t,
                                                     uint32_t, uint32_t *length, void **data, CFTypeRef *item) {
    if (length != NULL) {
        *length = 0;
    }
    if (data != NULL) {
        *data = NULL;
    }
    if (item != NULL) {
        *item = NULL;
    }
    return errSecItemNotFound;
}
DARWIN_SUPPLEMENT("SecKeychainFindInternetPassword", stub_SecKeychainFindInternetPassword)

static OSStatus stub_SecKeychainItemCopyContent(CFTypeRef, uint32_t *, void *, uint32_t *, void **) {
    return errSecInvalidItemRef;
}
DARWIN_SUPPLEMENT("SecKeychainItemCopyContent", stub_SecKeychainItemCopyContent)

static OSStatus stub_SecKeychainItemModifyContent(CFTypeRef, const void *, uint32_t, const void *) {
    return errSecInvalidItemRef;
}
DARWIN_SUPPLEMENT("SecKeychainItemModifyContent", stub_SecKeychainItemModifyContent)
DARWIN_SUPPLEMENT("SecKeychainItemModifyAttributesAndData", stub_SecKeychainItemModifyContent)

static OSStatus stub_SecKeychainItemDelete(CFTypeRef) {
    return errSecInvalidItemRef;
}
DARWIN_SUPPLEMENT("SecKeychainItemDelete", stub_SecKeychainItemDelete)

static OSStatus stub_SecKeychainItemFreeContent(void *, void *) {
    return errSecSuccess;
}
DARWIN_SUPPLEMENT("SecKeychainItemFreeContent", stub_SecKeychainItemFreeContent)

static OSStatus stub_SecAccessCreate(CFStringRef, CFArrayRef, CFTypeRef *access) {
    *access = NULL;
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecAccessCreate", stub_SecAccessCreate)

static OSStatus stub_SecAccessCopyACLList(CFTypeRef, CFArrayRef *list) {
    *list = NULL;
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecAccessCopyACLList", stub_SecAccessCopyACLList)

static OSStatus stub_SecACLCopyContents(CFTypeRef, CFArrayRef *applications, CFStringRef *description, uint16_t *) {
    *applications = NULL;
    *description = NULL;
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecACLCopyContents", stub_SecACLCopyContents)

static OSStatus stub_SecACLSetContents(CFTypeRef, CFArrayRef, CFStringRef, uint16_t) {
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecACLSetContents", stub_SecACLSetContents)

static OSStatus stub_SecTrustedApplicationCreateFromPath(const char *, CFTypeRef *application) {
    *application = NULL;
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecTrustedApplicationCreateFromPath", stub_SecTrustedApplicationCreateFromPath)

static OSStatus stub_SecTrustedApplicationCreateFromRequirement(const char *, CFTypeRef, CFTypeRef *application) {
    *application = NULL;
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecTrustedApplicationCreateFromRequirement", stub_SecTrustedApplicationCreateFromRequirement)

// MARK: - Security: certificates, trust settings, code

static OSStatus stub_SecCertificateAddToKeychain(CFTypeRef, CFTypeRef) {
    return errSecNoDefaultKeychain;
}
DARWIN_SUPPLEMENT("SecCertificateAddToKeychain", stub_SecCertificateAddToKeychain)

static CFDictionaryRef stub_SecCertificateCopyValues(CFTypeRef, CFArrayRef, CFErrorRef *error) {
    stub_set_error(error, errSecUnimplemented);
    return NULL;
}
DARWIN_SUPPLEMENT("SecCertificateCopyValues", stub_SecCertificateCopyValues)

static OSStatus stub_SecIdentityCreateWithCertificate(CFTypeRef, CFTypeRef, CFTypeRef *identity) {
    *identity = NULL;
    return errSecItemNotFound;
}
DARWIN_SUPPLEMENT("SecIdentityCreateWithCertificate", stub_SecIdentityCreateWithCertificate)

static OSStatus stub_SecItemImport(CFDataRef, CFStringRef, uint32_t *, uint32_t *, uint32_t, const void *, CFTypeRef,
                                   CFArrayRef *items) {
    if (items != NULL) {
        *items = NULL;
    }
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecItemImport", stub_SecItemImport)

static OSStatus stub_SecItemExport(CFTypeRef, uint32_t, uint32_t, const void *, CFDataRef *data) {
    *data = NULL;
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecItemExport", stub_SecItemExport)

static OSStatus stub_SecTrustSettingsCopyCertificates(uint32_t, CFArrayRef *certificates) {
    if (certificates != NULL) {
        *certificates = NULL;
    }
    return errSecNoTrustSettings;
}
DARWIN_SUPPLEMENT("SecTrustSettingsCopyCertificates", stub_SecTrustSettingsCopyCertificates)

static OSStatus stub_SecTrustSettingsCopyTrustSettings(CFTypeRef, uint32_t, CFArrayRef *settings) {
    *settings = NULL;
    return errSecItemNotFound;
}
DARWIN_SUPPLEMENT("SecTrustSettingsCopyTrustSettings", stub_SecTrustSettingsCopyTrustSettings)

static OSStatus stub_SecTrustSettingsSetTrustSettings(CFTypeRef, uint32_t, CFTypeRef) {
    return errSecUnimplemented;
}
DARWIN_SUPPLEMENT("SecTrustSettingsSetTrustSettings", stub_SecTrustSettingsSetTrustSettings)

static OSStatus stub_SecTrustSettingsRemoveTrustSettings(CFTypeRef, uint32_t) {
    return errSecItemNotFound;
}
DARWIN_SUPPLEMENT("SecTrustSettingsRemoveTrustSettings", stub_SecTrustSettingsRemoveTrustSettings)

static OSStatus stub_SecCodeCopyGuestWithAttributes(CFTypeRef, CFDictionaryRef, uint32_t, CFTypeRef *guest) {
    *guest = NULL;
    return errSecCSUnimplemented;
}
DARWIN_SUPPLEMENT("SecCodeCopyGuestWithAttributes", stub_SecCodeCopyGuestWithAttributes)

// MARK: - CoreServices: Apple events

typedef struct {
    size_t size;
    uint8_t bytes[];
} stub_ae_storage;

typedef struct {
    uint32_t descriptorType;
    stub_ae_storage *dataHandle;
} stub_ae_desc;

static OSErr stub_AECreateDesc(uint32_t type, const void *data, long size, stub_ae_desc *result) {
    stub_ae_storage *storage = NULL;
    if (data != NULL && size > 0) {
        storage = malloc(sizeof(stub_ae_storage) + (size_t)size);
        storage->size = (size_t)size;
        memcpy(storage->bytes, data, (size_t)size);
    }
    *result = (stub_ae_desc){.descriptorType = type, .dataHandle = storage};
    return noErr;
}
DARWIN_SUPPLEMENT("AECreateDesc", stub_AECreateDesc)

static OSErr stub_AEDisposeDesc(stub_ae_desc *desc) {
    free(desc->dataHandle);
    *desc = (stub_ae_desc){.descriptorType = typeNull};
    return noErr;
}
DARWIN_SUPPLEMENT("AEDisposeDesc", stub_AEDisposeDesc)

static OSErr stub_AEGetDescData(const stub_ae_desc *desc, void *data, long maximum) {
    if (desc->dataHandle != NULL) {
        size_t size = desc->dataHandle->size < (size_t)maximum ? desc->dataHandle->size : (size_t)maximum;
        memcpy(data, desc->dataHandle->bytes, size);
    }
    return noErr;
}
DARWIN_SUPPLEMENT("AEGetDescData", stub_AEGetDescData)

static OSErr stub_CreateObjSpecifier(uint32_t, stub_ae_desc *, uint32_t, stub_ae_desc *, Boolean,
                                     stub_ae_desc *specifier) {
    *specifier = (stub_ae_desc){.descriptorType = typeNull};
    return errAEEventNotHandled;
}
DARWIN_SUPPLEMENT("CreateObjSpecifier", stub_CreateObjSpecifier)

static OSStatus stub_AESendMessage(const stub_ae_desc *, stub_ae_desc *reply, int32_t, long) {
    if (reply != NULL) {
        *reply = (stub_ae_desc){.descriptorType = typeNull};
    }
    return procNotFound;
}
DARWIN_SUPPLEMENT("AESendMessage", stub_AESendMessage)

static void stub_DebugAssert(OSType, uint32_t, const char *, const char *, const char *, const char *, long, void *) {
}
DARWIN_SUPPLEMENT("DebugAssert", stub_DebugAssert)

// MARK: - CoreServices: Launch Services

static OSStatus stub_LSOpenCFURLRef(CFURLRef, CFURLRef *launched) {
    if (launched != NULL) {
        *launched = NULL;
    }
    return kLSApplicationNotFoundErr;
}
DARWIN_SUPPLEMENT("LSOpenCFURLRef", stub_LSOpenCFURLRef)

static CFArrayRef stub_LSCopyApplicationURLsForBundleIdentifier(CFStringRef, CFErrorRef *error) {
    stub_set_error(error, kLSApplicationNotFoundErr);
    return NULL;
}
DARWIN_SUPPLEMENT("LSCopyApplicationURLsForBundleIdentifier", stub_LSCopyApplicationURLsForBundleIdentifier)

static CFArrayRef stub_LSCopyApplicationURLsForURL(CFURLRef, uint32_t) {
    return NULL;
}
DARWIN_SUPPLEMENT("LSCopyApplicationURLsForURL", stub_LSCopyApplicationURLsForURL)

static CFURLRef stub_LSCopyDefaultApplicationURL(CFTypeRef, uint32_t, CFErrorRef *error) {
    stub_set_error(error, kLSApplicationNotFoundErr);
    return NULL;
}
DARWIN_SUPPLEMENT("LSCopyDefaultApplicationURLForContentType", stub_LSCopyDefaultApplicationURL)
DARWIN_SUPPLEMENT("LSCopyDefaultApplicationURLForURL", stub_LSCopyDefaultApplicationURL)

static OSStatus stub_LSSetDefaultHandlerForURLScheme(CFStringRef, CFStringRef) {
    return kLSUnknownErr;
}
DARWIN_SUPPLEMENT("LSSetDefaultHandlerForURLScheme", stub_LSSetDefaultHandlerForURLScheme)

static OSStatus stub_LSRegisterURL(CFURLRef, Boolean) {
    return noErr;
}
DARWIN_SUPPLEMENT("LSRegisterURL", stub_LSRegisterURL)

static OSStatus stub__LSRegisterURLWithOptions(CFURLRef, uint32_t) {
    return noErr;
}
DARWIN_SUPPLEMENT("_LSRegisterURLWithOptions", stub__LSRegisterURLWithOptions)

static CFTypeRef stub__LSASNCreateWithPid(CFAllocatorRef, pid_t) {
    return NULL;
}
DARWIN_SUPPLEMENT("_LSASNCreateWithPid", stub__LSASNCreateWithPid)

static CFTypeRef stub__LSCopyLSASNForAuditToken(int32_t, audit_token_t) {
    return NULL;
}
DARWIN_SUPPLEMENT("_LSCopyLSASNForAuditToken", stub__LSCopyLSASNForAuditToken)

static CFTypeRef stub__LSGetCurrentApplicationASN(void) {
    return NULL;
}
DARWIN_SUPPLEMENT("_LSGetCurrentApplicationASN", stub__LSGetCurrentApplicationASN)

static CFTypeRef stub__LSCopyFrontApplication(int32_t) {
    return NULL;
}
DARWIN_SUPPLEMENT("_LSCopyFrontApplication", stub__LSCopyFrontApplication)
DARWIN_SUPPLEMENT("_LSCopyFrontUIApplication", stub__LSCopyFrontApplication)

static int stub__LSCompareASNs(int32_t, CFTypeRef left, CFTypeRef right) {
    return left == right || (left != NULL && right != NULL && CFEqual(left, right)) ? 0 : 1;
}
DARWIN_SUPPLEMENT("_LSCompareASNs", stub__LSCompareASNs)

static CFDictionaryRef stub__LSCopyApplicationInformation(int32_t, CFTypeRef, CFArrayRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("_LSCopyApplicationInformation", stub__LSCopyApplicationInformation)

static CFTypeRef stub__LSCopyApplicationInformationItem(int32_t, CFTypeRef, CFStringRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("_LSCopyApplicationInformationItem", stub__LSCopyApplicationInformationItem)

static OSStatus stub__LSSetApplicationInformationItem(int32_t, CFTypeRef, CFStringRef, CFTypeRef, CFDictionaryRef *) {
    return kLSUnknownErr;
}
DARWIN_SUPPLEMENT("_LSSetApplicationInformationItem", stub__LSSetApplicationInformationItem)

static CFArrayRef stub__LSCopyMatchingApplicationsWithItems(int32_t, CFIndex, CFTypeRef *, CFTypeRef *) {
    return NULL;
}
DARWIN_SUPPLEMENT("_LSCopyMatchingApplicationsWithItems", stub__LSCopyMatchingApplicationsWithItems)

static OSStatus stub__LSKillApplication(int32_t, CFTypeRef, Boolean) {
    return kLSUnknownErr;
}
DARWIN_SUPPLEMENT("_LSKillApplication", stub__LSKillApplication)

static void *stub__LSScheduleNotificationOnQueueWithBlock(int32_t, CFTypeRef, dispatch_queue_t, id) {
    return NULL;
}
DARWIN_SUPPLEMENT("_LSScheduleNotificationOnQueueWithBlock", stub__LSScheduleNotificationOnQueueWithBlock)

static OSStatus stub__LSModifyNotification(void *, uint32_t, const uint32_t *, uint32_t, const uint32_t *, CFTypeRef,
                                           CFTypeRef) {
    return kLSUnknownErr;
}
DARWIN_SUPPLEMENT("_LSModifyNotification", stub__LSModifyNotification)

static OSStatus stub__LSUnscheduleNotificationFunction(void *) {
    return noErr;
}
DARWIN_SUPPLEMENT("_LSUnscheduleNotificationFunction", stub__LSUnscheduleNotificationFunction)

// DTDeviceServices and XCTHarness wait for this completion before reporting the launch result.
static void stub__LSOpenURLsWithCompletionHandler(CFArrayRef, CFURLRef, CFDictionaryRef,
                                                  void (^completion)(CFTypeRef, Boolean, CFErrorRef)) {
    CFErrorRef error = NULL;
    stub_set_error(&error, kLSApplicationNotFoundErr);
    completion(NULL, false, error);
    CFRelease(error);
}
DARWIN_SUPPLEMENT("_LSOpenURLsWithCompletionHandler", stub__LSOpenURLsWithCompletionHandler)

static CFStringRef stub_UTCreateStringForOSType(OSType type) {
    uint8_t bytes[4] = {(uint8_t)(type >> 24), (uint8_t)(type >> 16), (uint8_t)(type >> 8), (uint8_t)type};
    return CFStringCreateWithBytes(NULL, bytes, type == 0 ? 0 : 4, kCFStringEncodingMacRoman, false);
}
DARWIN_SUPPLEMENT("UTCreateStringForOSType", stub_UTCreateStringForOSType)

static OSType stub_UTGetOSTypeFromString(CFStringRef string) {
    uint8_t bytes[4];
    if (CFStringGetLength(string) != 4 ||
        CFStringGetBytes(string, CFRangeMake(0, 4), kCFStringEncodingMacRoman, 0, false, bytes, 4, NULL) != 4) {
        return 0;
    }
    return (OSType)bytes[0] << 24 | (OSType)bytes[1] << 16 | (OSType)bytes[2] << 8 | bytes[3];
}
DARWIN_SUPPLEMENT("UTGetOSTypeFromString", stub_UTGetOSTypeFromString)

static NSString *stub_NSFileTypeForHFSTypeCode(OSType type) {
    return [NSString stringWithFormat:@"'%@'", CFBridgingRelease(stub_UTCreateStringForOSType(type))];
}
DARWIN_SUPPLEMENT("NSFileTypeForHFSTypeCode", stub_NSFileTypeForHFSTypeCode)

// MARK: - CoreServices: Metadata and backup

static CFTypeRef stub_MDQueryCreate(CFAllocatorRef, CFStringRef, CFArrayRef, CFArrayRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("MDQueryCreate", stub_MDQueryCreate)

static Boolean stub_MDQueryExecute(CFTypeRef, CFOptionFlags) {
    return false;
}
DARWIN_SUPPLEMENT("MDQueryExecute", stub_MDQueryExecute)

static void stub_MDQueryVoid(CFTypeRef) {
}
DARWIN_SUPPLEMENT("MDQueryStop", stub_MDQueryVoid)
DARWIN_SUPPLEMENT("MDQueryDisableUpdates", stub_MDQueryVoid)
DARWIN_SUPPLEMENT("MDQueryEnableUpdates", stub_MDQueryVoid)

static CFIndex stub_MDQueryGetResultCount(CFTypeRef) {
    return 0;
}
DARWIN_SUPPLEMENT("MDQueryGetResultCount", stub_MDQueryGetResultCount)

static const void *stub_MDQueryGetResultAtIndex(CFTypeRef, CFIndex) {
    return NULL;
}
DARWIN_SUPPLEMENT("MDQueryGetResultAtIndex", stub_MDQueryGetResultAtIndex)

static void *stub_MDQueryGetAttributeValueOfResultAtIndex(CFTypeRef, CFStringRef, CFIndex) {
    return NULL;
}
DARWIN_SUPPLEMENT("MDQueryGetAttributeValueOfResultAtIndex", stub_MDQueryGetAttributeValueOfResultAtIndex)

static CFTypeRef stub_MDItemCreateWithURL(CFAllocatorRef, CFURLRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("MDItemCreateWithURL", stub_MDItemCreateWithURL)

static CFTypeRef stub_MDItemCopyAttribute(CFTypeRef, CFStringRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("MDItemCopyAttribute", stub_MDItemCopyAttribute)

static CFDictionaryRef stub_MDItemCopyAttributes(CFTypeRef, CFArrayRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("MDItemCopyAttributes", stub_MDItemCopyAttributes)

static CFArrayRef stub_MDItemCopyAttributesBulk(CFArrayRef, CFArrayRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("MDItemCopyAttributesBulk", stub_MDItemCopyAttributesBulk)

static Boolean stub_CSBackupIsItemExcluded(CFURLRef, Boolean *by_path) {
    if (by_path != NULL) {
        *by_path = false;
    }
    return false;
}
DARWIN_SUPPLEMENT("CSBackupIsItemExcluded", stub_CSBackupIsItemExcluded)

static OSStatus stub_CSBackupSetItemExcluded(CFURLRef, Boolean, Boolean) {
    return noErr;
}
DARWIN_SUPPLEMENT("CSBackupSetItemExcluded", stub_CSBackupSetItemExcluded)

// MARK: - CoreFoundation, IOKit, DiskArbitration, DiskImages, DiskManagement

static CFDataRef stub_CFURLCreateBookmarkDataFromAliasRecord(CFAllocatorRef, CFDataRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("CFURLCreateBookmarkDataFromAliasRecord", stub_CFURLCreateBookmarkDataFromAliasRecord)

static CFURLRef stub_KextManagerCreateURLForBundleIdentifier(CFAllocatorRef, CFStringRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("KextManagerCreateURLForBundleIdentifier", stub_KextManagerCreateURLForBundleIdentifier)

static CFTypeRef stub_IOHIDEventCreateTouchSensitiveButtonEventWithRadius(CFAllocatorRef, uint64_t, double, double,
                                                                          double, double, double, double, uint32_t,
                                                                          uint32_t) {
    return NULL;
}
DARWIN_SUPPLEMENT("IOHIDEventCreateTouchSensitiveButtonEventWithRadius",
                  stub_IOHIDEventCreateTouchSensitiveButtonEventWithRadius)

static CFTypeRef stub_IOPPFGetProperty(CFStringRef) {
    return NULL;
}
DARWIN_SUPPLEMENT("IOPPFGetProperty", stub_IOPPFGetProperty)

static void stub_DAUnregisterApprovalCallback(CFTypeRef, void *, void *) {
}
DARWIN_SUPPLEMENT("DAUnregisterApprovalCallback", stub_DAUnregisterApprovalCallback)

static Boolean stub_DIIsInitialized(void) {
    return false;
}
DARWIN_SUPPLEMENT("DIIsInitialized", stub_DIIsInitialized)

static NSError *stub_DMNSError(int) {
    return nil;
}
DARWIN_SUPPLEMENT("DMNSError", stub_DMNSError)

// MARK: - CrashReporterSupport, login, DFRFoundation, MobileAsset, MobileGestalt

static CFStringRef stub_CRCopySanitizedPath(CFStringRef path) {
    return CFStringCreateCopy(NULL, path);
}
DARWIN_SUPPLEMENT("CRCopySanitizedPath", stub_CRCopySanitizedPath)

static void stub_CRDisableCrashReporting(void) {
}
DARWIN_SUPPLEMENT("CRDisableCrashReporting", stub_CRDisableCrashReporting)

static Boolean stub_CRIsAutoSubmitEnabled(void) {
    return false;
}
DARWIN_SUPPLEMENT("CRIsAutoSubmitEnabled", stub_CRIsAutoSubmitEnabled)

static void stub_SACSetScreenSaverCanRun(Boolean) {
}
DARWIN_SUPPLEMENT("SACSetScreenSaverCanRun", stub_SACSetScreenSaverCanRun)

static CGRect stub_DFRGetScreenRectForPlacement(int) {
    return (CGRect){0};
}
DARWIN_SUPPLEMENT("DFRGetScreenRectForPlacement", stub_DFRGetScreenRectForPlacement)

static void stub_DFRElementSetControlStripPresenceForIdentifier(NSString *, BOOL) {
}
DARWIN_SUPPLEMENT("DFRElementSetControlStripPresenceForIdentifier", stub_DFRElementSetControlStripPresenceForIdentifier)

static NSURL *stub_MAGetPallasUrlForType(NSString *) {
    return nil;
}
DARWIN_SUPPLEMENT("MAGetPallasUrlForType", stub_MAGetPallasUrlForType)

static NSArray *stub_MobileGestalt_copy_runnableArchitectures_obj(id) {
    return @[ @"arm64e", @"arm64" ];
}
DARWIN_SUPPLEMENT("MobileGestalt_copy_runnableArchitectures_obj", stub_MobileGestalt_copy_runnableArchitectures_obj)

// MARK: - Metal

__attribute__((ns_returns_retained)) static NSArray *stub_MTLCopyAllDevices(void) {
    void *(*create)(void) =
        dlsym(dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY), "MTLCreateSystemDefaultDevice");
    id device = CFBridgingRelease(create());
    return device == nil ? @[] : @[ device ];
}
DARWIN_SUPPLEMENT("MTLCopyAllDevices", stub_MTLCopyAllDevices)

__attribute__((ns_returns_retained)) static NSArray *stub_MTLCopyAllDevicesWithObserver(void **observer, id) {
    *observer = NULL;
    return stub_MTLCopyAllDevices();
}
DARWIN_SUPPLEMENT("MTLCopyAllDevicesWithObserver", stub_MTLCopyAllDevicesWithObserver)

static void stub_MTLRemoveDeviceObserver(id) {
}
DARWIN_SUPPLEMENT("MTLRemoveDeviceObserver", stub_MTLRemoveDeviceObserver)

// MARK: - libRosetta, liboah

static bool stub_false(void) {
    return false;
}
DARWIN_SUPPLEMENT("rosetta_is_translation_available", stub_false)
DARWIN_SUPPLEMENT("oah_is_translation_available", stub_false)
DARWIN_SUPPLEMENT("oah_is_current_process_translated", stub_false)

static bool stub_rosetta_is_process_translated(int) {
    return false;
}
DARWIN_SUPPLEMENT("rosetta_is_process_translated", stub_rosetta_is_process_translated)

static uint64_t stub_rosetta_get_version(void) {
    return 0;
}
DARWIN_SUPPLEMENT("rosetta_get_runtime_version", stub_rosetta_get_version)
DARWIN_SUPPLEMENT("rosetta_get_expected_version", stub_rosetta_get_version)

static const char *stub_rosetta_get_runtime_location(void) {
    return NULL;
}
DARWIN_SUPPLEMENT("rosetta_get_runtime_location", stub_rosetta_get_runtime_location)

static void *stub_aot_symbolication_session_create(void) {
    return NULL;
}
DARWIN_SUPPLEMENT("aot_symbolication_session_create", stub_aot_symbolication_session_create)

static void stub_aot_symbolication_session_destroy(void *) {
}
DARWIN_SUPPLEMENT("aot_symbolication_session_destroy", stub_aot_symbolication_session_destroy)

static bool stub_aot_init_shared_cache_info(void *, uint64_t, uint64_t, const void *, const void *) {
    return false;
}
DARWIN_SUPPLEMENT("aot_init_shared_cache_info", stub_aot_init_shared_cache_info)

static bool stub_aot_address_in_shared_cache(void *, uint64_t) {
    return false;
}
DARWIN_SUPPLEMENT("aot_address_in_shared_cache", stub_aot_address_in_shared_cache)

static bool stub_aot_get_x86_address_shared_cache(void *, uint64_t, uint64_t *) {
    return false;
}
DARWIN_SUPPLEMENT("aot_get_x86_address_shared_cache", stub_aot_get_x86_address_shared_cache)

static bool stub_aot_get_x86_address(void *, const void *, uint64_t, const void *, uint64_t *) {
    return false;
}
DARWIN_SUPPLEMENT("aot_get_x86_address", stub_aot_get_x86_address)

static int stub_aot_get_shared_cache_fragment_type(void *, uint64_t) {
    return 0;
}
DARWIN_SUPPLEMENT("aot_get_shared_cache_fragment_type", stub_aot_get_shared_cache_fragment_type)

// MARK: - String constants, with the values of the macOS libraries

static const CFStringRef stub_CPInstalledProvisioningProfilesDataKey = CFSTR("CPInstalledProvisioningProfilesDataKey");
DARWIN_SUPPLEMENT("CPInstalledProvisioningProfilesDataKey", &stub_CPInstalledProvisioningProfilesDataKey)
static const CFStringRef stub_CPInstalledProvisioningProfilesDictionaryApplicationIdentifierPrefixKey =
    CFSTR("ApplicationIdentifierPrefix");
DARWIN_SUPPLEMENT("CPInstalledProvisioningProfilesDictionaryApplicationIdentifierPrefixKey",
                  &stub_CPInstalledProvisioningProfilesDictionaryApplicationIdentifierPrefixKey)
static const CFStringRef stub_CPInstalledProvisioningProfilesDictionaryKey =
    CFSTR("CPInstalledProvisioningProfilesDictionaryKey");
DARWIN_SUPPLEMENT("CPInstalledProvisioningProfilesDictionaryKey", &stub_CPInstalledProvisioningProfilesDictionaryKey)
static const CFStringRef stub_MTLDeviceRemovalRequestedNotification = CFSTR("MTLDeviceRemovalRequested");
DARWIN_SUPPLEMENT("MTLDeviceRemovalRequestedNotification", &stub_MTLDeviceRemovalRequestedNotification)
static const CFStringRef stub_MTLDeviceWasAddedNotification = CFSTR("MTLDeviceWasAdded");
DARWIN_SUPPLEMENT("MTLDeviceWasAddedNotification", &stub_MTLDeviceWasAddedNotification)
static const CFStringRef stub_MTLDeviceWasRemovedNotification = CFSTR("MTLDeviceWasRemoved");
DARWIN_SUPPLEMENT("MTLDeviceWasRemovedNotification", &stub_MTLDeviceWasRemovedNotification)
static const CFStringRef stub_MXMAttributeNameOSSignpostEndEventProcessName =
    CFSTR("os_signpost end event process name");
DARWIN_SUPPLEMENT("MXMAttributeNameOSSignpostEndEventProcessName", &stub_MXMAttributeNameOSSignpostEndEventProcessName)
static const CFStringRef stub_NSMetadataQueryLocalComputerScope = CFSTR("kMDQueryScopeComputer");
DARWIN_SUPPLEMENT("NSMetadataQueryLocalComputerScope", &stub_NSMetadataQueryLocalComputerScope)
static const CFStringRef stub_NSURLQuarantinePropertiesKey = CFSTR("NSURLQuarantinePropertiesKey");
DARWIN_SUPPLEMENT("NSURLQuarantinePropertiesKey", &stub_NSURLQuarantinePropertiesKey)
static const CFStringRef stub_OAHSoftwareUpdateOptionsTitleKey = CFSTR("TitleText");
DARWIN_SUPPLEMENT("OAHSoftwareUpdateOptionsTitleKey", &stub_OAHSoftwareUpdateOptionsTitleKey)
static const CFStringRef stub_PKInstallErrorDomain = CFSTR("PKInstallErrorDomain");
DARWIN_SUPPLEMENT("PKInstallErrorDomain", &stub_PKInstallErrorDomain)
static const CFStringRef stub__kCFURLApplicationHasSupportedFormatKey = CFSTR("_NSURLApplicationHasSupportedFormatKey");
DARWIN_SUPPLEMENT("_kCFURLApplicationHasSupportedFormatKey", &stub__kCFURLApplicationHasSupportedFormatKey)
static const CFStringRef stub__kCFURLVolumeIOMediaIconBundleIdentifierKey =
    CFSTR("_NSURLVolumeIOMediaIconBundleIdentifierKey");
DARWIN_SUPPLEMENT("_kCFURLVolumeIOMediaIconBundleIdentifierKey", &stub__kCFURLVolumeIOMediaIconBundleIdentifierKey)
static const CFStringRef stub__kCFURLVolumeIOMediaIconFamilyNameKey = CFSTR("_NSURLVolumeIOMediaIconFamilyNameKey");
DARWIN_SUPPLEMENT("_kCFURLVolumeIOMediaIconFamilyNameKey", &stub__kCFURLVolumeIOMediaIconFamilyNameKey)
static const CFStringRef stub__kCFURLVolumeIsAirportKey = CFSTR("_NSURLVolumeIsAirportKey");
DARWIN_SUPPLEMENT("_kCFURLVolumeIsAirportKey", &stub__kCFURLVolumeIsAirportKey)
static const CFStringRef stub__kCFURLVolumeIsBDVideoKey = CFSTR("_NSURLVolumeIsBDVideoKey");
DARWIN_SUPPLEMENT("_kCFURLVolumeIsBDVideoKey", &stub__kCFURLVolumeIsBDVideoKey)
static const CFStringRef stub__kCFURLVolumeIsMobileTimeMachineKey = CFSTR("_NSURLVolumeIsMobileTimeMachineKey");
DARWIN_SUPPLEMENT("_kCFURLVolumeIsMobileTimeMachineKey", &stub__kCFURLVolumeIsMobileTimeMachineKey)
static const CFStringRef stub__kCFURLVolumeIsNetworkOpticalKey = CFSTR("_NSURLVolumeIsNetworkOpticalKey");
DARWIN_SUPPLEMENT("_kCFURLVolumeIsNetworkOpticalKey", &stub__kCFURLVolumeIsNetworkOpticalKey)
static const CFStringRef stub__kCFURLVolumeIsTimeMachineKey = CFSTR("_NSURLVolumeIsTimeMachineKey");
DARWIN_SUPPLEMENT("_kCFURLVolumeIsTimeMachineKey", &stub__kCFURLVolumeIsTimeMachineKey)
static const CFStringRef stub__kLSAuditTokenKey = CFSTR("LSAuditToken");
DARWIN_SUPPLEMENT("_kLSAuditTokenKey", &stub__kLSAuditTokenKey)
static const CFStringRef stub__kLSDisplayNameKey = CFSTR("LSDisplayName");
DARWIN_SUPPLEMENT("_kLSDisplayNameKey", &stub__kLSDisplayNameKey)
static const CFStringRef stub__kLSOpenOptionActivateKey = CFSTR("_kLSOpenOptionActivateKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionActivateKey", &stub__kLSOpenOptionActivateKey)
static const CFStringRef stub__kLSOpenOptionArchitectureKey = CFSTR("_kLSOpenOptionArchitectureKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionArchitectureKey", &stub__kLSOpenOptionArchitectureKey)
static const CFStringRef stub__kLSOpenOptionArchitectureSubtypeKey = CFSTR("_kLSOpenOptionArchitectureSubtypeKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionArchitectureSubtypeKey", &stub__kLSOpenOptionArchitectureSubtypeKey)
static const CFStringRef stub__kLSOpenOptionArgumentsKey = CFSTR("_kLSOpenOptionArgumentsKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionArgumentsKey", &stub__kLSOpenOptionArgumentsKey)
static const CFStringRef stub__kLSOpenOptionEnvironmentVariablesKey = CFSTR("_kLSOpenOptionEnvironmentVariablesKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionEnvironmentVariablesKey", &stub__kLSOpenOptionEnvironmentVariablesKey)
static const CFStringRef stub__kLSOpenOptionIncludeCurrentEnvironmentValuesKey =
    CFSTR("_kLSOpenOptionIncludeCurrentEnvironmentValuesKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionIncludeCurrentEnvironmentValuesKey",
                  &stub__kLSOpenOptionIncludeCurrentEnvironmentValuesKey)
static const CFStringRef stub__kLSOpenOptionLaunchStdErrPathKey = CFSTR("_kLSOpenOptionLaunchStdErrPathKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionLaunchStdErrPathKey", &stub__kLSOpenOptionLaunchStdErrPathKey)
static const CFStringRef stub__kLSOpenOptionLaunchStdInPathKey = CFSTR("_kLSOpenOptionLaunchStdInPathKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionLaunchStdInPathKey", &stub__kLSOpenOptionLaunchStdInPathKey)
static const CFStringRef stub__kLSOpenOptionLaunchStdOutPathKey = CFSTR("_kLSOpenOptionLaunchStdOutPathKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionLaunchStdOutPathKey", &stub__kLSOpenOptionLaunchStdOutPathKey)
static const CFStringRef stub__kLSOpenOptionPreferRunningInstanceKey = CFSTR("_kLSOpenOptionPreferRunningInstanceKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionPreferRunningInstanceKey", &stub__kLSOpenOptionPreferRunningInstanceKey)
static const CFStringRef stub__kLSOpenOptionStopProcessKey = CFSTR("_kLSOpenOptionStopProcessKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionStopProcessKey", &stub__kLSOpenOptionStopProcessKey)
static const CFStringRef stub__kLSOpenOptionWaitForApplicationToCheckInKey =
    CFSTR("_kLSOpenOptionWaitForApplicationToCheckInKey");
DARWIN_SUPPLEMENT("_kLSOpenOptionWaitForApplicationToCheckInKey", &stub__kLSOpenOptionWaitForApplicationToCheckInKey)
static const CFStringRef stub__kLSPIDKey = CFSTR("pid");
DARWIN_SUPPLEMENT("_kLSPIDKey", &stub__kLSPIDKey)
static const CFStringRef stub_kIOHIDServiceRequestTerminateKey = CFSTR("RequestTerminate");
DARWIN_SUPPLEMENT("kIOHIDServiceRequestTerminateKey", &stub_kIOHIDServiceRequestTerminateKey)
static const CFStringRef stub_kLSQuarantineAgentNameKey = CFSTR("LSQuarantineAgentName");
DARWIN_SUPPLEMENT("kLSQuarantineAgentNameKey", &stub_kLSQuarantineAgentNameKey)
static const CFStringRef stub_kLSQuarantineOriginURLKey = CFSTR("LSQuarantineOriginURL");
DARWIN_SUPPLEMENT("kLSQuarantineOriginURLKey", &stub_kLSQuarantineOriginURLKey)
static const CFStringRef stub_kLSQuarantineTimeStampKey = CFSTR("LSQuarantineTimeStamp");
DARWIN_SUPPLEMENT("kLSQuarantineTimeStampKey", &stub_kLSQuarantineTimeStampKey)
static const CFStringRef stub_kMDItemLastUsedDate = CFSTR("kMDItemLastUsedDate");
DARWIN_SUPPLEMENT("kMDItemLastUsedDate", &stub_kMDItemLastUsedDate)
static const CFStringRef stub_kMDItemPath = CFSTR("kMDItemPath");
DARWIN_SUPPLEMENT("kMDItemPath", &stub_kMDItemPath)
static const CFStringRef stub_kMDQueryDidFinishNotification = CFSTR("kMDQueryDidFinishNotification");
DARWIN_SUPPLEMENT("kMDQueryDidFinishNotification", &stub_kMDQueryDidFinishNotification)
static const CFStringRef stub_kMDQueryDidUpdateNotification = CFSTR("kMDQueryDidUpdateNotification");
DARWIN_SUPPLEMENT("kMDQueryDidUpdateNotification", &stub_kMDQueryDidUpdateNotification)
static const CFStringRef stub_kMDQueryUpdateAddedItems = CFSTR("kMDQueryUpdateAddedItems");
DARWIN_SUPPLEMENT("kMDQueryUpdateAddedItems", &stub_kMDQueryUpdateAddedItems)
static const CFStringRef stub_kMDQueryUpdateChangedItems = CFSTR("kMDQueryUpdateChangedItems");
DARWIN_SUPPLEMENT("kMDQueryUpdateChangedItems", &stub_kMDQueryUpdateChangedItems)
static const CFStringRef stub_kMDQueryUpdateRemovedItems = CFSTR("kMDQueryUpdateRemovedItems");
DARWIN_SUPPLEMENT("kMDQueryUpdateRemovedItems", &stub_kMDQueryUpdateRemovedItems)
static const CFStringRef stub_kSecOIDX509V1SubjectName = CFSTR("2.16.840.1.113741.2.1.1.1.8");
DARWIN_SUPPLEMENT("kSecOIDX509V1SubjectName", &stub_kSecOIDX509V1SubjectName)
static const CFStringRef stub_kSecOIDX509V1ValidityNotAfter = CFSTR("2.16.840.1.113741.2.1.1.1.7");
DARWIN_SUPPLEMENT("kSecOIDX509V1ValidityNotAfter", &stub_kSecOIDX509V1ValidityNotAfter)
static const CFStringRef stub_kSecOIDX509V1ValidityNotBefore = CFSTR("2.16.840.1.113741.2.1.1.1.6");
DARWIN_SUPPLEMENT("kSecOIDX509V1ValidityNotBefore", &stub_kSecOIDX509V1ValidityNotBefore)
static const CFStringRef stub_kSecSubjectAltNameIPAddress = CFSTR("iPAddress");
DARWIN_SUPPLEMENT("kSecSubjectAltNameIPAddress", &stub_kSecSubjectAltNameIPAddress)
static const CFStringRef stub_kUTTagClassOSType = CFSTR("com.apple.ostype");
DARWIN_SUPPLEMENT("kUTTagClassOSType", &stub_kUTTagClassOSType)

// MARK: - Objective-C classes

@interface CARemoteLayerClient : NSObject
@end

@implementation CARemoteLayerClient

- (unsigned int)clientId {
    return 0;
}

- (id)context {
    return nil;
}

- (void)invalidate {
}

- (id)layer {
    return nil;
}

@end

extern const char stub_class_CARemoteLayerClient __asm__("_OBJC_CLASS_$_CARemoteLayerClient");
extern const char stub_metaclass_CARemoteLayerClient __asm__("_OBJC_METACLASS_$_CARemoteLayerClient");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_CARemoteLayerClient", &stub_class_CARemoteLayerClient)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_CARemoteLayerClient", &stub_metaclass_CARemoteLayerClient)

@interface CARemoteLayerServer : NSObject
@end

@implementation CARemoteLayerServer

- (unsigned int)serverPort {
    return 0;
}

@end

extern const char stub_class_CARemoteLayerServer __asm__("_OBJC_CLASS_$_CARemoteLayerServer");
extern const char stub_metaclass_CARemoteLayerServer __asm__("_OBJC_METACLASS_$_CARemoteLayerServer");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_CARemoteLayerServer", &stub_class_CARemoteLayerServer)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_CARemoteLayerServer", &stub_metaclass_CARemoteLayerServer)

@interface CPProvisioningManager : NSObject
@end

@implementation CPProvisioningManager

- (id)combinedProvisioningDictionaryFromData:(id)a0 withUserData:(id)a1 error:(void *)a2 {
    return nil;
}

- (id)initWithData:(id)a0 {
    return nil;
}

+ (id)sharedProvisioningManager {
    static CPProvisioningManager *shared;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        shared = [[CPProvisioningManager alloc] init];
    });
    return shared;
}

@end

extern const char stub_class_CPProvisioningManager __asm__("_OBJC_CLASS_$_CPProvisioningManager");
extern const char stub_metaclass_CPProvisioningManager __asm__("_OBJC_METACLASS_$_CPProvisioningManager");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_CPProvisioningManager", &stub_class_CPProvisioningManager)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_CPProvisioningManager", &stub_metaclass_CPProvisioningManager)

@interface CPProvisioningProfile : NSObject
@end

@implementation CPProvisioningProfile

- (id)appName {
    return nil;
}

- (id)applicationID {
    return nil;
}

- (id)creationDate {
    return nil;
}

- (id)developerCertificates {
    return nil;
}

- (id)entitlements {
    return nil;
}

- (id)expirationDate {
    return nil;
}

- (id)name {
    return nil;
}

- (id)profileDict {
    return nil;
}

- (id)provisionedDevices {
    return nil;
}

- (BOOL)provisionedForAllDevices {
    return NO;
}

- (id)settings {
    return nil;
}

- (id)teamIdentifier {
    return nil;
}

- (id)teamName {
    return nil;
}

- (id)uuid {
    return nil;
}

+ (id)profileFromDict:(id)a0 {
    return nil;
}

@end

extern const char stub_class_CPProvisioningProfile __asm__("_OBJC_CLASS_$_CPProvisioningProfile");
extern const char stub_metaclass_CPProvisioningProfile __asm__("_OBJC_METACLASS_$_CPProvisioningProfile");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_CPProvisioningProfile", &stub_class_CPProvisioningProfile)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_CPProvisioningProfile", &stub_metaclass_CPProvisioningProfile)

@interface DMManager : NSObject
@end

@implementation DMManager

- (void *)copyDiskForPath:(id)a0 error:(void *)a1 {
    return NULL;
}

- (void *)copyRootDisk:(void *)a0 {
    return NULL;
}

- (id)delegate {
    return nil;
}

- (void)done {
}

- (BOOL)ejectDisk:(void *)a0 errorDict:(void *)a1 {
    return NO;
}

- (BOOL)isAppleDiskImage:(void *)a0 error:(void *)a1 {
    return NO;
}

- (BOOL)isInternalDisk:(void *)a0 error:(void *)a1 {
    return NO;
}

- (BOOL)isNetworkDisk:(void *)a0 error:(void *)a1 {
    return NO;
}

- (BOOL)isOnSameWholeDiskAsRoot:(void *)a0 error:(void *)a1 {
    return NO;
}

- (BOOL)isSolidStateDisk:(void *)a0 error:(void *)a1 {
    return NO;
}

- (BOOL)mountDisk:(void *)a0
        entireDisk:(BOOL)a1
            atPath:(id)a2
          readOnly:(BOOL)a3
    otherArguments:(id)a4
           timeout:(double)a5
         errorDict:(void *)a6 {
    return NO;
}

- (void)setAuthorization:(void *)a0 {
}

- (void)setDefaultDASession:(void *)a0 {
}

- (void)setDelegate:(id)a0 {
}

- (void)setLanguage:(id)a0 {
}

- (BOOL)unmountVolumePath:(id)a0 force:(BOOL)a1 errorDict:(void *)a2 {
    return NO;
}

+ (id)sharedManager {
    static DMManager *shared;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        shared = [[DMManager alloc] init];
    });
    return shared;
}

+ (id)sharedManagerForThread {
    static DMManager *shared;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        shared = [[DMManager alloc] init];
    });
    return shared;
}

@end

extern const char stub_class_DMManager __asm__("_OBJC_CLASS_$_DMManager");
extern const char stub_metaclass_DMManager __asm__("_OBJC_METACLASS_$_DMManager");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_DMManager", &stub_class_DMManager)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_DMManager", &stub_metaclass_DMManager)

@interface EPExecutionPolicy : NSObject
@end

@implementation EPExecutionPolicy

- (BOOL)addPolicyExceptionForURL:(id)a0 error:(void *)a1 {
    return NO;
}

@end

extern const char stub_class_EPExecutionPolicy __asm__("_OBJC_CLASS_$_EPExecutionPolicy");
extern const char stub_metaclass_EPExecutionPolicy __asm__("_OBJC_METACLASS_$_EPExecutionPolicy");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_EPExecutionPolicy", &stub_class_EPExecutionPolicy)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_EPExecutionPolicy", &stub_metaclass_EPExecutionPolicy)

@interface NSAppleEventDescriptor : NSObject
@end

@implementation NSAppleEventDescriptor

- (const void *)aeDesc {
    return NULL;
}

- (unsigned char)booleanValue {
    return 0;
}

- (id)coerceToDescriptorType:(unsigned int)a0 {
    return nil;
}

- (id)data {
    return nil;
}

- (id)dateValue {
    return nil;
}

- (id)descriptorAtIndex:(long long)a0 {
    return nil;
}

- (unsigned int)descriptorType {
    return 0;
}

- (double)doubleValue {
    return 0;
}

- (unsigned int)enumCodeValue {
    return 0;
}

- (unsigned int)eventClass {
    return 0;
}

- (unsigned int)eventID {
    return 0;
}

- (id)initWithAEDescNoCopy:(const void *)a0 {
    return nil;
}

- (void)insertDescriptor:(id)a0 atIndex:(long long)a1 {
}

- (int)int32Value {
    return 0;
}

- (unsigned int)keywordForDescriptorAtIndex:(long long)a0 {
    return 0;
}

- (long long)numberOfItems {
    return 0;
}

- (void)setDescriptor:(id)a0 forKeyword:(unsigned int)a1 {
}

- (id)stringValue {
    return nil;
}

+ (id)appleEventWithEventClass:(unsigned int)a0
                       eventID:(unsigned int)a1
              targetDescriptor:(id)a2
                      returnID:(short)a3
                 transactionID:(int)a4 {
    return nil;
}

+ (id)descriptorWithDescriptorType:(unsigned int)a0 bytes:(const void *)a1 length:(unsigned long long)a2 {
    return nil;
}

+ (id)descriptorWithDescriptorType:(unsigned int)a0 data:(id)a1 {
    return nil;
}

+ (id)descriptorWithString:(id)a0 {
    return nil;
}

+ (id)listDescriptor {
    return nil;
}

+ (id)recordDescriptor {
    return nil;
}

@end

extern const char stub_class_NSAppleEventDescriptor __asm__("_OBJC_CLASS_$_NSAppleEventDescriptor");
extern const char stub_metaclass_NSAppleEventDescriptor __asm__("_OBJC_METACLASS_$_NSAppleEventDescriptor");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSAppleEventDescriptor", &stub_class_NSAppleEventDescriptor)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSAppleEventDescriptor", &stub_metaclass_NSAppleEventDescriptor)

@interface NSAppleEventManager : NSObject
@end

@implementation NSAppleEventManager

- (id)currentAppleEvent {
    return nil;
}

- (id)currentReplyAppleEvent {
    return nil;
}

- (short)dispatchRawAppleEvent:(const void *)a0 withRawReply:(void *)a1 handlerRefCon:(void *)a2 {
    return 0;
}

- (void)removeEventHandlerForEventClass:(unsigned int)a0 andEventID:(unsigned int)a1 {
}

- (void)setEventHandler:(id)a0 andSelector:(SEL)a1 forEventClass:(unsigned int)a2 andEventID:(unsigned int)a3 {
}

+ (id)sharedAppleEventManager {
    static NSAppleEventManager *shared;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        shared = [[NSAppleEventManager alloc] init];
    });
    return shared;
}

@end

extern const char stub_class_NSAppleEventManager __asm__("_OBJC_CLASS_$_NSAppleEventManager");
extern const char stub_metaclass_NSAppleEventManager __asm__("_OBJC_METACLASS_$_NSAppleEventManager");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSAppleEventManager", &stub_class_NSAppleEventManager)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSAppleEventManager", &stub_metaclass_NSAppleEventManager)

@interface NSAppleScript : NSObject
@end

@implementation NSAppleScript

- (id)executeAndReturnError:(void *)a0 {
    return nil;
}

- (id)initWithContentsOfURL:(id)a0 error:(void *)a1 {
    return nil;
}

- (id)initWithSource:(id)a0 {
    return nil;
}

- (id)source {
    return nil;
}

@end

extern const char stub_class_NSAppleScript __asm__("_OBJC_CLASS_$_NSAppleScript");
extern const char stub_metaclass_NSAppleScript __asm__("_OBJC_METACLASS_$_NSAppleScript");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSAppleScript", &stub_class_NSAppleScript)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSAppleScript", &stub_metaclass_NSAppleScript)

@interface NSScriptObjectSpecifier : NSObject
@end

@implementation NSScriptObjectSpecifier

- (id)containerSpecifier {
    return nil;
}

- (id)descriptor {
    return nil;
}

- (id)initWithContainerClassDescription:(id)a0 containerSpecifier:(id)a1 key:(id)a2 {
    return nil;
}

- (id)initWithContainerSpecifier:(id)a0 key:(id)a1 {
    return nil;
}

- (id)key {
    return nil;
}

- (void)setKey:(id)a0 {
}

@end

extern const char stub_class_NSScriptObjectSpecifier __asm__("_OBJC_CLASS_$_NSScriptObjectSpecifier");
extern const char stub_metaclass_NSScriptObjectSpecifier __asm__("_OBJC_METACLASS_$_NSScriptObjectSpecifier");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSScriptObjectSpecifier", &stub_class_NSScriptObjectSpecifier)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSScriptObjectSpecifier", &stub_metaclass_NSScriptObjectSpecifier)

@interface NSIndexSpecifier : NSScriptObjectSpecifier
@end

@implementation NSIndexSpecifier

- (long long)index {
    return 0;
}

- (id)initWithContainerClassDescription:(id)a0 containerSpecifier:(id)a1 key:(id)a2 {
    return nil;
}

- (id)initWithContainerClassDescription:(id)a0 containerSpecifier:(id)a1 key:(id)a2 index:(long long)a3 {
    return nil;
}

- (void)setIndex:(long long)a0 {
}

@end

extern const char stub_class_NSIndexSpecifier __asm__("_OBJC_CLASS_$_NSIndexSpecifier");
extern const char stub_metaclass_NSIndexSpecifier __asm__("_OBJC_METACLASS_$_NSIndexSpecifier");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSIndexSpecifier", &stub_class_NSIndexSpecifier)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSIndexSpecifier", &stub_metaclass_NSIndexSpecifier)

@interface NSNameSpecifier : NSScriptObjectSpecifier
@end

@implementation NSNameSpecifier

- (id)initWithContainerClassDescription:(id)a0 containerSpecifier:(id)a1 key:(id)a2 {
    return nil;
}

- (id)initWithContainerClassDescription:(id)a0 containerSpecifier:(id)a1 key:(id)a2 name:(id)a3 {
    return nil;
}

- (id)name {
    return nil;
}

- (void)setName:(id)a0 {
}

@end

extern const char stub_class_NSNameSpecifier __asm__("_OBJC_CLASS_$_NSNameSpecifier");
extern const char stub_metaclass_NSNameSpecifier __asm__("_OBJC_METACLASS_$_NSNameSpecifier");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSNameSpecifier", &stub_class_NSNameSpecifier)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSNameSpecifier", &stub_metaclass_NSNameSpecifier)

@interface NSPropertySpecifier : NSScriptObjectSpecifier
@end

@implementation NSPropertySpecifier

@end

extern const char stub_class_NSPropertySpecifier __asm__("_OBJC_CLASS_$_NSPropertySpecifier");
extern const char stub_metaclass_NSPropertySpecifier __asm__("_OBJC_METACLASS_$_NSPropertySpecifier");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSPropertySpecifier", &stub_class_NSPropertySpecifier)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSPropertySpecifier", &stub_metaclass_NSPropertySpecifier)

@interface NSScriptCommand : NSObject
@end

@implementation NSScriptCommand

- (id)arguments {
    return nil;
}

- (id)directParameter {
    return nil;
}

- (id)evaluatedArguments {
    return nil;
}

- (id)executeCommand {
    return nil;
}

- (id)performDefaultImplementation {
    return nil;
}

- (void)setArguments:(id)a0 {
}

- (void)setScriptErrorNumber:(long long)a0 {
}

- (void)setScriptErrorString:(id)a0 {
}

+ (id)currentCommand {
    return nil;
}

@end

extern const char stub_class_NSScriptCommand __asm__("_OBJC_CLASS_$_NSScriptCommand");
extern const char stub_metaclass_NSScriptCommand __asm__("_OBJC_METACLASS_$_NSScriptCommand");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSScriptCommand", &stub_class_NSScriptCommand)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSScriptCommand", &stub_metaclass_NSScriptCommand)

@interface NSUniqueIDSpecifier : NSScriptObjectSpecifier
@end

@implementation NSUniqueIDSpecifier

- (id)initWithContainerClassDescription:(id)a0 containerSpecifier:(id)a1 key:(id)a2 {
    return nil;
}

- (id)initWithContainerClassDescription:(id)a0 containerSpecifier:(id)a1 key:(id)a2 uniqueID:(id)a3 {
    return nil;
}

- (id)uniqueID {
    return nil;
}

@end

extern const char stub_class_NSUniqueIDSpecifier __asm__("_OBJC_CLASS_$_NSUniqueIDSpecifier");
extern const char stub_metaclass_NSUniqueIDSpecifier __asm__("_OBJC_METACLASS_$_NSUniqueIDSpecifier");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_NSUniqueIDSpecifier", &stub_class_NSUniqueIDSpecifier)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_NSUniqueIDSpecifier", &stub_metaclass_NSUniqueIDSpecifier)

@interface OAHSoftwareUpdateController : NSObject
@end

@implementation OAHSoftwareUpdateController

- (id)downloader {
    return nil;
}

- (void)installClient:(id)a0 currentState:(int)a1 package:(id)a2 progress:(double)a3 timeRemaining:(double)a4 {
}

- (void)installClient:(id)a0 didFailWithError:(id)a1 {
}

- (void)installClientDidBegin:(id)a0 {
}

- (void)installClientDidFinish:(id)a0 {
}

- (id)products {
    return nil;
}

- (void)setDownloader:(id)a0 {
}

- (void)startUpdateWithOptions:(id)a0 withHostWindow:(id)a1 completion:(id)a2 {
}

- (void)updateIsAvailableWithCompletion:(id)a0 {
}

+ (BOOL)updateIsInstalled {
    return NO;
}

@end

extern const char stub_class_OAHSoftwareUpdateController __asm__("_OBJC_CLASS_$_OAHSoftwareUpdateController");
extern const char stub_metaclass_OAHSoftwareUpdateController __asm__("_OBJC_METACLASS_$_OAHSoftwareUpdateController");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_OAHSoftwareUpdateController", &stub_class_OAHSoftwareUpdateController)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_OAHSoftwareUpdateController", &stub_metaclass_OAHSoftwareUpdateController)

@interface PKBundleComponentVersion : NSObject
@end

@implementation PKBundleComponentVersion

- (id)buildVersion {
    return nil;
}

- (id)bundleVersion {
    return nil;
}

- (long long)compare:(id)a0 {
    return 0;
}

- (id)initWithAttributes:(id)a0 forOnDiskComponent:(BOOL)a1 {
    return nil;
}

- (id)sourceVersion {
    return nil;
}

+ (id)bundleComponentVersionWithOnDiskCFBundle:(void *)a0 {
    return nil;
}

@end

extern const char stub_class_PKBundleComponentVersion __asm__("_OBJC_CLASS_$_PKBundleComponentVersion");
extern const char stub_metaclass_PKBundleComponentVersion __asm__("_OBJC_METACLASS_$_PKBundleComponentVersion");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_PKBundleComponentVersion", &stub_class_PKBundleComponentVersion)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_PKBundleComponentVersion", &stub_metaclass_PKBundleComponentVersion)

@interface PKInstallClient : NSObject
@end

@implementation PKInstallClient

- (id)initWithRequest:(id)a0 delegate:(id)a1 options:(unsigned long long)a2 error:(void *)a3 {
    return nil;
}

- (id)request {
    return nil;
}

@end

extern const char stub_class_PKInstallClient __asm__("_OBJC_CLASS_$_PKInstallClient");
extern const char stub_metaclass_PKInstallClient __asm__("_OBJC_METACLASS_$_PKInstallClient");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_PKInstallClient", &stub_class_PKInstallClient)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_PKInstallClient", &stub_metaclass_PKInstallClient)

@interface PKInstallRequest : NSObject
@end

@implementation PKInstallRequest

- (BOOL)authorizeForRight:(const char *)a0 allowingInteraction:(BOOL)a1 {
    return NO;
}

- (id)destinationPath {
    return nil;
}

- (BOOL)evaluateTrustReturningError:(void *)a0 {
    return NO;
}

- (id)packages {
    return nil;
}

- (BOOL)performPreflightCheckReturningError:(void *)a0 {
    return NO;
}

- (void)setAuthorization:(void *)a0 {
}

- (void)setDestinationPath:(id)a0 {
}

- (void)setMinimumRequiredTrustLevel:(int)a0 {
}

+ (id)requestWithPackages:(id)a0 destination:(id)a1 {
    return nil;
}

@end

extern const char stub_class_PKInstallRequest __asm__("_OBJC_CLASS_$_PKInstallRequest");
extern const char stub_metaclass_PKInstallRequest __asm__("_OBJC_METACLASS_$_PKInstallRequest");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_PKInstallRequest", &stub_class_PKInstallRequest)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_PKInstallRequest", &stub_metaclass_PKInstallRequest)

@interface PKPackage : NSObject
@end

@implementation PKPackage

- (id)archive {
    return nil;
}

- (id)components {
    return nil;
}

- (void)enumerateBundleComponentsUsingBlock:(id)a0 {
}

- (id)fileURL {
    return nil;
}

- (id)packageIdentifier {
    return nil;
}

- (id)packageType {
    return nil;
}

- (id)packageVersion {
    return nil;
}

+ (id)packageWithPath:(id)a0 {
    return nil;
}

@end

extern const char stub_class_PKPackage __asm__("_OBJC_CLASS_$_PKPackage");
extern const char stub_metaclass_PKPackage __asm__("_OBJC_METACLASS_$_PKPackage");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_PKPackage", &stub_class_PKPackage)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_PKPackage", &stub_metaclass_PKPackage)

@interface PKPackageSpecifier : NSObject
@end

@implementation PKPackageSpecifier

- (id)displayName {
    return nil;
}

- (id)initWithPackage:(id)a0 {
    return nil;
}

- (long long)options {
    return 0;
}

- (id)packageReference {
    return nil;
}

- (void)setDisplayName:(id)a0 {
}

- (void)setOptions:(long long)a0 {
}

- (void)setPackageReference:(id)a0 {
}

- (void)setPrefixPath:(id)a0 {
}

@end

extern const char stub_class_PKPackageSpecifier __asm__("_OBJC_CLASS_$_PKPackageSpecifier");
extern const char stub_metaclass_PKPackageSpecifier __asm__("_OBJC_METACLASS_$_PKPackageSpecifier");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_PKPackageSpecifier", &stub_class_PKPackageSpecifier)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_PKPackageSpecifier", &stub_metaclass_PKPackageSpecifier)

@interface SFCertificateData : NSObject
@end

@implementation SFCertificateData

- (void *)certificate {
    return NULL;
}

- (void *)data {
    return NULL;
}

- (id)expirationDate {
    return nil;
}

- (BOOL)expired {
    return NO;
}

- (id)initWithCertificate:(void *)a0 {
    return nil;
}

- (id)initWithData:(void *)a0 {
    return nil;
}

- (void *)keychain {
    return NULL;
}

- (void)setCertificate:(void *)a0 {
}

- (void)setData:(void *)a0 {
}

- (void)setLeaf:(BOOL)a0 {
}

+ (long long)logLevel {
    return 0;
}

+ (void)setLogLevel:(long long)a0 {
}

@end

extern const char stub_class_SFCertificateData __asm__("_OBJC_CLASS_$_SFCertificateData");
extern const char stub_metaclass_SFCertificateData __asm__("_OBJC_METACLASS_$_SFCertificateData");
DARWIN_SUPPLEMENT("OBJC_CLASS_$_SFCertificateData", &stub_class_SFCertificateData)
DARWIN_SUPPLEMENT("OBJC_METACLASS_$_SFCertificateData", &stub_metaclass_SFCertificateData)

#endif
