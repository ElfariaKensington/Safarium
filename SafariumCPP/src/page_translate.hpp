#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace safarium {

struct PreferredLanguage {
    std::string code;        // Google Translate code (e.g. "en", "fr", "zh-CN")
    std::string displayName; // Human-readable UI label (e.g. "English", "French")
};

// Normalizes a BCP-47 / HTML lang tag (e.g. "en-US", "zh_Hant_TW", "pt-BR") into
// a canonical Google Translate language code ("en", "zh-TW", "pt").
std::string normalizeTranslateLanguageCode(const std::string& raw);

// Returns true when two language tags refer to the same base language.
bool sameTranslateLanguage(const std::string& a, const std::string& b);

bool isPreferredPageLanguage(const std::string& tag, const std::vector<PreferredLanguage>& languages);

// Human-readable English/localized display name for a language code.
std::string translateLanguageDisplayName(const std::string& code);

// Queries the OS user preferred languages list (macOS NSLocale, Windows, Linux).
std::vector<PreferredLanguage> systemPreferredLanguages();

// Opens the OS Preferred Languages settings pane (macOS Language & Region).
void openSystemPreferredLanguages();

// Encodes a batch of strings as `q=...&q=...` form data for Google Translate `translate_a/t`.
std::string encodeGoogleTranslateBatchBody(const std::vector<std::string>& texts);

// Parses a Google Translate `translate_a/t` JSON response into 1-to-1 translated strings.
// Handles both auto-detect `[["translated","lang"],...]` and explicit-source `["translated",...]` arrays.
bool parseGoogleTranslateBatchResponse(const std::string& responseJson,
                                       size_t expectedCount,
                                       std::vector<std::string>& outTranslations,
                                       std::string& outDetectedSourceLang);

// Self-contained DOM translation & language detection script injected on demand.
const char* pageTranslateScript();

struct TranslateBatchResult {
    bool ok = false;
    std::vector<std::string> translations;
    std::string detectedSourceLang;
    std::string error;
};

// Async Google Translate client backed by CEF's native networking stack (zero CORS/CSP blocks,
// zero stored credentials) with an in-memory per-session translation cache.
class PageTranslator {
public:
    PageTranslator();
    ~PageTranslator();

    PageTranslator(const PageTranslator&) = delete;
    PageTranslator& operator=(const PageTranslator&) = delete;

    // Translates a batch of strings asynchronously. `onDone` is invoked on the CEF UI thread.
    // Cached strings resolve immediately without hitting the network.
    void translateBatch(const std::string& sourceLang,
                        const std::string& targetLang,
                        std::vector<std::string> texts,
                        std::function<void(TranslateBatchResult)> onDone);

    // Clears cached translations for a specific target language (or all when empty).
    void clearCache(const std::string& targetLang = {});

    // Cancels callbacks for any outstanding requests started before this call.
    void cancelAll();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace safarium
