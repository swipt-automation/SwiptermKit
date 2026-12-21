#include "corefoundation.h"

EXPORT void *CFBurstTrieCreateFromFile(CFStringRef path) {
    CFStringRef host = host_string(path, true);
    if (host == nullptr) {
        return nullptr;
    }
    void *trie = HOST(CFBurstTrieCreateFromFile)(host);
    CFRelease(host);
    return trie;
}

EXPORT Boolean CFBurstTrieSerialize(void *trie, CFStringRef path, CFOptionFlags options) {
    CFStringRef host = host_string(path, true);
    if (host == nullptr) {
        return false;
    }
    Boolean result = HOST(CFBurstTrieSerialize)(trie, host, options);
    CFRelease(host);
    return result;
}

EXPORT Boolean _CFPreferencesWriteDomainDictionaryToPath(CFDictionaryRef values, CFStringRef directory,
                                                        CFStringRef domain) {
    CFStringRef host = host_string(directory, true);
    if (host == nullptr) {
        return false;
    }
    Boolean result = HOST(_CFPreferencesWriteDomainDictionaryToPath)(values, host, domain);
    CFRelease(host);
    return result;
}
