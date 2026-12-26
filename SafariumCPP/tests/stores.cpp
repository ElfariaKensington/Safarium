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
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <algorithm>
#include <random>
#include <limits>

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
    runBookmarkImportTests();
    runExtensionCompatibilityTests();
    runNotifyStoreTests();
    int failed = 0;
    auto check = [&](bool ok, const char* label) {
        if (!ok) { std::cerr << label << '\n'; ++failed; }
    };

    testTouchArtwork(check);
    {
        namespace site = safarium::site_storage;
        check(site::domain("..NEWS.Example.COM") == "news.example.com" &&
              site::matches("news.example.com","example.com") && !site::matches("notexample.com","example.com") &&
              !site::matches("example.com","news.example.com"), "Site data removal respects domain boundaries");
        const auto root=dir/"ProfileCPP";
        for (auto sub : {"Default/Local Storage","Default/Cache","IndexedDB","Cache","Default/Bookmarks"})
            fs::create_directories(root/sub);
        check(site::resume(root) && fs::exists(root/"Default/Local Storage"),"Launch leaves data alone without marker");
        check(site::schedule(root) && fs::exists(root/site::marker) && !fs::exists(root/"Default/Cache") &&
              !fs::exists(root/"Cache") && fs::exists(root/"IndexedDB"),"Clear caches now, defer open site databases");
        check(site::resume(root) && !fs::exists(root/site::marker) && !fs::exists(root/"IndexedDB") &&
              !fs::exists(root/"Default/Local Storage") && fs::exists(root/"Default/Bookmarks") &&
              site::resume(root),"Next launch finishes only requested site data removal exactly once");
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
    std::ofstream(dir / "settings-cpp.json") << R"({"searchEngine":6})";
    BrowserSettingsStore settings;
    check(settings.data().searchEngine == Engine::Brave, "Preserve provider in pre-migration profiles");
    settings.data().searchEngine = Engine::Kagi;
    settings.data().privateSearchEngine = Engine::Yahoo;
    check(settings.data().effectiveSearchEngine(true) == Engine::Kagi, "Shared search default");
    settings.data().samePrivateSearch = false;
    check(!settings.data().showFavoritesBar, "Favorites Bar is hidden in profiles without a preference");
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
        settings.data().privateExtensionToolbar.zones["fixture"] = "rightOfAddressBar";
        settings.save();
        BrowserSettingsStore layouts;
        check(layouts.data().extensionToolbar.zones["fixture"] == "inSidebarGroup" &&
              layouts.data().privateExtensionToolbar.zones["fixture"] == "rightOfAddressBar",
              "Private and regular extension placements persist separately");
        auto restored = BrowserSettingsStore().data();
        check(restored.minFontSize==4 && restored.privacyProtectionLevel==1 && restored.globalPrivacyControl,
            "Advanced settings and protection level persist");
    }
    settings.data().tabLayout = "vertical";
    settings.data().cmdNumberSwitch = false;
    settings.data().autoCloseTabs = 2;
    settings.data().openPagesInTabs = 2;
    settings.data().showFavoritesBar = true;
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
    check(reopened.data().showFullWebsiteAddress, "Full address preference persists");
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
    reopenedUsage.removeURLs({"https://learned.example/notes?id=42"});
    check(SuggestionUsageStore().learnedURLCandidates("ln").empty(), "Removing history destination removes learned prefix candidates");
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

        std::ofstream(BrowserSettingsStore::appSupportDir() + "/tab-groups-cpp.json")
            << R"({"activeIndex":0,"groups":[{"id":"default","name":"Default","selectedIdx":0,"tabs":[{"title":"Legacy","url":"https://legacy.example/","pinned":false}]}]})";
        TabGroupStore legacy;
        check(legacy.groups().front().tabs.size() == 1 &&
              legacy.groups().front().tabs[0].backUrls.empty() &&
              legacy.groups().front().tabs[0].forwardUrls.empty(),
              "TabGroupStore loads legacy JSON without backURLs/forwardURLs");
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
    }
    fs::remove_all(dir);
    std::cout << "Store tests: " << failed << " failures\n";
    return failed ? 1 : 0;
}
