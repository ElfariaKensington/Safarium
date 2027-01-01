#include "notify_store_cases.hpp"
#include "site_storage.hpp"
#include "bookmark_import_cases.hpp"
#include "extension_compatibility_cases.hpp"
#include "described_extension_cases.hpp"
#include "notify_plan_cases.hpp"
#include "browser_settings.hpp"
#include "browsing_stores.hpp"
#include "profile_store.hpp"
#include "privacy_engine.hpp"
#include "toolbar_customization.hpp"
#include "touch_discovery.hpp"
#include "touch_artwork_cases.hpp"
#include "json_lite.hpp"
#include "SXPrivacyEngine.h"
#include <sqlite3.h>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <algorithm>
#include <random>
#include <limits>
#include <thread>
#ifdef _WIN32
#include <future>
#include <windows.h>
#else
#include <csignal>
#include <sys/resource.h>
#endif

using namespace safarium;
namespace fs = std::filesystem;

int main(int argc, char** argv) {
    const std::string suite = argc > 1 ? argv[1] : "";
    if (suite == "--described-extension") {
        runDescribedExtensionTests();
        return 0;
    }
    runNotifyPlanTests();
    if (suite != "--notify") runDescribedExtensionTests();
    auto dir = fs::temp_directory_path() / ("Safarium-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(dir)) return 1;
#ifdef _WIN32
    if (_putenv_s("SAFARIUM_PROFILE_DIR", dir.string().c_str())) return 1;
#else
    if (setenv("SAFARIUM_PROFILE_DIR", dir.string().c_str(), 1)) return 1;
#endif
    if (suite == "--notify") {
        runNotifyStoreTests();
        fs::remove_all(dir);
        return 0;
    }
    if (!BrowserSettingsStore::isNewInstallation()) {
        std::cerr << "An empty profile should get first-launch setup\n";
        return 1;
    }
    {
        const auto priorData = dir / "existing-profile";
        fs::create_directory(priorData);
        if (BrowserSettingsStore::isNewInstallation()) {
            std::cerr << "A profile without settings can still have existing data\n";
            return 1;
        }
        fs::remove(priorData);
    }
    runBookmarkImportTests();
    runExtensionCompatibilityTests();
    runNotifyStoreTests();
    int failed = 0;
    auto check = [&](bool ok, const char* label) {
        if (!ok) { std::cerr << label << '\n'; ++failed; }
    };

    testTouchArtwork(check);
    {
        const std::string source = "https://www.reddit.com/comments/example/?query=private#comment";
        for (const auto* host : {"preview.redd.it", "cf.preview.redd.it", "i.redd.it"}) {
            const auto image = std::string("https://") + host + "/example.png?width=900";
            check(mediaLinkReferrer(source, image) == "https://www.reddit.com/",
                  "Reddit image opens send only the source origin");
            check(mediaLinkReferrer("https://reddit.com.example.org/", image).empty(),
                  "Unrelated openers cannot claim a Reddit referrer");
        }
        check(mediaLinkReferrer(source, "http://preview.redd.it/example.png").empty() &&
              mediaLinkReferrer(source, "https://preview.redd.it.example.org/example.png").empty() &&
              mediaLinkReferrer(source, "https://other.example.org/").empty(),
              "Image referrers do not cross insecure or unrelated destinations");
    }
    {
        namespace site = safarium::site_storage;
        check(site::domain("..NEWS.Example.COM") == "news.example.com" &&
              site::matches("news.example.com","example.com") && !site::matches("notexample.com","example.com") &&
              !site::matches("example.com","news.example.com"), "Site data removal respects domain boundaries");
        const auto root=dir/"ProfileCPP";
        for (auto sub : {"Default/Local Storage","Default/Cache","IndexedDB","Cache","Default/Bookmarks"})
            fs::create_directories(root/sub);
        for (auto base : {"LocalStorage", "Default/SessionStorage"})
            for (auto suffix : {"", "-wal", "-shm", "-journal"})
                std::ofstream(root / (std::string(base) + suffix)) << "fixture";
        std::ofstream(root / "LocalStorage-backup") << "keep";
        check(site::resume(root) && fs::exists(root/"Default/Local Storage"),"Launch leaves data alone without marker");
        check(site::schedule(root) && fs::exists(root/site::marker) && !fs::exists(root/"Default/Cache") &&
              !fs::exists(root/"Cache") && fs::exists(root/"IndexedDB") && fs::exists(root/"LocalStorage"),
              "Clear caches now, defer open site databases");
        check(site::resume(root) && !fs::exists(root/site::marker) && !fs::exists(root/"IndexedDB") &&
              !fs::exists(root/"Default/Local Storage") && fs::exists(root/"Default/Bookmarks") &&
              site::resume(root),"Next launch finishes only requested site data removal exactly once");
        for (auto base : {"LocalStorage", "Default/SessionStorage"})
            for (auto suffix : {"", "-wal", "-shm", "-journal"})
                check(!fs::exists(root / (std::string(base) + suffix)), "Clear SQLite DOM storage and journals");
        check(fs::exists(root / "LocalStorage-backup"), "Keep similarly named files outside DOM storage");
#ifdef _WIN32
        // Chromium can keep a delete-pending cache entry open until shutdown.
        // Release the handle on timeout too, so a regression cannot hang CTest.
        const auto cacheFile = root / "Cache" / "Cache_Data" / "busy";
        fs::create_directories(cacheFile.parent_path());
        auto held = CreateFileW(cacheFile.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "Open shared cache entry");
        if (held != INVALID_HANDLE_VALUE) {
            auto clearing = std::async(std::launch::async, [&] { return site::schedule(root); });
            const auto ready = clearing.wait_for(std::chrono::seconds(5));
            CloseHandle(held);
            check(clearing.get() && ready == std::future_status::ready && fs::exists(root / site::marker),
                  "Clearing data must return while Chromium still has a shared cache file open");
            check(site::resume(root) && !fs::exists(root / "Cache") && !fs::exists(root / site::marker),
                  "Restart must finish cache removal after the handle closes");
        }
#endif
        std::error_code ec;
        fs::create_directory_symlink(root/"Default/Bookmarks",root/"Storage",ec);
        if (!ec) {
            check(site::schedule(root) && !site::resume(root) && fs::exists(root/site::marker) &&
                  fs::exists(root/"Default/Bookmarks"),"Never follow storage links outside cleanup targets");
            fs::remove(root/"Storage");
            check(site::resume(root) && !fs::exists(root/site::marker),"Retry interrupted site cleanup");
        }
    }
    Json parsed;
    const std::string special = std::string("\0\x01\x7f", 3) + "\n\t\r\b\f\"\\\u2028\u2029</script>🌍";
    auto literal = Json::escape(special, true);
    check(literal == R"("\u0000\u0001\u007F\n\t\r\b\f\"\\\u2028\u2029\u003C/script>🌍")" &&
          Json::parse(literal, parsed) && parsed.asString() == special, "JSStringLiteral scalar escaping and Unicode preservation");
    check(Json::parse(R"("\ud83c\udf0d")", parsed) && parsed.asString() == "🌍" &&
          !Json::parse(R"("\ud83c")", parsed) && !Json::parse(R"("\udc00")", parsed) &&
          !Json::parse(R"("\u00XY")", parsed), "Valid surrogate pairs, isolated surrogates and invalid escape digits");

    // FaviconCache touch discovery: ordered HTML, root, metadata and manifest probes.
    auto touch = discoverTouchIcons(R"HTML(
        <HEAD>
        <link rel="apple-touch-icon" href="small.png" sizes="120x120">
        <LINK REL = "APPLE-TOUCH-ICON" HREF = ' large image.png ' sizes="16x16 180X180">
        <link rel="apple-touch-icon-precomposed" href="../composed.png" sizes=180x180>
        <base href="//cdn.example/assets/">
        <link rel="icon" href="standard.png" sizes="512x512">
        <link rel="fluid-icon" href="fluid.png">
        <link rel="icon" href='unknown.png' sizes='32x48 32x32x32'>
        <link rel="manifest" href="manifest.json">
        <link rel="mask-icon icon" href="mask.png">
        <link rel="icon" href="data:image/png;base64,AAAA">
        <link rel="icon" href="http://[bad">
        <meta name="theme-color" content="#224466">
        <meta name="theme-color" content="#111111">
        <meta itemprop="image" content="/meta.png?x=1&amp;y=2">
        <meta NAME="msapplication-TileImage" content="tile.png">
        <!-- <link rel="apple-touch-icon" href="comment.png" sizes="9999x9999"> -->
        </HEAD>
        <link rel="apple-touch-icon" href="body.png" sizes="9999x9999">
        )HTML", "https://final.example:8443/blog/post", "https://requested.example/");
    check(touch.probes.size() == 18 && touch.probes[0].url == "https://cdn.example/composed.png" &&
          touch.probes[1].url == "https://cdn.example/assets/large%20image.png" &&
          touch.probes[2].url == "https://cdn.example/assets/small.png", "Touch declarations ordered by size and precomposition");
    check(touch.probes.size() == 18 && touch.probes[3].url == "https://final.example:8443/apple-touch-icon-precomposed.png" &&
          touch.probes[7].url == "https://final.example:8443/apple-touch-icon-120x120.png" &&
          touch.probes[8].url == "https://requested.example/apple-touch-icon-precomposed.png" &&
          touch.probes[13].url == "https://cdn.example/assets/standard.png" &&
          touch.probes[14].url == "https://cdn.example/assets/fluid.png" &&
          touch.probes[15].url == "https://cdn.example/assets/unknown.png", "Redirect roots precede ranked standard and fluid icons");
    check(touch.probes.size() == 18 && touch.probes[16].url == "https://cdn.example/meta.png?x=1&y=2" &&
          touch.probes[16].strictSquare && touch.probes[17].strictSquare && touch.themeColorHex == "#224466" &&
          touch.manifestURL.empty(), "Square metadata, first theme color and declared-Apple manifest suppression");
    auto noApple = discoverTouchIcons(R"HTML(<base href="/static/"><link rel="manifest" href="../app.webmanifest">
        <link rel="icon" href="/apple-touch-icon.png"><link rel="icon" href="https://site.example/apple-touch-icon.png">
        <link rel="icon" href="outside.png" href="inside.png" sizes="99999999999999999999x99999999999999999999">)HTML",
        "https://site.example/path/page", "https://site.example/");
    check(noApple.probes.size() == 6 && noApple.probes.back().url == "https://site.example/static/inside.png" &&
          noApple.manifestURL == "https://site.example/app.webmanifest", "Root deduplication, rooted base, duplicate attributes and overflow-safe size");
    bool declared = false;
    auto tabIcons = discoverTabFavicons(R"HTML(<base href="/assets/">
        <link rel="apple-touch-icon" href="touch.png">
        <link rel="icon" href="large.png" sizes="512x512">
        <link rel="shortcut icon" href="favicon.ico" sizes="32x32">
        <link rel="icon" href="small.png" sizes="32x32">
        <link rel="mask-icon icon" href="mask.svg">
        <link rel="icon" href="icon.svg">)HTML",
        "https://site.example/article", "https://site.example/", &declared);
    check(declared && tabIcons.size() == 8 &&
          tabIcons[0].url == "https://site.example/assets/small.png" &&
          tabIcons[1].url == "https://site.example/assets/favicon.ico" &&
          tabIcons[4].url == "https://site.example/favicon.ico" &&
          tabIcons[5].url == "https://site.example/assets/touch.png",
          "Swift favicon ranking prefers standard PNG and ICO before touch fallback");
    auto manifest = manifestTouchIcons(R"JSON({"icons":[
        {"src":"small.png","sizes":"48x48"},{"src":"unsized.png","sizes":"any"},
        {"src":"mid.png","sizes":"72x72"},{"src":"../large.png","sizes":"128x128 512x512"},
        {"src":"//other.example/next.png","sizes":"256X256"},{"src":"nonsquare.png","sizes":"64x128"}
        ]})JSON", "https://site.example/static/app.webmanifest");
    check(manifest.size() == 3 && manifest[0].url == "https://site.example/large.png" &&
          manifest[1].url == "https://other.example/next.png" &&
          manifest[2].url == "https://site.example/static/mid.png" &&
          !manifest[2].strictSquare, "Manifest ranks large square declarations and caps probes at three");
    check(manifestTouchIcons("{\"icons\":[{\"src\":\"icon.png\"}]} trailing", "https://site.example/manifest").empty() &&
          manifestTouchIcons("invalid", "https://site.example/manifest").empty(),
          "Malformed manifest is ignored");

    // CustomizeToolbarTests: item model, placement, reset, persistence, and per-mode isolation.
    using Item = ToolbarItem;
    using Side = ToolbarSide;
    using Items = std::vector<Item>;
    const Items factoryActions = {Item::downloads, Item::share, Item::newTab, Item::tabOverview};
    const Items factoryClusters = {Item::sidebar, Item::backForward, Item::privacyReport};
    ToolbarCustomizationStore standardToolbar;
    ToolbarCustomizationStore privateToolbar(true);
    check(standardToolbar.leftActionOrder.empty() && standardToolbar.rightActionOrder == factoryActions &&
          standardToolbar.leftClusters == factoryClusters && standardToolbar.rightClusters.empty() &&
          standardToolbar.showsStandalonePrivacyShield(), "Toolbar factory actions and free-standing clusters");
    std::set<std::string> itemLabels;
    int movableCount = 0, spacerCount = 0;
    for (int n = int(Item::sidebar); n <= int(Item::fixedSpace); ++n) {
        auto item = static_cast<Item>(n);
        itemLabels.insert(toolbarItemLabel(item));
        movableCount += isMovableAction(item);
        spacerCount += isSpacer(item);
        check(toolbarItemSymbol(item).empty() == isSpacer(item), "Toolbar symbols exist except for spacers");
    }
    check(itemLabels.size() == 19 && !itemLabels.contains("") && movableCount == 14 && spacerCount == 2 &&
          toolbarItemLabel(Item::addressBar) == "Address and Search" && toolbarItemLabel(Item::fixedSpace) == "Space",
          "Toolbar item IDs and labels match reference");
    standardToolbar.placeAction(Item::share, Side::left);
    standardToolbar.placeAction(Item::zoom, Side::left, 99);
    standardToolbar.placeAction(Item::reload, Side::left, -5);
    standardToolbar.placeAction(Item::history, Side::left, 1);
    check(standardToolbar.leftActionOrder == Items{Item::reload, Item::history, Item::share, Item::zoom} &&
          standardToolbar.rightActionOrder == Items{Item::downloads, Item::newTab, Item::tabOverview},
          "Toolbar insertion indices clamp and move items across sides");
    auto revision = standardToolbar.revision;
    standardToolbar.placeAction(Item::sidebar, Side::right);
    standardToolbar.setVisible(true, Item::zoom);
    check(standardToolbar.revision == revision && standardToolbar.leftActionOrder.size() == 4,
          "Invalid or unchanged placements do not revise toolbar");
    standardToolbar.setVisible(false, Item::share);
    standardToolbar.setVisible(true, Item::share);
    standardToolbar.toggle(Item::sidebar);
    standardToolbar.setVisible(false, Item::addressBar);
    check(standardToolbar.rightActionOrder == factoryActions && !standardToolbar.isVisibleInToolbar(Item::sidebar) &&
          !standardToolbar.isVisibleInToolbar(Item::addressBar), "Toolbar visibility and default action restoration");
    standardToolbar.addSpacer(Item::flexibleSpace, Side::left);
    standardToolbar.addSpacer(Item::fixedSpace, Side::left);
    for (int i = 0; i < 5; ++i) standardToolbar.addSpacer(Item::fixedSpace, Side::right);
    check(standardToolbar.leftSpacerExtraWidth() == 80 && standardToolbar.rightSpacerExtraWidth() == 72 &&
          standardToolbar.rightSpacers().size() == 3, "Toolbar spacer widths and caps");
    standardToolbar.addSpacer(Item::flexibleSpace, Side::right);
    standardToolbar.setVisible(false, Item::fixedSpace);
    check(standardToolbar.leftSpacerExtraWidth() == 56 && standardToolbar.rightSpacerExtraWidth() == 0,
          "Hiding a spacer removes all instances on both sides");
    standardToolbar.placeAction(Item::privacyReport, Side::right, 0);
    check(!standardToolbar.showsStandalonePrivacyShield() && standardToolbar.isVisibleInToolbar(Item::privacyReport),
          "Privacy shield moved into an action capsule");
    standardToolbar.setVisible(false, Item::privacyReport);
    check(!standardToolbar.showsStandalonePrivacyShield() && !standardToolbar.isVisibleInToolbar(Item::privacyReport) &&
          !ToolbarCustomizationStore().showsStandalonePrivacyShield(), "Removing capsule shield does not resurrect the standalone shield");
    standardToolbar.setVisible(true, Item::privacyReport);
    standardToolbar.placeCluster(Item::backForward, Side::right);
    standardToolbar.placeCluster(Item::privacyReport, Side::right, 0);
    standardToolbar.placeCluster(Item::sidebar, Side::left, 5);
    check(standardToolbar.leftClusters == Items{Item::sidebar} && standardToolbar.rightClusters == Items{Item::privacyReport, Item::backForward} &&
          standardToolbar.showsStandalonePrivacyShield(), "Move and restore ordered free-standing toolbar clusters");
    standardToolbar.placeAction(Item::privacyReport, Side::left);
    standardToolbar.placeCluster(Item::privacyReport, Side::left);
    standardToolbar.placeCluster(Item::sidebar, Side::left, 5);
    check(standardToolbar.leftClusters.front() == Item::sidebar && standardToolbar.showsStandalonePrivacyShield() &&
          std::find(standardToolbar.leftActionOrder.begin(), standardToolbar.leftActionOrder.end(), Item::privacyReport) == standardToolbar.leftActionOrder.end(),
          "Sidebar remains outermost and standalone shield leaves action capsules");
    standardToolbar.splitClusters({Item::sidebar, Item::backForward, Item::privacyReport});
    check(standardToolbar.leftClusters.empty() && standardToolbar.rightClusters == Items{Item::sidebar, Item::privacyReport, Item::backForward},
          "Address bar split preserves cluster order");
    check(privateToolbar.rightActionOrder == factoryActions && privateToolbar.isVisibleInToolbar(Item::sidebar) &&
          privateToolbar.showsStandalonePrivacyShield() && privateToolbar.revision == 0, "Regular toolbar mutations stay outside private mode");
    privateToolbar.placeAction(Item::print, Side::left);
    privateToolbar.setVisible(false, Item::backForward);
    ToolbarCustomizationStore reopenedStandard;
    ToolbarCustomizationStore reopenedPrivate(true);
    check(reopenedStandard.rightClusters == standardToolbar.rightClusters && !reopenedStandard.isVisibleInToolbar(Item::sidebar) &&
          reopenedStandard.leftSpacerExtraWidth() == 56 && reopenedPrivate.leftActionOrder == Items{Item::print} &&
          !reopenedPrivate.isVisibleInToolbar(Item::backForward) && reopenedPrivate.isVisibleInToolbar(Item::sidebar),
          "Toolbar state persists independently for each mode");
    privateToolbar.resetToDefaults();
    check(privateToolbar.rightActionOrder == factoryActions && privateToolbar.leftClusters == factoryClusters &&
          privateToolbar.leftActionOrder.empty() && privateToolbar.isVisibleInToolbar(Item::backForward) &&
          !ToolbarCustomizationStore().isVisibleInToolbar(Item::sidebar), "Private reset retains regular layout");
    std::ofstream(dir / "toolbar-customization.json") << R"({"version":2,"rightActionOrder":["zoom","sidebar","bad","flexibleSpace","zoom"],"leftClusters":["backForward","backForward","invalid"],"rightClusters":["sidebar"],"rightSpacers":["fixedSpace","zoom"],"hiddenDefaultIDs":["invalid"]})";
    ToolbarCustomizationStore malformedToolbar;
    check(malformedToolbar.rightActionOrder == Items{Item::zoom} && malformedToolbar.leftClusters == Items{Item::backForward, Item::privacyReport} &&
          malformedToolbar.rightClusters == Items{Item::sidebar} && malformedToolbar.rightSpacerExtraWidth() == 24 &&
          malformedToolbar.isVisibleInToolbar(Item::addressBar), "Malformed toolbar values are filtered and missing clusters restored");
    std::ofstream(dir / "toolbar-customization.json") << R"({"version":1,"hiddenDefaultIDs":["sidebar","share"],"enabledExtraIDs":["zoom","reload"]})";
    ToolbarCustomizationStore legacyToolbar;
    check(legacyToolbar.rightActionOrder == Items{Item::zoom, Item::reload, Item::downloads, Item::newTab, Item::tabOverview} &&
          !legacyToolbar.isVisibleInToolbar(Item::sidebar) && !legacyToolbar.isVisibleInToolbar(Item::share), "Legacy toolbar layout migrates into ordered actions");
    legacyToolbar.resetToDefaults();
    check(legacyToolbar.leftActionOrder.empty() && legacyToolbar.rightActionOrder == factoryActions &&
          legacyToolbar.leftClusters == factoryClusters && legacyToolbar.rightClusters.empty() &&
          legacyToolbar.showsStandalonePrivacyShield(), "Toolbar reset restores factory layout");

    // URLInputNormalizerTests + AddressBarPopoverTests from SafariShell.
    using Store = BrowserSettingsStore;
    using Engine = SearchEngineId;
    auto resolve = [](const char* text) { return Store::resolveInputToUrl(Engine::Google, text); };
    for (auto input : {"localhost", "localhost:8080/api", "printer.local", "foo.localhost",
                       "192.168.0.1", "127.0.0.1:80/a", "[::1]:8080", "[::1]", "LOCALHOST/x"}) {
        check(Store::isLocalHostInput(input) && resolve(input) == std::string("http://") + input, input);
    }
    for (auto input : {"localhost.example.com", "localhost:", "localhost:abc", "1.2.3", "10.0.0.5.6",
                       "300.1.1.1", "example.com:8080", "a.local.b", "::1"})
        check(!Store::isLocalHostInput(input), input);
    for (auto input : {"HTTP://EXAMPLE.COM", "about:blank", "chrome://settings", "chrome-extension://abc/popup.html",
                       "view-source:https://example.com", "file:///tmp/a.html", "ftp://example.com/file",
                       "mailto:user@example.com", "tel:123", "sms:123", "safarium://history"})
        check(resolve(input) == input, input);
    for (auto text : {"javascript:alert(1)", "javascript:document.title", "https://exa mple.com",
                      "exa\tmple.com", "github.com swift", "history", "::1"})
        check(resolve(text) == Store::buildSearchUrl(Engine::Google, text), text);
    check(resolve("  \t") == "safarium://start", "Whitespace goes to Start Page");
    check(resolve(" example.com:8443/a?b=2 ") == "https://example.com:8443/a?b=2", "Trim domain and path");
    check(Store::extractHost("https://user@EXAMPLE.org:8000/p") == "example.org" &&
          Store::extractHost("http://[::1]:8080/a") == "[::1]" &&
          Store::extractHost("http://[::1]/") == "[::1]", "Authority boundaries");
    check(resolve("c++ a&b#d") == "https://www.google.com/search?q=c%2B%2B%20a%26b%23d", "Search escaping");
    check(resolve("東京 天気") == "https://www.google.com/search?q=%E6%9D%B1%E4%BA%AC%20%E5%A4%A9%E6%B0%97",
          "UTF-8 search");
    check(Store::buildSearchUrl(Engine::Kagi, "cats") == "https://kagi.com/search?q=cats" &&
          Store::buildSearchUrl(Engine::Perplexity, "cats") == "https://www.perplexity.ai/search?q=cats",
          "SafariShell search providers");
    for (const auto& provider : Store::searchEngines()) {
        const std::string query = "weather & tides + 5";
        const auto url = Store::buildSearchUrl(provider.id, query);
        check(SuggestionUsageStore::extractedSearchQuery(url) == query, "Recognize searches from every provider");
    }
    check(SuggestionUsageStore::extractedSearchQuery("https://www.google.co.uk/search?q=first&q=second") == "first",
          "Regional search URLs use the first query parameter");
    for (auto url : {"https://google.com.example.test/search?q=term", "https://search.brave.com/searching?q=term",
                     "https://www.startpage.com/do/searching?q=term", "https://www.startpage.com.example.test/do/search?q=term",
                     "https://kagi.com/search_settings?q=term", "https://www.google.com/search#?q=term"}) {
        check(SuggestionUsageStore::extractedSearchQuery(url).empty(), "Only recognize provider hosts and search paths");
    }
    {
        std::ofstream(dir / "settings-cpp.json") << R"({"startPageOrder":["readingList","unknown","readingList",5,"favorites"]})";
        const auto restored = Store().data().startPageOrder;
        check(restored.front() == start_page::ReadingList && restored[1] == start_page::Favorites &&
              std::is_permutation(restored.begin(), restored.end(), start_page::defaultOrder.begin()),
              "Ignore duplicate and invalid Start Page keys, then append missing sections");
        HistoryStore sites((dir / "frequent").string());
        sites.recordVisit("https://once.example/", "Once");
        sites.recordVisit("https://www.repeat.example/first", "Start");
        sites.recordVisit("https://other.example/", "Other");
        sites.recordVisit("https://other.example/", "Other");
        sites.recordVisit("https://repeat.example/latest", "Last");
        sites.recordVisit("https://repeat.example/latest", "Last");
        auto top = sites.frequentSites();
        check(top.size() == 2 && top[0].host == "repeat.example" && top[0].visits == 3 &&
              top[0].url == "https://repeat.example/latest" && sites.frequentSites(1).size() == 1,
              "Group repeated web visits by host and open the latest URL");
        sites.clearSince(0);
        check(sites.frequentSites().empty(), "Clearing history clears frequent sites");
    }
    std::ofstream(dir / "settings-cpp.json") << R"({"searchEngine":6,"refractiveGlassToolbar":true})";
    BrowserSettingsStore settings;
    check(!Store::isNewInstallation() && !settings.data().welcomePending, "Skip setup on existing installations");
    check(settings.data().searchEngine == Engine::Brave, "Preserve provider in pre-migration profiles");
    check(!settings.data().goldenGateSuggestionLayout, "Older profiles retain the default suggestion layout");
    std::ofstream(dir / "settings-cpp.json") << R"({"safariSuggestionLayout":true})";
    check(Store().data().goldenGateSuggestionLayout, "Preserve the previous suggestion layout selection");
    settings.data().goldenGateSuggestionLayout = true;
    check(settings.save() && Store().data().goldenGateSuggestionLayout, "GoldenGate suggestion layout survives restart");
    settings.data().goldenGateSuggestionLayout = false;
    check(settings.save() && !Store().data().goldenGateSuggestionLayout, "Can switch back from GoldenGate");
    settings.data().welcomePending = true;
    check(settings.save() && Store().data().welcomePending, "Resume an interrupted welcome without replaying the film");
    settings.data().welcomePending = false;
    check(settings.save() && !Store().data().welcomePending, "Dismissed welcome stays dismissed");
    settings.data().searchEngine = Engine::Kagi;
    settings.data().privateSearchEngine = Engine::Yahoo;
    check(settings.data().effectiveSearchEngine(true) == Engine::Kagi, "Shared search default");
    settings.data().samePrivateSearch = false;
    check(!settings.data().showFavoritesBar, "Favorites Bar is hidden in profiles without a preference");
    {
        std::ifstream file(dir / "settings-cpp.json");
        const std::string saved((std::istreambuf_iterator<char>(file)), {});
        check(saved.find("refractiveGlassToolbar") == std::string::npos && saved.find("searchEngine") != std::string::npos,
              "Saving a legacy profile retires the old toolbar option");
    }
    check(settings.data().tabLayout == "compact" && settings.data().cmdNumberSwitch &&
          !settings.data().autoCloseSeconds() && !settings.data().activateNewTabs, "Swift tab defaults");
    {
        auto p = settings.data();
        check(p.referrerTrimming && !p.globalPrivacyControl && !p.minFontEnabled &&
              p.advancedFingerprint && !p.autofillPasswords && !p.privacyProtectionLevel,"Privacy and AutoFill defaults");
        p.advancedFingerprintScope=0;
        p.stripTrackingParameters=false;
        check(p.stripLinks(true) && !p.stripLinks(false),"Private browsing link protection respects scope");
        settings.data().minFontSize = 4;
        settings.data().privacyProtectionLevel = 1;
        settings.data().globalPrivacyControl = true;
        settings.data().extensionToolbar.zones["fixture"] = "inSidebarGroup";
        settings.data().privateExtensionToolbar.zones["fixture"] = "inRightActionsGroup";
        settings.data().extensionToolbar.zones["second"] = "inBackForwardGroup";
        settings.save();
        BrowserSettingsStore layouts;
        check(layouts.data().extensionToolbar.zones["fixture"] == "afterSidebar" &&
              layouts.data().privateExtensionToolbar.zones["fixture"] == "trailing" &&
              layouts.data().extensionToolbar.zones["second"] == "leftOfAddressBar",
              "Private and regular extension placements persist separately");
        auto restored = BrowserSettingsStore().data();
        check(restored.minFontSize==4 && restored.privacyProtectionLevel==1 && restored.globalPrivacyControl,
            "Advanced settings and protection level persist");
    }
    check(settings.data().pullToRefresh, "Pull-to-refresh defaults to enabled");
    settings.data().pullToRefresh = false;
    settings.data().tabLayout = "vertical";
    settings.data().cmdNumberSwitch = false;
    settings.data().autoCloseTabs = 2;
    settings.data().openPagesInTabs = 2;
    settings.data().showFavoritesBar = true;
    check(settings.data().startPageOrder == start_page::defaultOrder && !settings.data().showFrequentlyVisited,
          "Frequently Visited is opt-in on existing profiles");
    std::swap(settings.data().startPageOrder.front(), settings.data().startPageOrder.back());
    settings.data().showFrequentlyVisited = true;
    settings.data().showSuggestionsInStartPage = false;
    settings.data().showFullWebsiteAddress = true;
    SiteSettings site;
    site.contentBlockers = false;
    site.popUpBlocker = false;
    site.readerAuto = true;
    settings.data().showRecentlyViewed = false;
    settings.data().showBackgroundImage = true;
    settings.setSiteSettingsForHost("www.example.org", site);
    auto saved = BrowserSettingsStore().siteSettingsForHost("https://example.org/path");
    check(!saved.contentBlockers && !saved.popUpBlocker && saved.readerAuto, "Site settings");
    check(BrowserSettingsStore().siteSettingsForHost("example.net").contentBlockers, "Site isolation");
    settings.setDefaultWebsitePolicy(WebsitePolicy::Camera, 1);
    settings.setWebsitePolicy("example.org", WebsitePolicy::Camera, 2);
    settings.setDefaultWebsitePolicy(WebsitePolicy::PageZoom, 5);
    check(settings.siteSettingsForHost("example.org").camera == "Allow" &&
          settings.siteSettingsForHost("example.net").camera == "Deny", "Website policies override defaults individually");
    settings.removeWebsitePolicy("example.org", WebsitePolicy::Camera);
    BrowserSettingsStore policiesReopened;
    auto inherited = policiesReopened.siteSettingsForHost("example.org");
    check(inherited.camera == "Deny" && inherited.pageZoom == 1.25f && !inherited.contentBlockers &&
          inherited.readerAuto && !(inherited.configuredPolicies & websitePolicyBit(WebsitePolicy::Camera)),
          "Removing one site policy restores its persisted default and preserves unrelated overrides");

    BrowserSettingsStore reopened;
    check(reopened.data().tabLayout == "vertical" && !reopened.data().cmdNumberSwitch &&
          reopened.data().autoCloseSeconds() == 604800 && reopened.data().openPagesInTabs == 2,
          "Layout, short cuts, opening policy and inactivity preferences survive relaunch");
    check(reopened.data().showFavoritesBar, "Favorites Bar visibility persists");
    check(reopened.data().startPageOrder == settings.data().startPageOrder && reopened.data().showFrequentlyVisited &&
          !reopened.data().showSuggestionsInStartPage, "Persist order and independently preserve Suggestions sources");
    check(reopened.data().showFullWebsiteAddress, "Full address preference persists");
    check(!reopened.data().pullToRefresh, "Pull-to-refresh disable preference persists");
    check(!reopened.data().showRecentlyViewed && reopened.data().showBackgroundImage, "Start Page preferences");

    check(reopened.data().effectiveSearchEngine(true) == Engine::Yahoo &&
          reopened.data().effectiveSearchEngine(false) == Engine::Kagi, "Separate private provider persists");

    HistoryStore history;
    BookmarksStore bookmarks;
    history.recordVisit("https://journal.example/notes", "Journal notes");
    bookmarks.addBookmark("Journal saved", "https://journal-book.example/");
    history.recordVisit("http://www.journal-book.example", "Journal saved");
    std::vector<OpenTabSuggestion> open = {{17, "Journal tab", "https://journal-tab.example/", false},
                                         {18, "Journal active", "https://journal-active.example/", true}};
    auto suggest = [&](bool priv, size_t limit = 9) {
        return SuggestionEngine::suggest("Journal", history, bookmarks, Engine::Yahoo, limit, priv, open);
    };
    using Kind = SuggestionKind;
    auto rows = suggest(false);
    check(rows.size() == 5 && rows[0].kind == Kind::TopHit && rows[0].title == "journal-tab.example" &&
          rows[1].kind == Kind::SwitchToTab && rows[1].slotId == 17 && rows[2].kind == Kind::Search &&
          rows[2].url == "https://search.yahoo.com/search?p=Journal" && rows[3].kind == Kind::Bookmark &&
          rows[4].kind == Kind::History, "Top Hit, inactive tabs, query, deduplicated bookmarks and history");
    auto priv = suggest(true);
    check(priv.size() == 4 && priv.back().kind == Kind::Bookmark &&
          std::none_of(priv.begin(), priv.end(), [](const auto& row) { return row.url == "https://journal.example/notes"; }),
          "Private suggestions retain bookmarks and exclude history");
    check(suggest(false, 0).empty() && suggest(false, 1).front().kind == Kind::Search, "Suggestion limits");
    // SuggestionUsageStore: explicit selections are stronger than passive visits, and private usage stays isolated.
    SuggestionUsageStore usage;
    const std::string learnedUrl = "https://www.learned.example/Notes/?utm_source=test&id=42";
    usage.recordURLSelection("ln", learnedUrl, "Learned Notes", false);
    usage.recordURLSelection("ln", learnedUrl, "Learned Notes", false);
    usage.recordPassiveVisit("https://learned.example/notes/?id=42", "Learned Notes", false);
    usage.recordURLSelection("ln", "https://private.example/", "Private", true);
    usage.recordSearchSelection("weather", "weather seattle", false);
    usage.recordSearchSelection("weather", "weather seattle", false);
    usage.recordSearchSelection("weather", "weather private", true);
    usage.recordPassiveVisit("https://www.google.com/search?q=weather+tomorrow", "Search", false);
    usage.recordPassiveVisit("https://login.example/", "Sign In", false);
    usage.updateStoredTitle(learnedUrl, "Updated Notes", false);
    SuggestionUsageStore reopenedUsage;
    auto learned = reopenedUsage.learnedURLCandidates("ln");
    check(learned.size() == 1 && learned.front().displayURL.find("utm_") == std::string::npos &&
          learned.front().title == "Updated Notes" && learned.front().count == 2,
          "Learned URL aliases, canonical tracking cleanup, title update and private isolation persist");
    check(SuggestionUsageStore::normalizeURLKey(learnedUrl) == "learned.example/notes?id=42" &&
          reopenedUsage.learnedBoost("ln", "https://learned.example/notes?id=42").hasStrongPrefixMatch,
          "Learned URL keys match equivalent spelling and paths");
    auto learnedSearches = reopenedUsage.learnedSearchSuggestions("weather");
    check(learnedSearches.size() == 2 && learnedSearches[0] == "weather seattle" &&
          learnedSearches[1] == "weather tomorrow" && reopenedUsage.prefersSearchIntent("weather") &&
          reopenedUsage.learnedURLCandidates("login").empty(), "Search intent and harvested search history persist without login noise");
    auto adaptive = SuggestionEngine::suggest("ln", history, bookmarks, Engine::Google, 9, false, {}, &reopenedUsage);
    check(!adaptive.empty() && adaptive.front().kind == Kind::TopHit && adaptive.front().url.find("learned.example") != std::string::npos,
          "Previously selected URL supplies a shorthand Top Hit without browsing history");
    auto privateAdaptive = SuggestionEngine::suggest("ln", history, bookmarks, Engine::Google, 9, true, {}, &reopenedUsage);
    check(std::none_of(privateAdaptive.begin(), privateAdaptive.end(), [](const auto& row) { return row.url.find("learned.example") != std::string::npos; }),
          "Private suggestions exclude learned destinations");
    auto searchAdaptive = SuggestionEngine::suggest("weather", history, bookmarks, Engine::Google, 9, false, {}, &reopenedUsage);
    check(std::any_of(searchAdaptive.begin(), searchAdaptive.end(), [](const auto& row) { return row.kind == Kind::Search && row.title == "weather seattle"; }),
          "Previously selected search queries appear in suggestions");
    // The exact bucket keeps eight URLs. A weak exact match wins until it is evicted.
    for (int i = 0; i < 8; ++i) {
        reopenedUsage.recordURLSelection("l", "https://other" + std::to_string(i) + ".example/", "Other", false);
        if (i == 1) check(!reopenedUsage.learnedBoost("l", learnedUrl).hasStrongPrefixMatch,
                          "Weak exact alias takes precedence over stronger longer aliases");
    }
    check(reopenedUsage.learnedBoost("l", learnedUrl).hasStrongPrefixMatch,
          "An evicted alias still matches through its longer prefix");
    reopenedUsage.removeURLs({"https://learned.example/notes?id=42"});
    check(SuggestionUsageStore().learnedURLCandidates("ln").empty(), "Removing history destination removes learned prefix candidates");
    const auto otherResults = Store::buildSearchUrl(Engine::Brave, "Weather tomorrow");
    reopenedUsage.removeURLs({"https://www.google.com/search?q=weather+tomorrow"}, {{otherResults}});
    check(SuggestionUsageStore().learnedSearchSuggestions("weather") == learnedSearches,
          "A remaining result from another provider keeps the same learned query");
    reopenedUsage.removeURLs({otherResults});
    check(SuggestionUsageStore().learnedSearchSuggestions("weather") == std::vector<std::string>{"weather seattle"},
          "Deleting one search visit removes that query from learned suggestions and preserves other matches");
    reopenedUsage.removeEntries(0);
    check(SuggestionUsageStore().learnedSearchSuggestions("weather").empty(), "Clearing history removes learned searches");
    reopenedUsage.recordURLSelection("old", "https://old.example/", "Old", false, 1000);
    check(reopenedUsage.learnedBoost("old", "https://old.example/", 1000 + 14 * 86400).totalScore <
          reopenedUsage.learnedBoost("old", "https://old.example/", 1000).totalScore,
          "Learned affinity decays over time");
    reopenedUsage.clearAll();
    check(SuggestionUsageStore().learnedURLCandidates("old", 1000).empty(), "Clear all resets adaptive learning");
    auto typed = SuggestionEngine::suggest("journal.example/n", history, bookmarks, Engine::Google);
    check(typed.size() >= 2 && typed[0].url == "https://journal.example/n", "An explicit path wins over history");
    for (const std::string input : {"localhost:8080/re", "[::1]:8080/re"}) {
        const auto url = "http://" + input;
        history.recordVisit(url + "port", "Longer");
        auto local = SuggestionEngine::suggest(input, history, bookmarks, Engine::Google);
        check(!local.empty() && local.front().kind == Kind::TopHit && local.front().url == url,
              "A local address wins over a longer history match");
    }
    auto unicode = SuggestionEngine::suggest("ÜNÏ", history, bookmarks, Engine::Google, 9, false,
                                             {{21, "Ünïcode Page", "https://unicode.example/", false}});
    check(unicode.size() == 3 && unicode.front().kind == Kind::TopHit && unicode[1].title == "Ünïcode Page",
          "Unicode prefix matches without changing the displayed title");
    history.recordVisit("https://city.example/", "École");
    bookmarks.addBookmark("À bientôt", "https://sun.example/");
    check(history.search("ÉCOLE").size() == 1 && bookmarks.search("À BIENTÔT").size() == 1,
          "Unicode history and bookmark matches");

    // AssetLoaderHistoryTests: normalized repeat visits, trimming, recency and title updates.
    auto visitsBefore = history.entries().size();
    for (auto url : {"file:///tmp/a.html", "safarium://start", "about:blank", "ftp://example.com/a"})
        history.recordVisit(url, "Internal");
    check(history.entries().size() == visitsBefore, "Non-web schemes are excluded from browsing history");
    history.recordVisit("https://www.repeat.example/path/#first", "  First  ");
    history.recordVisit("https://other.example/", "");
    history.recordVisit("HTTPS://repeat.example:443/path#second", "  ");
    check(history.entries().size() == visitsBefore + 2 &&
          history.entries().front().url == "HTTPS://repeat.example:443/path#second" &&
          history.entries().front().title == "First" &&
          history.entries().front().visitCount == 2, "Normalized repeat visit moves to front");
    check(history.updateTitle("https://www.repeat.example/path", "  New title  ") &&
          !history.updateTitle("https://repeat.example/path", "about:blank") &&
          history.entries().front().title == "New title" &&
          history.entries().front().visitCount == 2, "Late title update preserves visit count");
    history.recordVisit("https://repeat.example:8443/path", "Port");
    history.recordVisit("https://repeat.example/Path", "Case");
    history.recordVisit("https://repeat.example/path?q=1", "Query");
    check(history.entries().size() == visitsBefore + 5, "History keeps distinct ports, paths and queries");
    check(HistoryStore().entries().front().title == "Query", "Recent visit ordering persists");
    check(history.removeUrl("http://www.repeat.example/path/") &&
          history.entries().size() == visitsBefore + 4, "Normalized history deletion");
    {
        const auto historyDir = (dir / "imported-history").string();
        const double first = 1700000123.75, second = first + 1;
        HistoryStore imported(historyDir);
        check(imported.mergeImported({{"https://earlier.example/", "Earlier", 1, first},
                                      {"https://later.example/", "Later", 1, second}}), "Import fractional visit times");
        HistoryStore reopened(historyDir);
        check(reopened.entries().size() == 2 && reopened.entries()[0].lastVisitedUnix == second &&
              reopened.entries()[1].lastVisitedUnix == first && reopened.clearSince(second) == 1 &&
              reopened.entries().front().title == "Earlier", "Restart preserves imported visit times and clear boundaries");
        const auto file = fs::path(historyDir) / "browsing-history.json";
        const auto previous = fs::path(historyDir) / "previous.json";
        const auto revision = reopened.revision();
        fs::rename(file, previous);
        fs::create_directory(file);
        check(reopened.clearSince(0) < 0 && reopened.revision() == revision &&
              reopened.entries().size() == 1, "A failed clear keeps the saved history visible for retry");
        fs::remove(file);
        fs::rename(previous, file);
        check(reopened.clearSince(0) == 1 && HistoryStore(historyDir).entries().empty(),
              "Retrying Clear History removes the preserved visits on disk");
    }
    {
        const auto folder = dir / "history-and-suggestions";
        const auto name = folder.string();
        const auto file = folder / "suggestion-usage.json";
        const auto backup = folder / "saved-usage.json";
        HistoryStore visits(name);
        SuggestionUsageStore usage(name);
        const std::string one = "https://library.example/first", two = "https://library.example/second";
        visits.recordVisit(one, "First");
        visits.recordVisit(two, "Second");
        usage.recordURLSelection("first", one, "First", false);
        usage.recordURLSelection("second", two, "Second", false);
        const auto original = visits.revision();
        fs::rename(file, backup);
        fs::create_directory(file);
        check(!visits.removeURLs({one}, &usage) && visits.entries().size() == 2 &&
              HistoryStore(name).entries().size() == 2 && visits.revision() == original &&
              !usage.learnedURLCandidates("first").empty(),
              "Deleting a row must preserve both stores when the suggestions file is blocked");
        check(visits.clearSince(0, &usage) < 0 && HistoryStore(name).entries().size() == 2 &&
              visits.revision() == original && !usage.learnedURLCandidates("second").empty(),
              "Clearing all visits cannot succeed with stale learned URLs");
        fs::remove(file);
        fs::rename(backup, file);
        check(visits.removeURLs({one}, &usage) && HistoryStore(name).entries().size() == 1 &&
              SuggestionUsageStore(name).learnedURLCandidates("first").empty() &&
              !SuggestionUsageStore(name).learnedURLCandidates("second").empty(),
              "A successful retry keeps the host's remaining learned page");
        check(visits.removeURLs({two}, &usage) && HistoryStore(name).entries().empty() &&
              SuggestionUsageStore(name).learnedBoost("second", two).totalScore == 0,
              "The last visit must also remove the learned domain score");
        usage.recordSearchSelection("sea", "Seattle", false);
        check(visits.clearSince(0, &usage) == 0 && SuggestionUsageStore(name).learnedSearchSuggestions("sea").empty(),
              "An empty history still clears learned search terms");
    }

    // AssetLoader.mergeImportedFavorites and mergeImportedReadingList.
    bookmarks.addBookmark("  Saved page  ", "https://www.saved.example/path/");
    bookmarks.addBookmark("Duplicate", "http://saved.example/path");
    bookmarks.addBookmark("  Read  ", "https://saved.example/path", "Reading List");
    bookmarks.addBookmark("  Latest  ", "https://another.example/", "Reading List");
    bookmarks.addBookmark("Duplicate", "https://www.saved.example:443/path#section", "Reading List");
    auto readingList = bookmarks.inFolder("Reading List");
    check(bookmarks.search("Saved page", "Favorites").size() == 1 &&
          bookmarks.search("Duplicate").empty() &&
          bookmarks.isBookmarked("https://saved.example:443/path") &&
          bookmarks.isInReadingList("https://www.saved.example/path/") &&
          readingList.size() >= 2 && readingList[0].title == "Latest" && readingList[1].title == "Read",
          "Independent favorites and reading list with normalized duplicate checks");
    check(BookmarksStore().inFolder("Reading List").front().title == "Latest" &&
          bookmarks.removeBookmark("http://www.saved.example/path/", "Reading List") &&
          bookmarks.isBookmarked("https://saved.example/path") &&
          !bookmarks.isInReadingList("https://saved.example/path"), "Reading list order persists and deletion stays scoped");
    check(history.search("other.example").front().title == "other.example", "History title fallback");

    // StartPageView favorites reorder, edit and delete target only the selected entry.
    std::ofstream(dir / "bookmarks-cpp.json") << R"([
        {"title":"Reading duplicate","url":"https://first.example/","folder":"Reading List"},
        {"title":"First","url":"https://first.example/","folder":"Favorites","color":"#123456","addedUnix":100},
        {"title":"Folder duplicate","url":"https://second.example/","folder":"Archive"},
        {"title":"Second","url":"https://second.example/","folder":"","color":"#654321","addedUnix":200},
        {"title":"Third","url":"https://third.example/","folder":"Favorites"}
    ])";
    BookmarksStore startPage;
    check(!startPage.moveFavorite(0, 2, "https://second.example/") &&
          !startPage.moveFavorite(0, 3, "https://first.example/") &&
          startPage.moveFavorite(0, 2, "https://first.example/"), "Favorite reorder guards and forward insertion");
    BookmarksStore reordered;
    check(reordered.all().size() == 5 && reordered.all()[0].title == "Reading duplicate" &&
          reordered.all()[1].title == "Second" && reordered.all()[2].title == "Folder duplicate" &&
          reordered.all()[3].title == "Third" && reordered.all()[4].title == "First" &&
          reordered.all()[4].colorHex == 0x123456 && reordered.all()[4].addedUnix == 100,
          "Favorite reorder persists metadata and leaves unrelated folders in place");
    check(reordered.moveFavorite(2, 0, "https://first.example/") &&
          !reordered.editFavorite(1, "https://first.example/", "Wrong", "") &&
          !reordered.editFavorite(1, "https://second.example/", "Duplicate", "http://www.first.example") &&
          reordered.editFavorite(1, "https://second.example/", "  Edited  ", "https://edited.example/"),
          "Favorite backward reorder, stale edit guard and duplicate rejection");
    BookmarksStore edited;
    check(edited.all()[2].url == "https://second.example/" && edited.all()[3].title == "Edited" &&
          edited.all()[3].url == "https://edited.example/" && edited.all()[3].folder.empty() &&
          edited.all()[3].colorHex == 0x654321 && edited.all()[3].addedUnix == 200 &&
          edited.editFavorite(1, "https://edited.example/", "Renamed", "") &&
          edited.editFavorite(1, "https://edited.example/", "", "https://second.example/"),
          "Favorite edit preserves folder and metadata and permits a matching URL in a different folder");
    check(!edited.deleteFavorite(0, "https://second.example/") &&
          edited.deleteFavorite(1, "https://second.example/") &&
          edited.deleteFavorite(0, "https://first.example/"), "Scoped deletion with stale index protection");
    BookmarksStore afterFavoriteDelete;
    check(afterFavoriteDelete.all().size() == 3 &&
          afterFavoriteDelete.all()[0].title == "Reading duplicate" &&
          afterFavoriteDelete.all()[1].title == "Folder duplicate" &&
          afterFavoriteDelete.all()[2].title == "Third", "Favorite deletion persists independently of other folders");
    afterFavoriteDelete.addBookmark("Study copy", "https://third.example/", "Archive");
    check(afterFavoriteDelete.moveFavorite(1, 0, "https://third.example/", "Archive") &&
          afterFavoriteDelete.editFavorite(0, "https://third.example/", "Renamed in Archive", "", "Archive") &&
          !afterFavoriteDelete.deleteFavorite(0, "https://first.example/", "Reading List"),
          "Profile favorites reorder and edit only within the chosen folder");
    const BookmarksStore savedFavorites;
    check(savedFavorites.inFolder("Archive").front().title == "Renamed in Archive" &&
          savedFavorites.inFolder("Favorites").front().title == "Third" &&
          savedFavorites.inFolder("Reading List").front().title == "Reading duplicate",
          "Changes to profile favorites survive restart without changing shared duplicate URLs");

    // A profile with a maximum visit count must not overflow on a repeat visit.
    std::ofstream(dir / "browsing-history.json")
        << R"([{"url":"https://limit.example/","title":"Limit","visitCount":9223372036854775807,"lastVisited":0}])";
    HistoryStore limitHistory;
    limitHistory.recordVisit("https://limit.example/", "Limit");
    check(limitHistory.entries().front().visitCount == std::numeric_limits<int>::max(), "History visit count saturates");

    {
        std::ofstream file(dir / "browsing-history.json");
        file << "[";
        for (int i = 0; i < 2500; ++i) {
            if (i > 0) file << ",";
            file << "{\"url\":\"https://site" << i << ".example/\",\"title\":\"Site\","
                 << "\"visitCount\":1,\"lastVisited\":" << 800000000 - i << "}";
        }
        file << "]";
    }
    HistoryStore cappedHistory;
    cappedHistory.recordVisit("https://fresh.example/", "Fresh");
    check(cappedHistory.entries().size() == 2500 &&
          cappedHistory.entries().front().url == "https://fresh.example/" &&
          cappedHistory.entries().back().url == "https://site2498.example/", "History visit cap drops oldest");

    TabGroupStore tabs;
    tabs.updateGroupTabs(0, {{"Start Page", "", false}, {"Example", "https://example.org/", true}}, 1);
    TabGroupStore restored;
    const auto& group = restored.groups().at(0);
    check(group.selectedIdx == 1 && group.tabs.size() == 2 && group.tabs[1].pinned, "Tab restoration");

    int earlier = restored.createGroup("Earlier");
    restored.setActiveIndex(restored.createGroup("Current"));
    restored.createGroup("Later");
    restored.removeGroup(earlier);
    TabGroupStore afterDelete;
    check(afterDelete.groups().at(afterDelete.activeIndex()).name == "Current",
          "Removing an earlier group keeps the same active group");
    const int replacement = afterDelete.createGroup("Replacement");
    check(afterDelete.groups()[replacement].id != afterDelete.groups()[replacement - 1].id,
          "Creating a group right after deletion preserves distinct IDs");
    {
        const auto path = dir / "tab-groups-cpp.json", backup = dir / "before-groups.json";
        const int active = afterDelete.activeIndex();
        const auto last = afterDelete.groups()[replacement].id;
        fs::rename(path, backup);
        fs::create_directory(path);
        check(!afterDelete.setActiveIndex(replacement) && afterDelete.activeIndex() == active &&
              !afterDelete.updateGroupTabs(0, {}, 0) && afterDelete.groups()[0].tabs.size() == 2 &&
              afterDelete.groups()[0].selectedIdx == 1, "Failed writes preserve the selected group and its tabs");
        check(afterDelete.createGroup("Unsaved") < 0 && !afterDelete.removeGroup(active) &&
              afterDelete.activeIndex() == active && afterDelete.indexForId(last) == replacement &&
              afterDelete.groups()[active].name == "Current", "Failed group edits do not change order or selection");
        fs::remove(path);
        fs::rename(backup, path);
        check(afterDelete.removeGroup(active) && afterDelete.activeIndex() == 0 &&
              TabGroupStore().indexForId(last) == replacement - 1, "Group deletion retries after storage recovers");
    }

    DownloadsStore downloads;
    downloads.recordDownload("file.pdf", "PDF Saved", "file.pdf", true);
    check(DownloadsStore().entries().size() == 1, "Download persistence");
    downloads.removeByPath("file.pdf");
    check(DownloadsStore().entries().empty(), "Download removal");

    PrivacyEngine report;
    report.load();
    check(report.sanitizeURL("http://127.0.0.1:8000/", true, true) == "http://127.0.0.1:8000/", "Local HTTP");
    check(report.sanitizeURL("http://example.org:80/?utm_source=x&utm_medium=y&v=1#top", true, true)
          == "https://example.org/?v=1#top", "BrowserCore URL cleanup");
    check(report.summary().trackersPrevented == 0 && report.summary().linksCleaned == 2 &&
          report.summary().httpsUpgrades == 1, "Security events excluded from tracker count");
    report.sanitizeURL("http://example.net/?utm_source=x", true, true, true, true);
    check(report.summary().httpsUpgrades == 1 && report.summary().linksCleaned == 2, "Private report isolation");
    report.recordEvent("trackerBlocked", "example.org", "doubleclick.net", "advertising");
    auto summary = report.summary();
    check(summary.trackersPrevented == 1 && summary.mostContactedTracker == "google.com", "Tracker entity");
    check(report.blockedCountForHost("example.org") == 1, "Site blocker count");
    report.recordEvent("cookieBlocked", "example.org", "doubleclick.net", "cookie", "", 3);
    report.recordEvent("trackerBlocked", "example.net", "google-analytics.com", "analytics");
    report.recordEvent("trackerBlocked", "example.net", "one.metrics.example", "analytics");
    report.recordEvent("bounceTrackerMitigated", "example.net", "two.metrics.example", "bounceTracking");
    report.recordEvent("fingerprintBlocked", "example.org", "", "fingerprinting", "", 2);
    report.recordEvent("httpsUpgraded", "secure.example", "", "httpsUpgrade");
    report.recordPageVisit("visited.example");
    report.recordPageVisit("visited.example");
    summary = report.summary();
    check(summary.trackersPrevented == 2 && summary.totalBlockedRequests == 9,
          "Distinct entities and blocked requests counted separately");
    check(summary.cookiesBlocked == 3 && summary.fingerprintsBlocked == 2 && summary.bounceTrackersMitigated == 1,
          "Protection counts by type");
    check(summary.websitesVisited == 4 && summary.websitesWithTrackers == 2 && summary.websitesPercent == 50,
          "Unique visits, security activity, and tracker contact percentage");
    check(summary.topTrackers.size() == 2 && summary.topTrackers[0].host == "google.com" &&
          summary.topTrackers[0].count == 2 && summary.topTrackers[0].secondaryCount == 5 &&
          summary.topTrackers[1].host == "metrics.example", "Tracker website and request counts");
    check(summary.filtered(false,"  ONE.metrics.Example  ") == std::vector<size_t>{0} &&
          summary.filtered(true,"example.org") == std::vector<size_t>{0} &&
          summary.filtered(true,"google-analytics") == std::vector<size_t>{0} &&
          summary.filtered(true,"cookie") == std::vector<size_t>{0} &&
          summary.filtered(false,"unmatched").empty(), "Report filters match website, owner, category and observed domains");
    check(summary.topWebsites.at(0).trackers.at(0).domains.size() == 2 &&
          summary.topWebsites.at(0).trackers.at(0).category == "Analytics" &&
          summary.topWebsites.at(1).cookies == 3 && summary.topWebsites.at(1).fingerprints == 2 &&
          summary.topWebsites.at(2).upgrades == 1 && summary.topTrackers.at(0).tracker.websites.size() == 2,
          "Per-website protection counts, category tie breaking and tracker details");
    check(summary.topWebsites.size() == 3 && summary.topWebsites[0].host == "example.net" &&
          summary.topWebsites[0].count == 2 && summary.topWebsites[0].secondaryCount == 3 &&
          summary.topWebsites[1].count == 1 && summary.topWebsites[1].secondaryCount == 6 &&
          summary.topWebsites[2].host == "secure.example" && summary.topWebsites[2].count == 0,
          "Site unique tracker counts exclude unnamed entities and include security-only activity");
    sqlite3* db = nullptr;
    if (sqlite3_open((dir / "privacy-report.sqlite").string().c_str(), &db) != SQLITE_OK) return 1;
    check(sqlite3_exec(db, "UPDATE privacy_events SET entity_domain = '' WHERE tracker_host = 'one.metrics.example'",
                       nullptr, nullptr, nullptr) == SQLITE_OK, "Legacy tracker fixture");
    report.refreshSummary();
    check(report.summary().trackersPrevented == 2, "Registrable domain fallback for legacy tracker events");
    check(sqlite3_exec(db, "UPDATE privacy_events SET timestamp = 0", nullptr, nullptr, nullptr) == SQLITE_OK, "Date fixture");
    sqlite3_close(db);
    report.refreshSummary();
    check(report.summary().trackersPrevented == 0 && report.summary().topTrackers.empty() &&
          report.blockedCountForHost("example.org") == 0, "30-day cutoff");

    report.recordEvent("trackerBlocked", "example.org", "doubleclick.net", "advertising");
    report.clearReport(HistoryStore::cutoffForRange(ClearHistoryRange::LastHour));
    check(report.summary().trackersPrevented == 0, "Clear recent privacy events");

    {
        // Open a populated report and clear it while another refresh is
        // reading it. Check the stored rows and the last published result.
        if (sqlite3_open((dir / "privacy-report.sqlite").string().c_str(), &db) != SQLITE_OK) return 1;
        check(sqlite3_exec(db,
            "WITH RECURSIVE sites(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM sites WHERE n<2400) "
            "INSERT INTO privacy_events(id,event_type,page_host,tracker_host,entity_domain,owner_name,category,detail,count,timestamp) "
            "SELECT 'test-'||n,'trackerBlocked','site'||n||'.example','tracker.example','tracker.example',"
            "'Tracker','other','',1,strftime('%s','now') FROM sites", nullptr, nullptr, nullptr) == SQLITE_OK,
            "Prepare concurrent privacy report refresh");
        sqlite3_close(db);
        report.refreshSummary();
        check(report.snapshot()->totalBlockedRequests == 2400, "Populated privacy report");
        std::thread reader([&] { report.refreshSummary(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        report.clearReport();
        reader.join();
        check(report.blockedCountForHost("site1.example") == 0 && report.snapshot()->totalBlockedRequests == 0,
              "A concurrent privacy report refresh must neither block the clear nor restore stale counts");
    }

    {
        // Verify non-web scheme rejection, visit deduplication, strict owner naming, and SXPrivacyEngine policy/session isolation.
        report.clearReport(0);
        const int baseVisits = report.summary().websitesVisited;
        report.recordPageVisit("safarium:start");
        report.recordPageVisit("about:blank");
        report.recordPageVisit("file:///tmp/index.html");
        report.recordPageVisit("chrome-extension://abcdef/popup.html");
        report.recordPageVisit("data:text/html,hello");
        report.recordPageVisit("javascript:void(0)");
        check(report.summary().websitesVisited == baseVisits, "Internal and non-web schemes never pollute page visits");

        report.recordEvent("trackerBlocked", "one.sub.customtracker.example", "two.sub.customtracker.example", "analytics");
        const auto customSummary = report.summary();
        check(!customSummary.topTrackers.empty() &&
              customSummary.topTrackers.front().host == "customtracker.example" &&
              customSummary.topTrackers.front().tracker.owner == "Customtracker",
              "Unmatched tracker owner derives capitalized registrable domain label");
        report.clearReport(0);

        auto& core = sx::privacy::SXPrivacyEngine::Shared();
        sx::privacy::PolicySnapshot pol;
        pol.content_blockers_disabled_hosts.insert("WWW.Paused.Example.");
        pol.microphone_allowed_hosts.insert("https://www.Meet.Example:443/room");
        auto snap = core.UpdatePolicy(std::move(pol));
        check(snap && !snap->IsSiteProtectionEnabled("paused.example") &&
              snap->IsSiteProtectionEnabled("active.example") &&
              snap->content_blockers_disabled_hosts.count("paused.example") == 1,
              "Pure-C++ UpdatePolicy normalizes per-site host sets");
        check(report.sanitizeURL("http://paused.example/?utm_source=ad&ok=1", true, true, false, false) ==
              "http://paused.example/?utm_source=ad&ok=1",
              "Paused site protections skip HTTPS upgrade and param stripping");

        const auto normalSaltBefore = core.NormalSessionSalt();
        const auto incogSaltBefore = core.IncognitoSessionSalt();
        core.AllowInsecureHTTPForHost("normal-http.example", false);
        core.AllowInsecureHTTPForHost("private-http.example", true);
        check(core.IsHostAllowedInsecureHTTP("normal-http.example", false) &&
              !core.IsHostAllowedInsecureHTTP("normal-http.example", true) &&
              core.IsHostAllowedInsecureHTTP("private-http.example", true) &&
              !core.IsHostAllowedInsecureHTTP("private-http.example", false),
              "Normal and private HTTP exceptions are strictly isolated");
        core.ResetIncognitoState();
        check(core.NormalSessionSalt() == normalSaltBefore &&
              core.IncognitoSessionSalt() != incogSaltBefore &&
              core.IsHostAllowedInsecureHTTP("normal-http.example", false) &&
              !core.IsHostAllowedInsecureHTTP("private-http.example", true),
              "ResetIncognitoState rotates incognito salt and wipes private HTTP state without touching normal session");
        core.ResetNormalHTTPState();
        check(!core.IsHostAllowedInsecureHTTP("normal-http.example", false),
              "ResetNormalHTTPState clears normal HTTP exceptions");
        core.UpdatePolicy(sx::privacy::PolicySnapshot{});
    }

    {
        BookmarksStore entries;
        const auto url = "https://imports.example/path?a=1&b=2";
        const auto count = entries.inFolder("Favorites").size();
        check(entries.mergeImported({{"A & <B>",url,"Bookmarks"},{"Second",url,"Favorites"},
            {"Read","https://imports.example/read","Reading List"}}),"Merge imported bookmarks");
        check(BookmarksStore().inFolder("Favorites").size()==count+1 &&
            BookmarksStore().isInReadingList("https://imports.example/read"),"Deduplicate and preserve reading list");
        const auto html = entries.netscapeHTML();
        check(html.find("A &amp; &lt;B&gt;")!=std::string::npos &&
            html.find("path?a=1&amp;b=2")!=std::string::npos && html.find("imports.example/read")==std::string::npos,
            "Netscape export escaping and favorites scope");
        std::ofstream(dir/"roundtrip.html") << html;
        auto parsed = readImportedBookmarks(dir/"roundtrip.html");
        check(std::any_of(parsed.begin(),parsed.end(),[&](const auto& r){return r.url==url && r.title=="A & <B>";}),
            "Bookmark export import round trip");
        check(entries.mergeImported({{"Site","https://service.example/","Bookmarks"},
                                     {"Site","https://service.example:8443/","Bookmarks"},
                                     {"Site","https://service.example:9443/","Bookmarks"},
                                     {"Site","https://service.example:443/","Bookmarks"}}) &&
              BookmarksStore().search("service.example", "Favorites").size() == 3,
              "Import keeps homepages on different ports while merging the default port");
    }
    {
        const auto path = dir / "installed-extension";
        fs::create_directory(path);
        fs::create_directories(path / "_locales/fr");
        fs::create_directories(path / "_locales/en");
        std::ofstream(path / "_locales/fr/messages.json") << R"({"commandOpenPopup":{"message":"Ouvrir"}})";
        std::ofstream(path / "_locales/en/messages.json") << R"({"commandOpenPopup":{"message":"Open"},
            "commandAutofillLoginDesc":{"message":"Autofill login"}})";
        std::ofstream(path / "manifest.json") << R"({"manifest_version":3,"name":"Fixture","version":"1.0",
            "default_locale":"fr","commands":{
              "_execute_action":{"description":"__MSG_COMMANDOPENPOPUP__","suggested_key":{"default":"Ctrl+Y"}},
              "autofill":{"description":"__MSG_commandAutofillLoginDesc__","suggested_key":{"default":"Ctrl+L"}},
              "generate-password":{"description":"__MSG_missing__","suggested_key":{"default":"Ctrl+9"}},
              "unassigned":{"description":"No binding"}
            }})";
        ExtensionRegistryStore registry;
        const std::string id(32, 'a');
        check(registry.registerInstalled(id, path.string(), std::string(32, 'b')) && registry.extensions().size() == 1 &&
              registry.extensions().front().name == "Fixture", "Register installed extension and load manifest metadata");
        const auto& shortcuts = registry.extensions().front().shortcuts;
        check(shortcuts.size() == 4 && shortcuts[0].label == "Ouvrir" && shortcuts[1].label == "Autofill login" &&
              shortcuts[2].label == "Generate password" && shortcuts[2].key == "Ctrl+9" &&
              shortcuts[3].label == "No binding" && shortcuts[3].key.empty(),
              "Shortcut labels resolve the manifest locale, English fallback and readable command names");
        check(registry.setEnabled(id, false) && registry.setAllowInPrivate(id, true), "Persist extension preferences");
        ExtensionRegistryStore reloaded;
        check(reloaded.extensions().size() == 1 && !reloaded.extensions().front().enabled &&
              reloaded.extensions().front().allowInPrivate && reloaded.extensions().front().storeID == std::string(32, 'b'),
              "Reload extension registry state and store identity");
        check(reloaded.removeInstalled(id) && ExtensionRegistryStore().extensions().empty(), "Remove registered extension after runtime removal");
    }
    {
        TabGroupStore groups;
        std::vector<std::string> bigBack;
        for (int i = 0; i < 60; ++i) bigBack.push_back("https://history.example/back-" + std::to_string(i));
        bigBack.push_back("about:blank");
        std::vector<std::string> fwd = {"https://history.example/fwd-far", "safarium://start", "https://history.example/fwd-near"};
        TabGroupTab t0{"Current", "https://history.example/current", true, bigBack, fwd};
        TabGroupTab t1{"Plain", "https://history.example/plain", false, {}, {}};
        t0.previews.forward = {HistoryPreviewKeys::newKey(), {}, HistoryPreviewKeys::newKey()};
        t0.previews.back = {HistoryPreviewKeys::newKey()};
        groups.updateGroupTabs(0, {t0, t1}, 0);

        TabGroupStore reloaded;
        const auto& savedTabs = reloaded.groups().front().tabs;
        check(savedTabs.size() == 2 &&
              savedTabs[0].backUrls.size() == 50 &&
              savedTabs[0].backUrls.front() == "https://history.example/back-10" &&
              savedTabs[0].backUrls.back() == "https://history.example/back-59" &&
              savedTabs[0].forwardUrls == fwd &&
              savedTabs[1].backUrls.empty() &&
              savedTabs[1].forwardUrls.empty(),
              "TabGroupStore round-trips backURLs/forwardURLs, filters about:blank, and caps to 50 entries");
        check(savedTabs.size() == 2 && savedTabs[0].previews.forward == t0.previews.forward &&
              savedTabs[0].previews.back.empty() && savedTabs[1].previews.forward.empty(),
              "Saved visit previews preserve stack order and reject misaligned keys");

        std::ofstream(BrowserSettingsStore::appSupportDir() + "/tab-groups-cpp.json")
            << R"({"activeIndex":0,"groups":[{"id":"default","name":"Default","selectedIdx":0,"tabs":[{"title":"Legacy","url":"https://legacy.example/","pinned":false}]}]})";
        TabGroupStore legacy;
        check(legacy.groups().front().tabs.size() == 1 &&
              legacy.groups().front().tabs[0].backUrls.empty() &&
              legacy.groups().front().tabs[0].forwardUrls.empty(),
              "TabGroupStore loads legacy JSON without backURLs/forwardURLs");
        std::ofstream(dir / "tab-groups-cpp.json")
            << R"({"activeIndex":2,"groups":[{"id":"default"},{"id":"same","name":"A"},{"id":"same","name":"B"}]})";
        TabGroupStore duplicate;
        check(duplicate.groups().size() == 3 && duplicate.groups()[1].id != duplicate.groups()[2].id &&
              duplicate.groups()[duplicate.activeIndex()].name == "B" && duplicate.save() &&
              TabGroupStore().groups().at(2).id == duplicate.groups()[2].id,
              "Legacy duplicate group IDs are separated without changing selection");
    }
    {
        // Bookmark description HTML meta discovery + entity decoding + store persistence.
        const std::string htmlPrimary =
            "<html><head><meta name=\"description\" content=\"  Crafted &amp; tested &#x2014; "
            "it&#39;s   fast &nbsp; for\n\tFran&#231;ais readers. \">"
            "<meta property=\"og:description\" content=\"Fallback OG\"></head></html>";
        check(discoverPageDescription(htmlPrimary) == "Crafted & tested \xE2\x80\x94 it's fast for Fran\xC3\xA7" "ais readers.",
              "discoverPageDescription extracts meta description, decodes named/numeric UTF-8 entities, and normalizes whitespace");
        const std::string htmlOG =
            "<html><head><meta property=\"og:description\" content=\"Open Graph summary\"></head></html>";
        check(discoverPageDescription(htmlOG) == "Open Graph summary",
              "discoverPageDescription falls back to og:description");
        const std::string htmlTw =
            "<html><head><meta name=\"twitter:description\" content=\"Twitter card summary\"></head></html>";
        check(discoverPageDescription(htmlTw) == "Twitter card summary",
              "discoverPageDescription falls back to twitter:description");
        auto description = [](const std::string& value) {
            return discoverPageDescription("<meta name='description' content='" + value + "'>");
        };
        const auto full = std::string(276, 'x') + "🌍";
        check(description("Café  ") == "Café" && description("&#x1F30D;") == "🌍" &&
              description(full + "more") == full && description(std::string(278, 'x') + " 🌍") == std::string(278, 'x'),
              "Descriptions keep complete final characters and omit partial ones at the byte limit");

        BookmarksStore bm;
        const std::string descUrl = "https://descriptions.example/article/1";
        bm.addBookmark("Article 1", descUrl, "Favorites", "Initial summary text.");
        check(bm.updateDescription(descUrl, "Updated real page description."),
              "BookmarksStore::updateDescription updates matching bookmark");
        BookmarksStore bmReloaded;
        auto it = std::find_if(bmReloaded.all().begin(), bmReloaded.all().end(),
                               [&](const BookmarkRecord& r) { return r.url == descUrl; });
        check(it != bmReloaded.all().end() && it->description == "Updated real page description.",
              "BookmarksStore persists and reloads bookmark descriptions");

        const std::string backfillUrl = "https://descriptions.example/article/2";
        bmReloaded.addBookmark("Article 2", backfillUrl, "Favorites");
        BookmarkRecord imported;
        imported.title = "Article 2";
        imported.url = backfillUrl;
        imported.folder = "Favorites";
        imported.description = "Imported preview text.";
        check(bmReloaded.mergeImported({imported}), "mergeImported accepts backfill description");
        BookmarksStore bmAfterImport;
        auto it2 = std::find_if(bmAfterImport.all().begin(), bmAfterImport.all().end(),
                                [&](const BookmarkRecord& r) { return r.url == backfillUrl; });
        check(it2 != bmAfterImport.all().end() && it2->description == "Imported preview text.",
              "mergeImported backfills missing description on existing bookmark");
    }
    // Native Safari 27 Profiles store & per-profile isolated storage tests
    {
        ProfileStore ps(dir.string());
        check(!ps.isEnabled() && ps.profiles().empty(), "Profiles start disabled before onboarding");
        const std::string personalId = ps.startUsingProfiles();
        check(ps.isEnabled() && personalId == ProfileStore::kPersonalId && ps.profiles().size() == 1 &&
              ps.dataDirectoryFor(personalId) == dir.string(),
              "startUsingProfiles creates Personal mapped to base directory");
        const std::string workId = ps.createProfile("Work", "sf:briefcase.fill", 0xAF52DE, "Work Favorites");
        check(!workId.empty() && workId != personalId && ps.profiles().size() == 2 &&
              ps.dataDirectoryFor(workId) != dir.string(),
              "Secondary profile gets isolated storage directory");
        check(ps.setExtensionEnabled(workId, "ext.test", false) &&
              !ps.isExtensionEnabled(workId, "ext.test") &&
              ps.isExtensionEnabled(personalId, "ext.test"),
              "Extensions can be toggled independently per profile");

        // Isolated per-profile HistoryStore & TabGroupStore
        {
            HistoryStore personalHist(ps.dataDirectoryFor(personalId));
            HistoryStore workHist(ps.dataDirectoryFor(workId));
            personalHist.recordVisit("https://personal.example/", "Personal Site");
            workHist.recordVisit("https://work.example/", "Work Portal");
            personalHist.save();
            workHist.save();
        }
        {
            HistoryStore workHistReloaded(ps.dataDirectoryFor(workId));
            check(workHistReloaded.entries().size() == 1 &&
                  workHistReloaded.entries().front().url == "https://work.example/",
                  "Secondary profile history stays isolated from Personal");
        }
        // Persistence round-trip + deletion
        ProfileStore psReloaded(dir.string());
        check(psReloaded.isEnabled() && psReloaded.profiles().size() == 2 &&
              psReloaded.find(workId) && psReloaded.find(workId)->favoritesFolder == "Work Favorites" &&
              !psReloaded.isExtensionEnabled(workId, "ext.test"),
              "ProfileStore persists profiles, favorites folder, and extension state");
        check(!psReloaded.deleteProfile(personalId), "Personal profile cannot be deleted");
        check(psReloaded.deleteProfile(workId) && psReloaded.profiles().size() == 1 &&
              !fs::exists(psReloaded.dataDirectoryFor(workId)),
              "Deleting secondary profile removes its isolated directory");
        ProfileStore stopped(dir.string());
        check(!stopped.isEnabled() && stopped.find(personalId), "Stopping profiles retains Personal settings");
    }
    {
        const auto root = dir / "retired-profiles";
        ProfileStore profiles(root.string());
        const auto original = profiles.createProfile("Work");
        const auto cache = root / "ProfileCPP" / ProfileStore::cacheName(original);
        fs::create_directories(cache);
        std::ofstream(cache / "old") << "old";
        check(profiles.deleteProfile(original), "Retire a profile with a live storage partition");
        const auto replacement = profiles.createProfile("Work");
        check(!replacement.empty() && replacement != original, "Do not reuse a retired storage partition");
        const auto freshCache = cache.parent_path() / ProfileStore::cacheName(replacement);
        fs::create_directories(freshCache);
        std::ofstream(freshCache / "keep") << "keep";
        ProfileStore restarted(root.string());
        check(restarted.finishPendingDeletions() && !fs::exists(cache) && fs::exists(freshCache / "keep") &&
              restarted.find(replacement), "Resume interrupted removal without touching a replacement profile");
        fs::create_directories(cache);
        check(ProfileStore(root.string()).finishPendingDeletions() && fs::exists(cache),
              "A completed deletion must never run again");
    }
    {
        // Both immediate and deferred cleanup must stay within the original
        // profile tree if a directory was redirected between launches.
        const auto root = dir / "moved-profiles";
        ProfileStore profiles(root.string());
        const auto id = profiles.createProfile("Work");
        const auto data = root / "other-profiles" / id;
        const auto cache = root / "other-cache" / ProfileStore::cacheName(id);
        fs::create_directories(data);
        fs::create_directories(cache);
        std::ofstream(data / "visits") << "keep";
        std::ofstream(cache / "state") << "keep";
        fs::rename(root / "Profiles", root / "original");
        std::error_code ec;
        fs::create_directory_symlink(data.parent_path(), root / "Profiles", ec);
        if (!ec) {
            fs::create_directory_symlink(cache.parent_path(), root / "ProfileCPP");
            check(profiles.deleteProfile(id) && fs::exists(data / "visits"),
                  "Immediate removal preserves redirected browser data");
            ProfileStore restarted(root.string());
            check(!restarted.finishPendingDeletions() && fs::exists(cache / "state") && fs::exists(data / "visits"),
                  "Deferred removal preserves redirected site and browser data");
            fs::remove(root / "ProfileCPP");
            fs::remove(root / "Profiles");
            fs::rename(root / "original", root / "Profiles");
            check(restarted.finishPendingDeletions() && !fs::exists(root / "Profiles" / id) &&
                  fs::exists(cache / "state") && fs::exists(data / "visits"),
                  "Cleanup resumes after the original directory is restored");
        }
    }
    {
        const auto root = (dir / "long-profiles").string();
        ProfileStore profiles(root);
        const std::string prefix(40, 'a');
        const auto north = profiles.createProfile(prefix + " North");
        const auto south = profiles.createProfile(prefix + " South");
        const auto boundary = profiles.createProfile(std::string(39, 'b') + " Notes");
        HistoryStore(profiles.dataDirectoryFor(north)).recordVisit("https://north.example/", "North");
        check(profiles.dataDirectoryFor(north) != profiles.dataDirectoryFor(south) &&
              HistoryStore(profiles.dataDirectoryFor(south)).entries().empty(), "Long profile names keep separate history");
        ProfileStore reopened(root);
        check(reopened.find(north) && reopened.find(south) && reopened.find(boundary) &&
              reopened.profiles().size() == 4, "Long profile IDs and separator boundaries survive restart");
        check(reopened.deleteProfile(south) && HistoryStore(reopened.dataDirectoryFor(north)).entries().size() == 1,
              "Removing one long profile preserves its neighbor");
        const auto name = std::string(47, 'c');
        const auto id = reopened.createProfile(name + "🌍");
        const auto* created = reopened.find(id);
        auto edited = created ? *created : BrowserProfileConfig{};
        check(edited.name == name, "Profile creation never saves a partial UTF-8 character");
        edited.name = std::string(46, 'd') + "é!";
        check(reopened.updateProfile(edited) && reopened.find(id)->name == std::string(46, 'd') + "é",
              "Profile editing preserves a complete character ending exactly at the byte limit");
        edited.name = name + "é";
        check(reopened.updateProfile(edited) && reopened.find(id)->name == name,
              "Profile editing never saves a partial UTF-8 character");
    }
    {
        // A directory at the output path forces the final rename to fail on
        // every platform, including when tests run with elevated permissions.
        const auto root = dir / "blocked-profiles";
        const auto path = root / "profiles.json";
        fs::create_directories(path);
        ProfileStore profiles(root.string());
        check(profiles.startUsingProfiles().empty() && !profiles.isEnabled() && profiles.profiles().empty(),
              "Failed profile setup stays disabled");
        fs::remove(path);
        const auto work = profiles.createProfile("Work");
        const auto data = fs::path(profiles.dataDirectoryFor(work)) / "saved";
        std::ofstream(data) << "keep";
        const auto revision = profiles.revision();
        fs::rename(path, root / "previous");
        fs::create_directory(path);
        const auto* created = profiles.find(work);
        auto edited = created ? *created : BrowserProfileConfig{};
        edited.name = "Changed";
        check(!profiles.updateProfile(edited) && profiles.find(work)->name == "Work",
              "Failed profile edit keeps the original name");
        check(!profiles.setExtensionEnabled(work, "fixture", false) && profiles.isExtensionEnabled(work, "fixture"),
              "Failed profile extension edit keeps the original state");
        check(profiles.createProfile("Extra").empty() && profiles.profiles().size() == 2 &&
              !fs::exists(profiles.dataDirectoryFor("extra")), "Failed creation leaves no phantom profile");
        check(!profiles.disableProfiles() && profiles.isEnabled(), "Failed disable preserves active profiles");
        check(!profiles.deleteProfile(work) && profiles.find(work) && fs::exists(data) && profiles.revision() == revision,
              "A failed profile deletion preserves metadata, files and revision");
        fs::remove(path);
        fs::rename(root / "previous", path);
        const bool updated = profiles.updateProfile(edited);
        ProfileStore reopened(root.string());
        check(updated && reopened.find(work) && reopened.find(work)->name == "Changed" &&
              profiles.deleteProfile(work) && !fs::exists(data), "Profile changes recover once saving works");
    }
