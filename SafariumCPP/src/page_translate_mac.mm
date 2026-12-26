#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include "page_translate.hpp"
#include <unordered_set>

namespace safarium {

std::string macTranslateLanguageDisplayName(const std::string& code) {
    @autoreleasepool {
        if (code.empty()) return {};
        NSString* tag = [NSString stringWithUTF8String:code.c_str()];
        if (!tag.length) return {};
        NSLocale* uiLocale = [NSLocale localeWithLocaleIdentifier:@"en"];
        NSString* name = [uiLocale localizedStringForLocaleIdentifier:tag];
        if (!name.length) {
            name = [uiLocale localizedStringForLanguageCode:tag];
        }
        if (!name.length) return {};
        // Capitalize first letter cleanly if lowercase
        NSString* first = [[name substringToIndex:1] uppercaseStringWithLocale:uiLocale];
        NSString* display = [first stringByAppendingString:[name substringFromIndex:1]];
        return display.UTF8String ? std::string(display.UTF8String) : std::string();
    }
}

std::vector<PreferredLanguage> macSystemPreferredLanguages() {
    @autoreleasepool {
        std::vector<PreferredLanguage> result;
        std::unordered_set<std::string> seen;
        NSArray<NSString*>* langs = [NSLocale preferredLanguages];
        for (NSString* raw in langs) {
            if (!raw.length) continue;
            const std::string rawStr = raw.UTF8String ? std::string(raw.UTF8String) : std::string();
            const std::string code = normalizeTranslateLanguageCode(rawStr);
            if (code.empty() || !seen.insert(code).second) continue;
            std::string name = macTranslateLanguageDisplayName(code);
            if (name.empty()) name = translateLanguageDisplayName(code);
            if (name.empty()) name = code;
            result.push_back({code, std::move(name)});
            if (result.size() >= 6) break;
        }
        return result;
    }
}

void openSystemPreferredLanguages() {
    @autoreleasepool {
        NSURL* url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.Localization-Settings.extension"];
        if (url && [[NSWorkspace sharedWorkspace] openURL:url]) return;
        NSURL* fallback = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.language"];
        if (fallback) [[NSWorkspace sharedWorkspace] openURL:fallback];
    }
}

} // namespace safarium
