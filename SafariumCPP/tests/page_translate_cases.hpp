#pragma once

#include "browser_toolbar.hpp"
#include "page_translate.hpp"
#include <stdexcept>
#include <string>
#include <vector>

inline void runPageTranslateTests() {
    using namespace safarium;
    using namespace lg;
    auto check = [](bool ok, const char* msg) {
        if (!ok) throw std::runtime_error(msg);
    };

    // 1. BCP-47 / HTML lang normalization
    check(normalizeTranslateLanguageCode("en-US") == "en", "en-US normalizes to en");
    check(normalizeTranslateLanguageCode("FR_ca") == "fr", "FR_ca normalizes to fr");
    check(normalizeTranslateLanguageCode("zh-Hans-CN") == "zh-CN", "Simplified Chinese normalizes to zh-CN");
    check(normalizeTranslateLanguageCode("zh-Hant-TW") == "zh-TW", "Traditional Chinese normalizes to zh-TW");
    check(normalizeTranslateLanguageCode(" zh_Hans_HK ") == "zh-CN", "An explicit script overrides the region");
    check(normalizeTranslateLanguageCode("zh-Hant-CN") == "zh-TW", "Traditional script overrides the region");
    check(normalizeTranslateLanguageCode("zh-HK") == "zh-TW", "Region supplies a missing script");
    check(normalizeTranslateLanguageCode("zh-x-hant") == "zh-CN", "Private-use subtags do not specify a script");
    check(normalizeTranslateLanguageCode("nb-NO") == "no", "Norwegian Bokmal maps to no");
    check(normalizeTranslateLanguageCode("iw") == "he", "Legacy Hebrew maps to he");
    check(normalizeTranslateLanguageCode("auto").empty(), "auto normalizes to empty");
    check(normalizeTranslateLanguageCode("und-US").empty(), "Undetermined language remains unknown with a region");
    check(normalizeTranslateLanguageCode("zxx-Latn").empty(), "Nonlinguistic content has no source language");
    check(normalizeTranslateLanguageCode("e n").empty(), "Whitespace cannot join a broken language code");
    check(normalizeTranslateLanguageCode("123").empty(), "Invalid lang tag rejected");
    check(sameTranslateLanguage("en-GB", "en"), "Base language equivalence");
    check(!sameTranslateLanguage("en", "fr"), "Distinct languages do not match");
    check(!systemPreferredLanguages().empty(), "System preferred languages returns at least one entry");
    const std::vector<PreferredLanguage> languages{
        {"en-US", "English"}, {"fr", "French"}, {"de", "German"}, {"es", "Spanish"},
        {"it", "Italian"}, {"pt", "Portuguese"}, {"zh-TW", "Chinese (Traditional)"}};
    check(isPreferredPageLanguage("en-GB", languages), "Regional variants match the primary language");
    check(isPreferredPageLanguage("FR_ca", languages), "Secondary preferred languages suppress offers");
    check(isPreferredPageLanguage("zh-Hant", languages), "Preferences beyond the menu limit count");
    check(!isPreferredPageLanguage("zh-Hans", languages), "Distinct writing systems remain translatable");
    check(!isPreferredPageLanguage("zh-Hans-TW", languages), "A region cannot suppress an offer for another script");
    check(!isPreferredPageLanguage("ja", languages), "Non-preferred languages remain translatable");
    check(!isPreferredPageLanguage("", languages), "Unspecified languages retain manual translation");

    // 2. Google Translate batch form encoding
    const std::string body = encodeGoogleTranslateBatchBody({"Hello world", "A&B=C"});
    check(body == "q=Hello+world&q=A%26B%3DC", "Form batch body percent-encodes reserved characters");

    // 3. Google Translate `translate_a/t` JSON response parsing
    std::vector<std::string> out;
    std::string detected;
    check(parseGoogleTranslateBatchResponse(
              R"([["Bonjour le monde","en"],["Lire","en"],["Afficher l'historique","en"]])",
              3, out, detected),
          "Parse auto-detect multi-item batch response");
    check(out.size() == 3 && out[0] == "Bonjour le monde" && out[1] == "Lire" &&
          out[2] == "Afficher l'historique" && detected == "en",
          "Auto-detect batch preserves 1-to-1 strings and detected source language");

    check(parseGoogleTranslateBatchResponse(
              R"(["Hola mundo","Leer"])", 2, out, detected),
          "Parse explicit-source multi-item batch response");
    check(out.size() == 2 && out[0] == "Hola mundo" && out[1] == "Leer" && detected.empty(),
          "Explicit-source batch extracts flat string array");

    check(parseGoogleTranslateBatchResponse(R"([["Hallo Welt","en"]])", 1, out, detected) &&
          out.size() == 1 && out[0] == "Hallo Welt" && detected == "en",
          "Parse single-item auto-detect response");

    check(!parseGoogleTranslateBatchResponse(R"(["only one"])", 2, out, detected),
          "Short response rejected");
    check(!parseGoogleTranslateBatchResponse("not json", 1, out, detected),
          "Malformed JSON rejected");

    // 4. BrowserToolbar Translate button placement, click popover, and item dispatch
    BrowserToolbar bar;
    bar.tabs = {
        {"Wikipedia", "https://en.wikipedia.org/wiki/Main_Page"},
    };
    bar.selected = 0;
    bar.setTranslateState(true, false, false);
    bar.layout(1200, 800);

    const Rect tr = bar.translateButtonRect();
    check(tr.w > 12.f && tr.h > 12.f && tr.x > 0.f && tr.right() < 1200.f,
          "Compact address bar exposes Translate button rect");

    int prepared = 0;
    int selectedId = 0;
    bar.prepareTranslateMenu = [&] {
        ++prepared;
        bar.translateItems = {
            {"Translate to English", 1000, false},
            {"Translate to French", 1001, true},
            {"Preferred Languages…", 2000, true},
            {},
            {"View Original", 2001, false},
            {"Report Translation Issue", 2002, false},
        };
    };
    bar.onTranslateItem = [&](int id) { selectedId = id; };

    InputEvent down = InputEvent::signal(InputEvent::MouseDown);
    down.x = tr.center().x;
    down.y = tr.center().y;
    check(bar.input(down), "Clicking Translate button opens popover");
    check(prepared == 1 && bar.menuOpen(), "Translate popover opens and runs prepareTranslateMenu");
    ElementContext toolbar{};
    toolbar.vpW = 1200; toolbar.vpH = 800;
    toolbar.windowActive = toolbar.darkMode = true;
    Renderer renderer;
    auto darkTranslate = [&] {
        DrawList frame;
        bar.draw(toolbar, frame, renderer, nullptr, false);
        return std::any_of(frame.glassOverlay.begin(), frame.glassOverlay.end(),
            [](const auto& g) { return g.menuSurface && g.darkMode; });
    };
    for (int i = 0; i < 30; ++i) bar.tick(1.f / 60);
    check(darkTranslate(), "Translate matches the dark toolbar in a light window");

    InputEvent esc = InputEvent::signal(InputEvent::KeyDown);
    esc.keyCode = KeyCode::Escape;
    bar.input(esc);
    check(!bar.menuOpen(), "Escape dismisses Translate popover");
    bar.tick(1.f / 60);
    check(darkTranslate(), "Translate stays dark while closing");

    // Standalone address bar layout (separate tabs) also exposes Translate button
    bar.tabLayout = "separate";
    bar.layout(1200, 800);
    const Rect sepTr = bar.translateButtonRect();
    check(sepTr.w > 12.f && sepTr.h > 12.f, "Separate tab layout exposes Translate button rect");
    (void)selectedId;
}