#ifndef _WIN32
    {
        // Force a short write without filling the volume or using a real profile.
        const auto root = (dir / "short-write").string();
        HistoryStore original(root);
        original.recordVisit("https://kept.example/", "Kept");
        const auto file = fs::path(root) / "browsing-history.json";
        const auto ownerOnly = fs::perms::owner_read | fs::perms::owner_write;
        fs::permissions(file, ownerOnly);
        check(original.save() && fs::status(file).permissions() == ownerOnly,
              "Saving a private history file preserves its permissions");
        struct rlimit previous{};
        if (getrlimit(RLIMIT_FSIZE, &previous) == 0 && previous.rlim_cur > 20) {
            auto limit = previous;
            limit.rlim_cur = 20;
            auto handler = std::signal(SIGXFSZ, SIG_IGN);
            const bool limited = setrlimit(RLIMIT_FSIZE, &limit) == 0;
            const bool saved = limited && original.mergeImported({{"https://later.example/", "Later", 1, 1700000001}});
            const bool restored = setrlimit(RLIMIT_FSIZE, &previous) == 0;
            std::signal(SIGXFSZ, handler);
            HistoryStore reopened(root);
            check(limited && restored && !saved && original.entries().size() == 1 &&
                  reopened.entries().size() == 1 && reopened.entries().front().title == "Kept" &&
                  std::distance(fs::directory_iterator(root), fs::directory_iterator{}) == 1,
                  "A failed history import leaves the old store intact and no partial file");
        }
    }
#endif
    {
        // Linux streams can open a directory and fail on the first read.
        for (const auto* name : {"NotifyMe.json", "tab-groups-cpp.json", "downloads-cpp.json"}) {
            const auto path = dir / name;
            if (fs::exists(path)) fs::rename(path, path.string() + ".saved");
            fs::create_directory(path);
        }
        NotifyMeStore notices;
        TabGroupStore groups;
        DownloadsStore downloads;
        check(!notices.load() && !notices.save() && !groups.load() && !downloads.load() &&
              groups.groups().size() == 1 && downloads.entries().empty(),
              "Unreadable stores report errors and leave usable defaults");
    }
    fs::remove_all(dir);
    std::cout << "Store tests: " << failed << " failures\n";
    return failed ? 1 : 0;
}
