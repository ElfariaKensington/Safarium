#include "mac_credential_store.hpp"
#import <Foundation/Foundation.h>
#import <Security/SecTask.h>
#import <CommonCrypto/CommonDigest.h>

namespace safarium::mac_credentials {
namespace {
NSString* credentialGroup() {
    SecTaskRef task = SecTaskCreateFromSelf(kCFAllocatorDefault);
    if (!task) return nil;
    CFTypeRef value = SecTaskCopyValueForEntitlement(task, CFSTR("com.apple.security.application-groups"), nullptr);
    CFRelease(task);
    id groups = CFBridgingRelease(value);
    if (![groups isKindOfClass:[NSArray class]]) return nil;
    for (id group in (NSArray*)groups) {
        if (![group isKindOfClass:[NSString class]]) continue;
        NSString* identifier = (NSString*)group;
        if ([identifier hasSuffix:@".com.safarium.browser.credentials"] &&
            [identifier length] == 10 + [@".com.safarium.browser.credentials" length]) return identifier;
    }
    return nil;
}

std::string profileDigest(const std::string& profile) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(profile.data(), static_cast<CC_LONG>(profile.size()), digest);
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (unsigned char b : digest) {
        result.push_back(hex[b >> 4]);
        result.push_back(hex[b & 15]);
    }
    return result;
}
}

std::optional<Paths> protectedPaths(const std::string& profileDir, bool overrideProfile) {
    @autoreleasepool {
#if defined(SAFARIUM_HEADLESS_TESTS)
        // Unbundled live-test targets use only an explicitly supplied
        // disposable profile; never open real credentials from a test.
        if (!overrideProfile) return {};
        return Paths{fs::path(profileDir) / "TestCredentials" / "AICredentials.json", {}};
#else
        if (@available(macOS 15.0, *)) {
            NSString* group = credentialGroup();
            if (!group) return {};
            NSURL* url = [[NSFileManager defaultManager] containerURLForSecurityApplicationGroupIdentifier:group];
            if (!url || ![url isFileURL]) return {};
            const char* nativePath = [[url path] fileSystemRepresentation];
            if (!nativePath) return {};
            fs::path container(nativePath);
            struct stat st{};
            // Do not create the group directory ourselves: FileManager and
            // macOS must supply it for the app's signed group entitlement.
            if (::lstat(container.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
                st.st_uid != ::geteuid()) return {};
            const auto name = overrideProfile ? "AICredentials-" + profileDigest(profileDir) + ".json"
                                              : "AICredentials.json";
            return Paths{container / "Credentials" / name, fs::path(profileDir) / "AICredentials.json"};
        }
        return {};
#endif
    }
}
} // namespace safarium::mac_credentials
