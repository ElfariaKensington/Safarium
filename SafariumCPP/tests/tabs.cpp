#include "site_permission.hpp"
#include "trackpad_replay_cases.hpp"
#include "toolbar_rows_cases.hpp"
#include "default_toolbar_reflection.hpp"
#include "video_overlay_cases.hpp"
#include "swipe_navigation_cases.hpp"
#include "page_pinch_cases.hpp"
#include "pull_refresh_cases.hpp"
#include "elastic_scroll_cases.hpp"
#include "bookmark_sidebar.hpp"
#include "distraction_dust_cases.hpp"
#include "website_data_cases.hpp"
#include "browser_toolbar.hpp"
#include "toolbar_menu_style.hpp"
#include "tab_thumbnail_cache.hpp"
#include "separate_strip.hpp"
#include "vertical_rail.hpp"
#include "safarium_metrics.hpp"
#include "settings_ui_state.hpp"
#include "tab_drop_window.hpp"
#include <cmath>
#include <iostream>

int main() {
    runPagePinchTests();
    runPullRefreshTests();
    runElasticScrollTests();
    runDistractionDustTests();
    runTrackpadReplayTests();
    runToolbarRowsTests();
    runVideoOverlayTests();
    runWebsiteDataTests();
    runSwipeNavigationTests();
    using namespace lg;
    BrowserToolbar bar;
    bar.canGoBack = false;
    int failures = 0;
    auto check = [&](bool good, const char* what) {
        if (!good) { ++failures; std::cerr << what << '\n'; }
    };
    {
        Switch toggle;
        toggle.frame = {0,0,46,22};
        toggle.animated = true;
        auto click = InputEvent::signal(InputEvent::MouseDown);
        click.x = 10;
        click.y = 10;
        toggle.input(click);
        click.type = InputEvent::MouseUp;
        toggle.input(click);
        DrawList frame;
        for (int i = 0; i < 6; ++i) toggle.tick(1.f/60);
        toggle.draw({},frame);
        check(toggle.value() && !frame.glassOverlay.empty(), "Quick switch click lifts the glass lens");
        for (int i = 0; i < 120; ++i) toggle.tick(1.f/60);
        frame.clear();
        toggle.draw({},frame);
        check(frame.glassOverlay.empty(), "Switch returns to its solid thumb");
    }
    {
        using namespace safarium;
        BookmarkShelf topics, recent;
        std::vector<BookmarkEntry> links{
            {"Default", "apple.com", "https://apple.com/", 40, true},
            {"First", "one.example", "https://one.example/", 10},
            {"Second", "two.example", "https://two.example/", 30},
            {"Third", "one.example", "https://one.example/page", 20}
        };
        indexBookmarkShelves(links, topics, recent);
        check(recent.entries == std::vector<int>{2, 3, 1}, "Recent bookmarks respect save time");
        check(topics.entries == std::vector<int>{0, 2, 3}, "Topics group by domain");
        recent.layout({12, 100, 218, 98}, 90, 8);
        check(recent.hit({214, 150}) == 1 && recent.hit({232, 150}) == -1 &&
              recent.hit({106, 150}) == -1, "Only visible card pixels accept clicks");
        recent.offset = 500;
        recent.layout({12, 100, 218, 98}, 90, 8);
        check(recent.offset == 68 && recent.hit({12, 105}) == 2 &&
              recent.hit({60, 105}) == 3, "Horizontal scrolling keeps card targets aligned");
        indexBookmarkShelves({}, topics, recent);
        check(topics.entries.empty() && recent.hit({60, 105}) == -1,
              "Rebuilding bookmarks clears stale links");
    }
    {
        safarium::SitePermissionDialog sheet;
        Renderer renderer;
        int replies = 0;
        bool allowed = false;
        auto reply = [&](bool grant) { ++replies; allowed = grant; };
        for (bool narrow : {false, true}) {
            ElementContext ctx{};
            ctx.vpW = narrow ? 214 : 900;
            ctx.vpH = narrow ? 220 : 640;
            ctx.windowActive = true;
            DrawList frame;
            std::string host = (narrow ? std::string(60, 'a') : "site") + std::string(".example.com");
            sheet.present({}, "Allow “" + host + "” to use your microphone?", "", reply);
            sheet.draw(ctx, frame, renderer);
            Vec2 yes{}, no{};
            std::string displayed;
            for (const auto& text : frame.texts) {
                if (text.text == "Allow") yes = {text.x,text.y};
                else if (text.text == "Don’t Allow") no = {text.x,text.y};
                else displayed += text.text;
            }
            check(displayed.find(host) != std::string::npos, "Permission prompt preserves the full hostname");
            check(yes.y > 0 && yes.y < ctx.vpH && no.y > 0 && (narrow ? yes.y > no.y : yes.x > no.x),
                  "Permission buttons fit the viewport and follow the sheet layout");
            auto event = InputEvent::signal(InputEvent::MouseDown);
            auto target = narrow ? no : yes;
            event.x = target.x; event.y = target.y;
            sheet.input(event);
            event.type = InputEvent::MouseUp;
            sheet.input(event);
            sheet.input(event);
            check(!sheet.isRendered() && allowed == !narrow && replies == (narrow ? 2 : 1),
                  "Each permission click resolves exactly once");
        }
        sheet.present({}, "Allow access?", "", reply);
        auto escape = InputEvent::signal(InputEvent::KeyDown);
        escape.keyCode = KeyCode::Escape;
        sheet.input(escape);
        check(!allowed && replies == 3 && !sheet.isRendered(), "Escape denies a site permission");
        sheet.present({}, "Allow access?", "", reply);
        sheet.dismiss();
        sheet.input(escape);
        check(replies == 3, "A dismissed site permission cannot reply to a stale request");
    }
    {
        using safarium::DefaultToolbarReflection;
        // Swap the two halves without changing the strip's average color.
        auto split = [](bool reverse) {
            std::vector<uint8_t> pixels(32 * 16 * 4, 255);
            for (int i = 0; i < 32 * 16; ++i) {
                const bool blue = (i % 32 < 16) == reverse;
                pixels[4*i + (blue ? 0 : 2)] = 0;
                pixels[4*i + 1] = 0;
            }
            return Image::fromPixels(32, 16, pixels);
        };
        const Image initial = split(false), swapped = split(true);
        auto transition = [&](int hz) {
            DefaultToolbarReflection reflection;
            DrawList frame;
            Vec4 top, fill;
            auto draw = [&](int tick, bool dark) {
                frame.clear();
                top = Vec4::hex(dark ? 0 : 0xffffff);
                fill = DefaultToolbarReflection::tint(top, dark);
                reflection.update(float(tick) / hz, top, fill, dark ? swapped : initial,
                                  {0, 0, 16, 8}, frame);
            };
            draw(0, false);
            check(frame.images.empty() && top.x == 1, "Default starts at the page color");
            reflection.stripChanged();
            draw(1, true);
            check(top.x > .8f && top.x < 1 && fill.w > .66f && fill.w < .82f,
                  "Default eases brightness and opacity together");
            check(frame.images.size() == 1, "Default eases local reflection changes");
            if (!frame.images.empty()) {
                const auto px = frame.images.front().image.pixels();
                check(px[0] > px[2] && px[2] > 0 && px[4] < px[6] && swapped.pixels()[0] == 0,
                      "Default preserves local colors and leaves the page strip untouched");
            }
            for (int i = 2; i <= hz/10; ++i) draw(i, true);
            const float after100ms = top.x;
            reflection.stripChanged();
            draw(hz/10 + 1, false);
            check(std::abs(top.x - after100ms) < .2f, "Scroll reversal stays continuous");
            for (int i = hz/10 + 2; i <= hz/2; ++i) draw(i, false);
            check(frame.images.empty() && top.x > .999f, "Default returns to the original strip at rest");
            reflection.reset();
            draw(hz/2 + 1, true);
            check(frame.images.empty() && !top.x && fill.w == .82f,
                  "Returning from Glass starts fresh with the current colors");
            return after100ms;
        };
        const float at60 = transition(60), at120 = transition(120);
        check(at60 > .1f && at60 < .3f && std::abs(at60 - at120) < .0001f,
              "Default reflection timing is independent of display refresh rate");
    }
    {
        ElementContext context{};
        context.showButtonFocusRings = false;
        DrawList frame;
        GlassButton button;
        button.frame = {20, 20, 120, 28};
        bool activated = false;
        button.config.onClick = [&] { activated = true; };
        button.focus();
        button.draw(context, frame);
        check(frame.glassMain.size() == 1 && frame.glassMain.front().focusAmount == 0 &&
              frame.uiMainRects.empty(), "Focused glass buttons omit both focus rings");

        PopUpButton dropdown;
        dropdown.frame = {20, 60, 160, 24};
        dropdown.addItem("First", 1);
        dropdown.setValue(1);
        dropdown.focus();
        frame.clear();
        dropdown.draw(context, frame);
        check(frame.uiMainRects.size() == 1, "Focused dropdowns draw only the button surface");

        auto space = InputEvent::signal(InputEvent::KeyDown);
        space.ch = ' ';
        button.input(space);
        dropdown.input(space, context);
        check(activated && dropdown.isOpen(), "Hidden rings preserve keyboard activation");

        context.showButtonFocusRings = true;
        frame.clear();
        button.draw(context, frame);
        check(!frame.uiMainRects.empty(), "LiquidGlass clients can still show button focus rings");
    }
    {
        ElementContext context{};
        context.vpW = 800;
        context.vpH = 600;
        context.windowActive = true;
        context.displayHeadroom = 2.f;
        DrawList frame;
        GlassButton button;
        safarium::configureGlassCapsuleButton(button, "Privacy Settings…");
        button.frame = {20, 20, 140, 24};
        int activations = 0;
        button.config.onClick = [&] { ++activations; };
        auto pointer = [](InputEvent::Type type, float x, float y) {
            auto event = InputEvent::signal(type);
            event.x = x;
            event.y = y;
            return event;
        };
        button.input(pointer(InputEvent::MouseDown, 90, 32));
        button.tick(.016f, true);
        button.draw(context, frame);
        check(frame.glassOverlay.size() == 1 &&
              frame.glassOverlay.front().pressAmount > 0 &&
              frame.glassOverlay.front().hdrPressShine > 0,
              "Settings capsule retains glass feedback on press");
        button.input(pointer(InputEvent::MouseMove, 180, 32));
        button.input(pointer(InputEvent::MouseUp, 180, 32));
        button.tick(.016f, true);
        frame.clear();
        button.draw(context, frame);
        check(activations == 0 && frame.glassOverlay.front().pressAmount == 0,
              "Settings capsule release outside cancels and clears the feedback");
        button.input(pointer(InputEvent::MouseDown, 90, 32));
        button.input(pointer(InputEvent::MouseUp, 90, 32));
        check(activations == 1, "Settings capsule release inside activates once");

        PopUpButton popup;
        safarium::configureSettingsPopup(popup);
        popup.frame = {20, 60, 180, 24};
        popup.addItem("First", 1);
        popup.setValue(1);
        popup.input(pointer(InputEvent::MouseMove, 90, 72), context);
        frame.clear();
        popup.draw(context, frame);
        check(frame.glassOverlay.empty() && frame.uiOverlayRects.size() == 1 &&
              frame.uiOverlayRects.front().radius == popup.frame.h / 2.f &&
              frame.uiOverlayRects.front().fillColor.w == 1.f &&
              frame.uiOverlayRects.front().fillColor.x == Vec4::hex(0xeaeaea).x &&
              frame.uiOverlayRects.front().shadowBlur == 0.f && !popup.drawBackground,
              "Settings popups use an opaque gray capsule surface");
        const Rect panel{20, 100, 360, 280};
        for (bool active : {true, false}) {
            context.windowActive = active;
            frame.clear();
            safarium::drawSettingsGlassPanel(context, frame, panel);
            check(frame.glassOverlay.size() == 1 && frame.uiOverlayRects.empty(),
                  "Settings panel uses the shared glass renderer");
            const auto& glass = frame.glassOverlay.front();
            check(glass.shapes[0].radius == 14.f &&
                  glass.shapes[0].hx == panel.w / 2.f &&
                  glass.shapes[0].hy == panel.h / 2.f &&
                  glass.fillColor.w < .35f && glass.refractionAmount > 0.f &&
                  glass.shadowAlpha > 0.f && glass.hoverAmount == 0.f,
                  "Settings panel retains translucent, noninteractive glass even when inactive");
        }
    }
    {
        BrowserToolbar single;
        single.layout(1200, 800);
        int drops = 0;
        single.onTabDetach = [&](int index, Vec2) {
            check(index == 0, "Single-tab drop must keep the same tab");
            ++drops;
        };
        auto pointer = [&](InputEvent::Type type, Vec2 p) {
            auto event = InputEvent::signal(type);
            event.x = p.x;
            event.y = p.y;
            return single.input(event);
        };
        const auto tab = single.tabRect(0).center();
        pointer(InputEvent::MouseDown, tab);
        pointer(InputEvent::MouseMove, tab + Vec2{6, 0});
        pointer(InputEvent::MouseUp, tab + Vec2{6, 0});
        check(drops == 1 && !single.editing(), "Single tab tears off at five points even inside the strip");
        pointer(InputEvent::MouseDown, tab);
        pointer(InputEvent::MouseMove, tab + Vec2{0, 60});
        single.input(InputEvent::signal(InputEvent::Cancel));
        pointer(InputEvent::MouseUp, tab);
        check(drops == 1 && !single.editing(), "Cancel must consume the single-tab drag");
        pointer(InputEvent::MouseDown, tab);
        pointer(InputEvent::MouseUp, tab);
        check(single.editing(), "A plain single-tab click still edits the address");

        const auto target = safarium::tabDropWindowFrame({940, 78}, {800, 540}, {0, 40, 1500, 900}, 12, 26);
        check(target.x == 540 && target.y == 52 && target.w == 800 && target.h == 540,
              "A single tab reuses the window size and lands under the pointer");
    }
    {
        BrowserToolbar progress;
        progress.updateLoadingProgress(1, 0, true, "https://example.com/");
        progress.tick(.10f);
        check(!progress.pageLoading && progress.loadingProgressOpacity()==0, "Loading feedback observes the source 140ms grace");
        progress.updateLoadingProgress(1, 1, false, "https://example.com/");
        progress.tick(.25f);
        check(progress.loadingProgressOpacity()==0, "Fast navigation never flashes the loading bar");
        progress.beginImmediateReloadFeedback(1);
        progress.updateLoadingProgress(1, 0, true, "https://example.com/");
        progress.tick(.07f);
        check(progress.pageLoading && progress.loadingProgressFraction()>0, "Explicit reload presents immediate progress");
        progress.updateLoadingProgress(1, .55f, true, "https://example.com/");
        progress.tick(.20f);
        check(progress.loadingProgressFraction()>=.549f, "CEF milestones advance the active tab bar");
        progress.updateLoadingProgress(1, .40f, true, "https://example.com/");
        progress.tick(.20f);
        check(progress.loadingProgressFraction()>=.549f, "Progress does not regress within a navigation");
        progress.updateLoadingProgress(1, 1, false, "https://example.com/");
        progress.tick(.10f);
        check(!progress.pageLoading && progress.loadingProgressOpacity()>.99f, "Completion retains the fill before fading");
        progress.tick(.40f);
        check(progress.loadingProgressOpacity()==0, "Completion fades the bar");
        progress.updateLoadingProgress(2, .62f, true, "https://example.org/");
        check(progress.loadingProgressFraction()>.619f && progress.pageLoading, "Selecting an already loading tab resumes its progress");
        progress.updateLoadingProgress(0, 1.f, false, {});
        check(progress.loadingProgressOpacity()==0 && !progress.pageLoading, "Start Page hides progress");
    }
    check(safarium::Metrics::activeTabLinearExposure(1.f) == 1.f &&
          std::abs(safarium::Metrics::activeTabLinearExposure(2.f) - 1.042f) < .0001f &&
          std::abs(safarium::Metrics::activeTabLinearExposure(10.f) - 1.0672f) < .0001f,
          "Active tab HDR exposure follows SafariMetrics headroom mapping");
    BrowserTab address{"Example", "https://WWW.Example.com:8443/path?q=1"};
    check(bar.displayAddress(address) == "example.com", "Compact host omits port and www");
    bar.showFullWebsiteAddress = true;
    check(bar.displayAddress(address) == address.address, "Full address preference");
    bar.showFullWebsiteAddress = false;
    check(bar.displayAddress({"File", "file:///tmp/example.html"}) == "file:///tmp/example.html",
          "Hostless URL display");
    check(bar.displayAddress({"Start Page", {}}) == "Start Page", "Missing URL display");
    check(bar.displayAddress({"History", "safarium://history"}) == "Search or enter website name",
          "Internal address placeholder");
    // SafariMetricsTests and CompactTabAddressBarTests in SafariShell.
    for (auto [width, expected] : std::vector<std::pair<int,int>>{
             {834,280}, {1000,280}, {1200,290}, {1440,348}, {1600,387}}) {
        bar.layout(width, 800);
        check(bar.tabRect(0).w == expected, "Natural compact width");
        check(std::abs(bar.tabRect(0).center().x - width / 2.f) <= 1, "Pane centering");
    }
    bar.layout(1200, 800);
    bar.focusAddress();
    bar.layout(1200, 800);
    check(bar.tabRect(0).w == 290, "Focus preserves track");
    bar.newTab();
    check(bar.tabRect(1).w == 290 && bar.tabRect(1).x == bar.tabRect(0).right() + 1, "Two regular slots");
    bar.sidebarVisible = true;
    bar.sidebarInset = 240;
    bar.layout(1200, 800);
    check(bar.tabRect(0).w == 280 && std::abs(bar.tabRect(0).x + 280.5f - 720) <= 1, "Open sidebar");
    check(bar.sidebarGroup().buttons[0].symbol == "sf:plus.square.on.square", "Sidebar new tab control");
    bar.tabs[0].pinned = true;
    bar.layout(1200, 800);
    check(bar.tabRect(0).w == 36 && bar.tabRect(1).x == bar.tabRect(0).right() + 4, "Pin spacing");
    bar.tabs[0].pinned = false;
    bar.sidebarVisible = false;
    bar.select(0);
    for (int count : {3, 4, 5, 10, 18, 30}) {
        bar.tabs.resize(count);
        bar.layout(1200, 800);
        const auto last = bar.tabRect(count - 1);
        const float span = last.right() - bar.tabRect(0).x;
        check(last.w > 0 && last.right() < bar.actionGroup().frame.x, "Last tab fits");
        // Three slots share the available space. In a crowded track the active
        // reservation yields to preserve at least 24 pt per inactive slot.
        float expected = count == 3 ? std::floor((span - 2) / 3) : count == 30 ? span - 29 * 25 : 280;
        check(bar.tabRect(0).w == expected, "Active reservation");
        for (int i = 1; i < count; ++i)
            check(bar.tabRect(i).x == bar.tabRect(i-1).right() + 1, "No overlap or missing divider");
    }
    // The source tests also cover a 797 pt track with ten tabs.
    bar.tabs.resize(10);
    bar.layout(1130, 800);
    check(bar.tabRect(9).right() - bar.tabRect(0).x == 797, "Constrained track");
    check(bar.tabRect(0).w == 265 && bar.tabRect(9).w == 58, "Ten tabs at 797 pt");
    bar.tabs.resize(3);
    bar.layout(1200, 800);
    std::vector<int> order;
    bar.onReorder = [&](const auto& indices) { order = indices; };
    bar.moveTab(0, 2);
    check(order == std::vector<int>{1,2,0} && bar.selected == 2, "Duplicate URLs retain identity");
    // SafariShell WindowTabLifecycleTests. Use actual pointer and key events,
    // including a hold long enough for an ordinary click to switch tabs.
    auto click = [&](int index, bool cmd, bool shift, bool ctrl = false) {
        auto pt = bar.tabRect(index).center();
        auto ev = InputEvent::signal(InputEvent::MouseDown);
        ev.x = pt.x;
        ev.y = pt.y;
        ev.cmd = cmd;
        ev.shift = shift;
        ev.ctrl = ctrl;
        check(bar.input(ev), "Capture tab press");
        bar.tick(.1f);
        ev.type = InputEvent::MouseUp;
        check(bar.input(ev), "Consume tab release");
    };
    auto key = [&](uint32_t code, char ch = 0) {
        auto ev = InputEvent::signal(InputEvent::KeyDown);
        ev.keyCode = code;
        ev.ch = ch;
        ev.ctrl = ch != 0;
        bar.input(ev);
    };
    std::vector<std::string> closed;
    bar.onAction = [&](BrowserToolbar::Action action, int index) {
        if (action == BrowserToolbar::Action::Close) {
            closed.push_back(bar.tabs.at(index).title);
            bar.eraseTab(index);
            bar.layout(1200, 800);
        }
    };
    auto reset = [&] {
        bar.tabs = {{"beta", "http://z.example/a"}, {"Alpha", "https://b.example/"},
                    {"Zulu", "https://a.example/"}, {"gamma", "http://a.example/z"}};
        bar.select(0);
        closed.clear();
    };
    reset();
    click(2, true, false);
    check(bar.selected == 0 && bar.multiSelection() == std::set<int>{0, 2}, "Command adds an inactive tab");
    click(2, true, false);
    check(bar.multiSelection().empty(), "Toggle collapses single selection");
    click(2, false, true);
    check(bar.multiSelection() == std::set<int>{0, 1, 2}, "Shift range from active tab");
    key(KeyCode::Escape);
    check(bar.multiSelection().empty(), "Escape clears tab selection");
    click(2, false, false, true);
    click(3, false, true);
    check(bar.multiSelection() == std::set<int>{2, 3}, "Range starts at last Ctrl-click");
    bar.select(1);
    click(2, false, true);
    key(0, 'w');
    check(closed == std::vector<std::string>{"Zulu", "Alpha"} && bar.tabs.size() == 2 &&
          bar.multiSelection().empty(), "Close selected tabs in reverse strip order");

    reset();
    click(2, true, false);
    click(0, true, false);
    check(bar.selected == 2 && bar.multiSelection().empty(), "Removing active tab selects first survivor");
    click(1, true, false);
    bar.moveTab(1, 3);
    check(bar.selected == 1 && bar.multiSelection() == std::set<int>{1, 3}, "Reordering preserves selection");
    click(2, false, true);
    check(bar.multiSelection() == std::set<int>{2, 3}, "Anchor follows reordered tab");
    bar.closeTab(0);
    check(bar.multiSelection() == std::set<int>{1, 2}, "Background close preserves selected identities");
    click(0, false, false);
    check(bar.multiSelection().empty() && bar.editing(), "Active click clears selection and focuses address");

    reset();
    auto dragEvent = InputEvent::signal(InputEvent::MouseDown);
    dragEvent.x = bar.tabRect(1).center().x;
    dragEvent.y = 26;
    check(bar.input(dragEvent), "Capture inactive tab");
    bar.tick(.2f);
    check(bar.selected == 0, "Holding an inactive tab does not switch selection");
    dragEvent.type = InputEvent::MouseMove;
    dragEvent.x = bar.tabRect(3).center().x;
    bar.input(dragEvent);
    bar.tick(.1f);
    check(bar.selected == 0, "Inactive tab drag retains active tab");
    dragEvent.type = InputEvent::MouseUp;
    bar.input(dragEvent);
    check(bar.selected == 0 && bar.tabs[3].title == "Alpha", "Inactive reorder preserves active identity");
    bar.tick(.27f);

    reset();
    auto ev = InputEvent::signal(InputEvent::MouseDown);
    ev.cmd = true;
    ev.x = bar.tabRect(1).center().x;
    ev.y = 26;
    bar.input(ev);
    ev.type = InputEvent::MouseUp;
    ev.y = 100;
    bar.input(ev);
    check(bar.multiSelection().empty(), "Releasing outside cancels a modified click");

    click(2, true, false);
    ev.type = InputEvent::ContextMenu;
    ev.x = bar.tabRect(2).center().x;
    ev.y = 26;
    ev.cmd = false;
    bar.input(ev);
    key(KeyCode::Home);
    key(KeyCode::DownArrow);
    key(KeyCode::Return);
    check(bar.tabs[0].pinned && bar.tabs[1].pinned && bar.tabs[1].title == "Zulu" &&
          bar.multiSelection() == std::set<int>{0, 1}, "Context menu pins selected tabs in strip order");

    reset();
    bar.togglePin(2);
    check(bar.tabs[0].title == "Zulu" && bar.selected == 1, "Pin moves to front and preserves active tab");
    bar.moveTab(0, 3);
    bar.moveTab(1, 0);
    check(bar.tabs[0].pinned && bar.tabs[1].title == "beta", "Drag respects pin boundary");
    bar.arrangeTabs(false);
    check(bar.tabs[0].title == "Zulu" && bar.tabs[1].title == "Alpha" && bar.tabs[2].title == "beta" &&
          bar.tabs[3].title == "gamma" && bar.selected == 2, "Arrange titles ignoring case, pins first");
    bar.togglePin(0);
    bar.tabs.push_back({"Apple", {}});
    bar.arrangeTabs(true);
    check(bar.tabs[0].title == "gamma" && bar.tabs[1].title == "Zulu" && bar.tabs[2].title == "Alpha" &&
          bar.tabs[3].title == "Apple" && bar.selected == 4, "Website sort ties use title and nil URL uses Start Page");

    reset();
    bar.togglePin(0);
    bar.togglePin(1);
    bar.togglePin(2);
    bar.togglePin(3);
    check(bar.tabs.size() == 5 && bar.tabs.back().address.empty() && bar.selected == 0,
          "Pinning last regular tab adds a background Start Page");
    bar.togglePin(0);
    check(bar.tabs[3].title == "beta" && bar.selected == 3 && !bar.tabs[3].pinned,
          "Unpin places active tab after remaining pins");

    using Range = BrowserToolbar::CloseRange;
    for (auto range : {Range::Left, Range::Right, Range::Others}) {
        reset();
        bar.togglePin(0);
        bar.closeTabsAround(2, range);
        check(bar.tabs.front().pinned && bar.tabs.front().title == "beta", "Bulk close protects pins");
        if (range == Range::Left) check(closed == std::vector<std::string>{"Alpha"}, "Close left");
        if (range == Range::Right) check(closed == std::vector<std::string>{"gamma"}, "Close right");
        if (range == Range::Others) check(closed == std::vector<std::string>{"gamma", "Alpha"}, "Close others");
    }

    // SafariShell TabHoverPreviewTests: use the actual pointer and frame loop.
    BrowserToolbar previews;
    previews.canGoBack = false;
    previews.tabs = {{"Active", "https://active.example"}, {"Second", "https://second.example"},
                     {"Third", "https://third.example"}};
    previews.layout(1200, 800);
    auto previewPointer = [&](Vec2 position, InputEvent::Type type = InputEvent::MouseMove) {
        auto evt = InputEvent::signal(type);
        evt.x = position.x;
        evt.y = position.y;
        return previews.input(evt);
    };
    previewPointer(previews.tabRect(1).center());
    previews.tick(.64f);
    check(previews.previewTab() == -1, "Preview waits for initial hover");
    previews.tick(.02f);
    check(previews.previewTab() == 1 && previews.previewRect().w == 276 && previews.previewRect().h == 224,
          "Preview opens at Swift card dimensions");
    previewPointer(previews.tabRect(2).center());
    previews.tick(.03f);
    check(previews.previewTab() == 1, "Previous preview stays visible through switch delay");
    previews.tick(.02f);
    previews.tick(.15f);
    check(previews.previewTab() == 2 &&
          std::abs(previews.previewRect().center().x - previews.tabRect(2).center().x) < 1,
          "Preview switches quickly and aligns to new tab");
    auto previewCenter = previews.previewRect().center();
    previewPointer(previewCenter);
    previews.tick(.3f);
    check(previews.previewTab() == 2, "Pointer inside preview preserves card");
    previewPointer({20, 600});
    previews.tick(.13f);
    check(previews.previewTab() == 2, "Card stays visible through dismissal grace period");
    previews.tick(.02f);
    check(previews.previewTab() == -1, "Card closes after leaving anchor and preview");
    previewPointer(previews.tabRect(1).center());
    previews.tick(.66f);
    previewCenter = previews.previewRect().center();
    check(previewPointer(previewCenter, InputEvent::MouseDown) &&
          previewPointer(previewCenter, InputEvent::MouseUp) &&
          previews.selected == 1 && previews.previewTab() == -1, "Card click selects the previewed tab");
    previewPointer(previews.tabRect(2).center());
    previews.tick(.66f);
    previews.input(InputEvent::signal(InputEvent::FocusLost));
    check(previews.previewTab() == -1, "Focus loss dismisses hover preview");
    previews.input(InputEvent::signal(InputEvent::FocusGained));
    previewPointer(previews.tabRect(1).center());
    previews.tick(.7f);
    check(previews.previewTab() == -1, "Active compact tab has no preview");
    {
        BrowserToolbar nav;
        safarium::ToolbarCustomizationStore store(false, false);
        nav.customization = &store;
        nav.canGoBack = false;
        nav.extensions.buttons.resize(2);
        auto& group = nav.navigationGroup();
        nav.layout(1200, 800);
        const float rest = nav.extensions.frame.x;
        check(group.frame.w == 0, "Empty history starts without a navigation capsule");
        nav.canGoBack = true;
        nav.layout(1200, 800);
        nav.tick(.05f);
        const float mid = group.frame.w;
        check(mid > 0 && mid < 36 && nav.extensions.frame.x > rest && nav.extensions.frame.x < rest + 43.5f,
              "Extensions glide with the appearing Back button");
        for (int i = 0; i < 26; ++i) {
            nav.layout(1200, 800);
            nav.tick(1.f / 120);
        }
        check(group.frame.w == 36 && group.buttons.size() == 1 && nav.extensions.frame.x == rest + 43.5f,
              "Repeated layout does not restart navigation reflow");
        {
            ElementContext ctx{};
            ctx.frostedToolbar = true;
            ctx.mouse = group.cell(0).center();
            group.tick(.016f, 0, 0, ctx.mouse);
            DrawList pressed;
            group.draw(ctx, pressed);
            const auto& cap = pressed.glassMain.at(0).shapes[0];
            check(std::abs(cap.radius * std::min(cap.stretchX, cap.stretchY) -
                           std::min(cap.hx*cap.stretchX, cap.hy*cap.stretchY)) < .001f,
                  "Pressed Back button retains fully rounded ends");
            group.tick(.016f, -1, -1);
        }
        nav.canGoForward = true;
        nav.tick(.06f); // A history callback can precede the next paint.
        const float expanded = group.frame.w;
        check(expanded > 36 && expanded < 74 && group.cell(0).w >= 36 && group.cell(0).w <= 37 &&
              group.hit(group.cell(1).center()) == 1, "Back remains anchored while Forward expands");
        nav.canGoForward = false;
        nav.layout(1200, 800);
        check(group.frame.w == expanded && group.hit(group.cell(1).center()) == -1,
              "Reversal keeps presentation width but disarms Forward immediately");
        nav.tick(.04f);
        check(group.frame.w < expanded && group.frame.w > 36, "Forward retracts continuously");
        nav.canGoBack = false;
        nav.layout(1200, 800);
        nav.tick(.26f);
        check(group.frame.w == 0 && group.buttons.empty() && nav.extensions.frame.x == rest,
              "Navigation leaves no gap when hidden");
        nav.setReducedMotion(true);
        nav.canGoForward = true;
        nav.layout(1200, 800);
        check(group.frame.w == 74 && group.hit(group.cell(0).center()) == -1 &&
              group.hit(group.cell(1).center()) == 1, "Reduced motion snaps to the correct enabled arrows");
    }
    {
        BrowserToolbar toolbar;
        safarium::ToolbarCustomizationStore store(false, false);
        toolbar.customization = &store;
        toolbar.setReducedMotion(true);
        toolbar.canGoBack = true;
        toolbar.extensionZones = {"inSidebarGroup", "afterSidebar", "inBackForwardGroup", "leftOfAddressBar",
                                  "rightOfAddressBar", "inRightActionsGroup", "trailing"};
        auto& buttons = toolbar.extensions;
        buttons.buttons.resize(toolbar.extensionZones.size());
        toolbar.layout(1500, 800);
        for (int i = 0; i < int(buttons.buttons.size()); ++i) {
            auto cell = buttons.cell(i);
            check(cell.w > 0 && buttons.hit(cell.center()) == i, "Extension slot keeps its hit target");
            if (i) check(buttons.cell(i-1).right() <= cell.x, "Extension zones stay separate");
            check(toolbar.extensionDropZone(cell.center().x, toolbar.extensionZones[i]) == toolbar.extensionZones[i],
                  "Dropping a toolbar extension in place preserves its zone");
        }
        check(buttons.hit(toolbar.tabRect(0).center()) == -1, "Extension groups leave the address field accessible");
        toolbar.layout(440, 800);
        check(buttons.cell(0).w == 0, "Hidden extension groups cannot retain a hit target");
    }
    // Swift CustomizeToolbarSheetView: action capsules keep the store's order and use the same hit targets.
    using Item = safarium::ToolbarItem;
    safarium::ToolbarCustomizationStore customization(false, false);
    customization.leftActionOrder = {Item::downloads, Item::history};
    customization.rightActionOrder = {Item::tabOverview, Item::newTab, Item::share};
    customization.leftClusters = {Item::sidebar, Item::privacyReport};
    customization.rightClusters = {Item::backForward};
    BrowserToolbar customized;
    customized.customization = &customization;
    customized.canGoBack = true;
    customized.layout(1200, 800);
    auto download = customized.downloadButton();
    check(download.w > 0 && download.x < customized.tabRect(0).x &&
          customized.customizableItemAt(download.center()) == Item::downloads,
          "Moving Downloads to the left moves its anchor and hit target");
    check(customized.actionGroup().buttons.size() == 3 &&
          customized.customizableItemAt(customized.actionGroup().cell(0).center()) == Item::tabOverview &&
          customized.customizableItemAt(customized.actionGroup().cell(1).center()) == Item::newTab,
          "Right actions preserve the customized order");
    std::optional<Item> activated;
    customized.onCustomAction = [&](Item item) { activated = item; };
    auto customClick = [&](Vec2 point) {
        auto event = InputEvent::signal(InputEvent::MouseDown);
        event.x = point.x; event.y = point.y;
        check(customized.input(event), "Customized button captures press");
        event.type = InputEvent::MouseUp;
        check(customized.input(event), "Customized button consumes release");
    };
    customClick({download.center().x + download.w, download.center().y});
    check(activated == Item::history, "Left optional action dispatches its item ID");
    customClick(customized.actionGroup().cell(1).center());
    check(customized.tabs.size() == 2, "Reordered core New Tab still creates a tab");
    customization.leftActionOrder = {Item::history};
    customized.layout(1200, 800);
    check(customized.downloadButton().w == 0, "Removed Downloads has no anchor or hit target while idle");
    customized.placeCustomItem(Item::settings, {100, 26});
    check(customization.leftActionOrder == std::vector<Item>{Item::settings, Item::history},
          "Palette drop inserts before the existing left action");
    customized.placeCustomItem(Item::history, customized.actionGroup().cell(0).center());
    check(customization.leftActionOrder == std::vector<Item>{Item::settings} &&
          customization.rightActionOrder.front() == Item::history,
          "Toolbar drag moves an existing action across the address bar");
    customized.placeCustomItem(Item::fixedSpace, {100, 26});
    check(customization.leftSpacerExtraWidth() == 24, "Fixed Space reserves 24 points on the selected side");
    bool foundSpace = false;
    for (int x = 0; x < 1200; ++x)
        foundSpace |= customized.customizableItemAt({float(x), 26}) == Item::fixedSpace;
    check(foundSpace, "Placed spacer has an identifiable customization hit region");
    customized.placeCustomItem(Item::sidebar, {1199, 26});
    check(customized.sidebarGroup().frame.center().x > customized.tabRect(0).center().x,
          "Free-standing sidebar cluster can move behind the address bar");
    customized.placeCustomItem(Item::addressBar, {1199, 26});
    check(customization.rightClusters.empty(), "Moving the address bar re-splits visible clusters");
    customization.setVisible(false, Item::addressBar);
    customized.layout(1200, 800);
    customized.focusAddress();
    check(!customized.editing() && customized.customizableItemAt(customized.tabRect(0).center()) != Item::addressBar,
          "Hidden address bar is absent from hit testing and cannot start editing");
    // Verify Downloads button hover highlight renders and Privacy Report anchor matches shield center.
    {
        BrowserToolbar hoverBar;
        safarium::ToolbarCustomizationStore defaultCust(false, false);
        hoverBar.customization = &defaultCust;
        hoverBar.showDownloads = true;
        hoverBar.privacyShieldTint = [] { return Vec4::hex(0x33c759); };
        hoverBar.layout(1200, 800);
        const Rect dlBtn = hoverBar.downloadButton();
        const Rect privBtn = hoverBar.actionButtonFrame(Item::privacyReport);
        check(dlBtn.w > 0 && privBtn.w > 0, "Default toolbar exposes downloads and privacy shield frames");
        ElementContext hc{};
        hc.vpW = 1200; hc.vpH = 800; hc.windowActive = true;
        Renderer dummyRenderer;
        DrawList idleOut, hoverOut;
        hoverBar.draw(hc, idleOut, dummyRenderer);
        check(privBtn.w == 40 && std::any_of(idleOut.texts.begin(), idleOut.texts.end(), [](const auto& text) {
            return text.text == "sf:shield.lefthalf.filled" && std::abs(text.color.x - .2f) < .001f &&
                   std::abs(text.color.y - .78f) < .003f &&
                   std::abs(text.color.z - .35f) < .003f && text.color.w == 1.f;
        }), "Standalone shield keeps its active page tint and full width");
        auto moveEv = InputEvent::signal(InputEvent::MouseMove);
        moveEv.x = dlBtn.center().x; moveEv.y = dlBtn.center().y;
        hoverBar.input(moveEv);
        hoverBar.tick(0.016f);
        hoverBar.draw(hc, hoverOut, dummyRenderer);
        check(hoverOut.uiMainRects.size() > idleOut.uiMainRects.size(),
              "Hovering Downloads button emits hover highlight rect");
    }
    // Cross-window tab drag: external drop slot gap animation, pill morph, and 0.27s drop insertion reflow.
    {
        BrowserToolbar dropBar;
        dropBar.canGoBack = false;
        dropBar.tabs = {{"One", "https://one.example"}, {"Two", "https://two.example"}};
        dropBar.layout(1200, 800);
        const Rect rest0 = dropBar.tabRect(0);
        const Rect rest1 = dropBar.tabRect(1);
        check(rest0.w > 0 && rest1.w > 0, "Two-tab bar has valid resting rects");

        // 1. Live hover over target window opens a smooth spring gap at index 1.
        dropBar.setExternalDrop(1, false);
        check(dropBar.externalDropIndex() == 1, "External drop index is active");
        const Rect gapSlot = dropBar.externalDropSlotRect();
        check(gapSlot.w > 0 && gapSlot.x > rest0.x, "External drop gap slot has valid geometry between tabs");
        dropBar.tick(0.05f);
        const auto midGap = dropBar.captureVisualTabRects();
        check(midGap.size() == 2 && midGap[1].x > rest1.x + 1.f,
              "External drop gap smoothly shifts trailing tab right during hover");
        dropBar.tick(0.40f);
        const auto settledGap = dropBar.captureVisualTabRects();
        check(settledGap[1].x > midGap[1].x,
              "External drop gap continues opening smoothly toward full target slot");

        // 2. Leaving target window without dropping closes the gap smoothly via 0.27s reflow.
        dropBar.clearExternalDrop(true);
        check(dropBar.externalDropIndex() == -1 && dropBar.isDropReflowActive(),
              "Clearing external drop triggers smooth close reflow animation");
        dropBar.tick(0.28f);
        check(!dropBar.isDropReflowActive(), "External drop close reflow finishes after 0.27s");

        // 3. Cross-window drop insertion captures pre-insertion gap rects and animates smoothly into final slots.
        dropBar.setExternalDrop(1, false);
        dropBar.tick(0.20f);
        const auto preSlots = dropBar.captureVisualTabRects();
        const Rect incomingStart{gapSlot.x + 18.f, gapSlot.y, gapSlot.w, gapSlot.h};
        dropBar.clearExternalDrop(false);
        dropBar.tabs.insert(dropBar.tabs.begin() + 1, BrowserTab{"Incoming", "https://incoming.example"});
        dropBar.layout(1200, 800);
        dropBar.select(1);
        dropBar.beginDropReflow(preSlots, 1, incomingStart);
        check(dropBar.isDropReflowActive(), "Cross-window drop insertion starts smooth reflow animation");
        const auto firstDrop = dropBar.captureVisualTabRects();
        check(std::abs(firstDrop[1].x - incomingStart.x) < .01f &&
              std::abs(firstDrop[1].y - incomingStart.y) < .01f,
              "First receiving frame retains the incoming preview position");
        dropBar.tick(0.10f);
        const auto midDrop = dropBar.captureVisualTabRects();
        const Rect final1 = dropBar.tabRect(1);
        check(midDrop.size() == 3 &&
              std::abs(midDrop[1].x - final1.x) < std::abs(incomingStart.x - final1.x),
              "Inserted tab glides smoothly from incoming drop rect toward final resting slot");
        dropBar.tick(0.20f);
        check(dropBar.isDropReflowActive(), "Cross-window drop continues through 0.30s");
        dropBar.tick(0.10f);
        check(!dropBar.isDropReflowActive(), "Cross-window drop settles after 0.38s");

        // 4. Dragged floating preview smoothly morphs back to matching tab pill when hovering another window.
        dropBar.setExternalDragHover(true, 180.f, 36.f);
        dropBar.tick(0.05f);
        const float morphHalf = dropBar.externalDragMorph();
        check(morphHalf < 0.9f && morphHalf > 0.0f, "Hovering target window morphs preview card smoothly toward tab pill");
        for (int f = 0; f < 25; ++f) dropBar.tick(0.016f);
        check(dropBar.externalDragMorph() < 0.02f, "External drag morph settles to tab pill");
        dropBar.setExternalDragHover(false);
        for (int f = 0; f < 25; ++f) dropBar.tick(0.016f);
        check(dropBar.externalDragMorph() > 0.98f, "Leaving target window morphs pill smoothly back to preview card");

        // 5. Compact tabs keep their captured widths until the drop commits.
        BrowserToolbar srcBar;
        srcBar.canGoBack = false;
        srcBar.tabs = {{"A", "https://a.example"}, {"B", "https://b.example"}, {"C", "https://c.example"}};
        srcBar.layout(1200, 800);
        const float initialWidth0 = srcBar.tabRect(0).w;
        float capturedWidth0 = 0.f;
        bool detachedCalled = false;
        srcBar.onTabDetach = [&](int idx, Vec2) {
            detachedCalled = (idx == 2);
            const auto captured = srcBar.captureVisualTabRects();
            if (captured.size() == 3) capturedWidth0 = captured[0].w;
        };
        auto sendPtr = [&](InputEvent::Type type, Vec2 p) {
            auto ev = InputEvent::signal(type);
            ev.x = p.x; ev.y = p.y;
            srcBar.input(ev);
        };
        const Vec2 tab2Center = srcBar.tabRect(2).center();
        sendPtr(InputEvent::MouseDown, tab2Center);
        sendPtr(InputEvent::MouseMove, {tab2Center.x, tab2Center.y + 80.f});
        for (int f = 0; f < 20; ++f) srcBar.tick(0.016f);
        {
            ElementContext c{};
            Renderer renderer;
            DrawList frame;
            srcBar.draw(c, frame, renderer);
            const auto sourcePills = std::count_if(frame.glassMain.begin(), frame.glassMain.end(),
                [](const auto& glass) { return glass.tabContact > 0.f; });
            check(srcBar.dragDetached() && sourcePills == 1,
                  "A detached inactive tab leaves only the selected pill in the source track");
        }
        sendPtr(InputEvent::MouseUp, {tab2Center.x, tab2Center.y + 80.f});
        check(detachedCalled && capturedWidth0 == initialWidth0,
              "Detach reflow starts from the original tab width");

        for (int count : {2, 4}) {
            srcBar.tabs.resize(count);
            srcBar.layout(1200, 800);
            const auto before = srcBar.captureVisualTabRects();
            const Vec2 last = before.back().center();
            sendPtr(InputEvent::MouseDown, last);
            for (Vec2 point : {Vec2{last.x, last.y + 100.f}, before.front().center(), last}) {
                const bool draggingOut = point.y > last.y + 50.f;
                sendPtr(InputEvent::MouseMove, point);
                for (int f = 0; f < 40; ++f) {
                    srcBar.tick(.016f);
                    const auto current = srcBar.captureVisualTabRects();
                    for (int i = 0; i < count - 1; ++i)
                        check(current[i].w == before[i].w, "Drag out and reentry preserve each neighbor width");
                }
                if (draggingOut) {
                    const auto current = srcBar.captureVisualTabRects();
                    const Rect vt = srcBar.visualTrackRect();
                    check(std::abs(vt.x - current.front().x) < 1.f &&
                              std::abs(vt.right() - current[count - 2].right()) < 1.f,
                          "Dragging a tab outside shrinks the compact track tightly around the remaining tabs");
                }
            }
            sendPtr(InputEvent::MouseUp, last);
            srcBar.tick(.4f);
        }

        // 6. SeparateStrip external drop gap, drop reflow, and MouseUp-only close button.
        BrowserToolbar sepBar;
        sepBar.tabs = {{"One", "https://one.example"}, {"Two", "https://two.example"}};
        sepBar.layout(1200, 800);
        safarium::SeparateStrip strip;
        strip.layout({0, 52, 1200, safarium::SeparateStrip::kHeight}, sepBar);
        const Rect sepRest1 = strip.tabRect(1);
        strip.setExternalDrop(1);
        check(strip.externalDropIndex() == 1 && strip.externalDropSlotRect().w > 0,
              "SeparateStrip opens external drop slot at index 1");
        for (int f = 0; f < 10; ++f) strip.tick(0.016f);
        check(strip.tabRect(1).x > sepRest1.x + 10.f,
              "SeparateStrip trailing tab smoothly slides right to open gap");
        const auto sepPre = strip.currentSlots();
        const Rect sepGap = strip.externalDropSlotRect();
        strip.clearExternalDrop();
        sepBar.tabs.insert(sepBar.tabs.begin() + 1, BrowserTab{"In", "https://in.example"});
        strip.layout({0, 52, 1200, safarium::SeparateStrip::kHeight}, sepBar);
        strip.beginDropReflow(sepPre, 1, {sepGap.x + 25.f, sepGap.y, sepGap.w, sepGap.h});
        const float sepStartX = strip.tabRect(1).x;
        strip.tick(0.05f);
        check(strip.tabRect(1).x < sepStartX,
              "SeparateStrip drop reflow glides newly inserted tab smoothly into resting slot");
        const float sepEarlyX = strip.tabRect(1).x;
        strip.tick(0.14f);
        check(strip.tabRect(1).x < sepEarlyX,
              "SeparateStrip keeps moving at the midpoint of the handoff");
        strip.tick(0.20f);
        const float sepSettledX = strip.tabRect(1).x;
        strip.tick(0.10f);
        check(std::abs(strip.tabRect(1).x - sepSettledX) < .01f,
              "SeparateStrip finishes its cross-window reflow");

        // 7. VerticalRail external drop gap, drop reflow, and detach preserves source rowAnimation_.
        BrowserToolbar railBar;
        railBar.tabs = {{"One", "https://one.example"}, {"Two", "https://two.example"}, {"Three", "https://three.example"}};
        railBar.layout(1200, 800);
        safarium::VerticalRail rail;
        rail.layout({0, 0, safarium::VerticalRail::width, 800}, railBar);
        const float row1RestY = rail.tabRect(1).y;
        rail.setExternalDrop(1);
        check(rail.externalDropIndex() == 1 && rail.externalDropSlotRect().h == safarium::VerticalRail::rowSize,
              "VerticalRail opens external drop slot at index 1");
        check(rail.tabRect(1).y > row1RestY + 30.f,
              "VerticalRail shifts trailing row down by rowStride for external drop gap");
        rail.clearExternalDrop();
        for (int f = 0; f < 15; ++f) rail.tick(0.016f);
        // Verify detaching a row from VerticalRail does NOT wipe out source beginDropReflow rowAnimation_.
        bool railDetached = false;
        railBar.onTabDetach = [&](int idx, Vec2) {
            railDetached = true;
            auto preY = rail.currentVisualY();
            railBar.tabs.erase(railBar.tabs.begin() + idx);
            if (idx < int(preY.size())) preY.erase(preY.begin() + idx);
            rail.layout({0, 0, safarium::VerticalRail::width, 800}, railBar);
            rail.beginDropReflow(std::move(preY));
        };
        const Vec2 row0Center = rail.tabRect(0).center();
        auto railPtr = [&](InputEvent::Type type, Vec2 p) {
            auto ev = InputEvent::signal(type);
            ev.x = p.x; ev.y = p.y;
            rail.input(ev, railBar);
        };
        railPtr(InputEvent::MouseDown, row0Center);
        railPtr(InputEvent::MouseMove, {row0Center.x + 90.f, row0Center.y});
        railPtr(InputEvent::MouseUp, {row0Center.x + 90.f, row0Center.y});
        check(railDetached && rail.isAnimatingRows(),
              "VerticalRail detach preserves source rowAnimation_ reflow instead of snapping");
        rail.tick(0.20f);
        const auto railBeforeInsert = rail.currentVisualY();
        railBar.tabs.insert(railBar.tabs.begin() + 1, BrowserTab{"Incoming", "https://incoming.example"});
        rail.layout({0, 0, safarium::VerticalRail::width, 800}, railBar);
        const float railEndY = rail.tabRect(1).y;
        const float railStartY = railEndY + 80.f;
        rail.beginDropReflow(railBeforeInsert, 1, railStartY);
        check(std::abs(rail.currentVisualY()[1] - railStartY) < .01f,
              "VerticalRail starts the incoming row at the preview position");
        rail.tick(0.19f);
        check(rail.isAnimatingRows() && rail.currentVisualY()[1] < railStartY,
              "VerticalRail continues to animate midway through the handoff");
        rail.tick(0.20f);
        check(!rail.isAnimatingRows(), "VerticalRail completes its cross-window handoff");
    }
    // Per-tab audio mute button click tests (active pill, inactive compact tab, separate strip)
    {
        BrowserToolbar audioBar;
        audioBar.tabs = {
            {"Playing Active", "https://youtube.com/watch?v=1"},
            {"Playing Bg", "https://youtube.com/watch?v=2"}
        };
        auto dummySpeaker = [](const ElementContext&, DrawList&, Rect, float) {};
        audioBar.tabs[0].pageIndicator = dummySpeaker;
        audioBar.tabs[1].pageIndicator = dummySpeaker;
        audioBar.selected = 0;
        audioBar.layout(1200, 800);
        int audioClicked = -1;
        int selectedBefore = audioBar.selected;
        audioBar.onAction = [&](BrowserToolbar::Action a, int i) {
            if (a == BrowserToolbar::Action::Audio) audioClicked = i;
        };
        auto clickAt = [&](BrowserToolbar& tb, float x, float y) {
            auto d = InputEvent::signal(InputEvent::MouseDown); d.x = x; d.y = y; tb.input(d);
            auto u = InputEvent::signal(InputEvent::MouseUp);   u.x = x; u.y = y; tb.input(u);
        };
        // Inactive tab trailing speaker button toggles mute without switching tabs.
        const Rect bgRect = audioBar.tabRect(1);
        clickAt(audioBar, bgRect.right() - 15.f, bgRect.center().y);
        check(audioClicked == 1, "Inactive compact tab speaker click emits Action::Audio for that tab");
        check(audioBar.selected == selectedBefore, "Inactive compact tab speaker click does not switch tabs");
        // Active compact tab pill speaker indicator (trailing: right - 47) emits Action::Audio (not Page menu).
        audioClicked = -1;
        const Rect actRect = audioBar.tabRect(0);
        clickAt(audioBar, actRect.right() - 47.f, actRect.center().y);
        check(audioClicked == 0, "Active compact tab speaker click emits Action::Audio");
        // Separate mode: standalone address bar speaker indicator (leading: x + 44) emits Action::Audio,
        // and SeparateStrip trailing speaker button toggles mute without switching tabs.
        audioBar.tabLayout = "separate";
        audioBar.layout(1200, 800);
        audioClicked = -1;
        const Rect addrRect = audioBar.tabRect(0);
        clickAt(audioBar, addrRect.x + 44.f, addrRect.center().y);
        check(audioClicked == 0, "Standalone address bar speaker click emits Action::Audio");
        safarium::SeparateStrip audioStrip;
        audioStrip.layout({0, 52, 1200, safarium::SeparateStrip::kHeight}, audioBar);
        audioClicked = -1;
        const Rect stripBg = audioStrip.tabRect(1);
        auto sd = InputEvent::signal(InputEvent::MouseDown); sd.x = stripBg.right() - 15.f; sd.y = stripBg.center().y;
        auto su = InputEvent::signal(InputEvent::MouseUp);   su.x = stripBg.right() - 15.f; su.y = stripBg.center().y;
        audioStrip.input(sd, audioBar);
        audioStrip.input(su, audioBar);
        check(audioClicked == 1, "SeparateStrip trailing speaker click emits Action::Audio");
        check(audioBar.selected == 0, "SeparateStrip speaker click does not switch tabs");
    }
    {
        // Regression: word-manipulating keyboard shortcuts work in TextField, TextArea, and BrowserToolbar editing.
        TextField field;
        field.frame = {10, 10, 260, 26};
        field.setValue("https://www.apple.com/store");
        field.focus();
        field.editor.caret = field.editor.selAnchor = field.value().size();
        auto send = [&](TextField& f, uint32_t code, char ch, bool alt, bool ctrl, bool cmd, bool shift) {
            auto ev = InputEvent::signal(InputEvent::KeyDown);
            ev.keyCode = code; ev.ch = ch; ev.alt = alt; ev.ctrl = ctrl; ev.cmd = cmd; ev.shift = shift;
            f.input(ev, 0.f);
        };
        send(field, KeyCode::Backspace, 0, true, false, false, false);
        check(field.value() == "https://www.apple.com/", "Option+Backspace deletes previous word");
        send(field, KeyCode::Backspace, 0, false, true, false, false);
        check(field.value() == "https://www.apple.", "Ctrl+Backspace deletes previous word");
#ifdef __APPLE__
        send(field, 0, 'w', false, true, false, false);
        check(field.value() == "https://www.", "Ctrl+W deletes previous word");
#else
        send(field, KeyCode::Backspace, 0, false, true, false, false);
        check(field.value() == "https://www.", "Ctrl+Backspace deletes the next previous word");
#endif
        send(field, KeyCode::LeftArrow, 0, true, false, false, true);
        check(field.editor.selectedText() == "www.", "Option+Shift+Left selects previous word");
        send(field, KeyCode::ForwardDelete, 0, true, false, false, false);
        check(field.value() == "https://", "Option+ForwardDelete deletes selection");

        {
            BrowserToolbar controls;
            controls.layout(1200, 800);
            ElementContext context{};
            context.vpW = 1200;
            context.vpH = 800;
            Renderer renderer;
            auto lights = [&](float dt) {
                controls.tick(dt);
                DrawList frame;
                controls.draw(context, frame, renderer);
                std::vector<UIRectCmdGPU> result;
                for (auto& r : frame.uiMainRects)
                    if (r.isCircleOrSoft >= 4 && r.isCircleOrSoft <= 7) result.push_back(r);
                return result;
            };
            auto move = InputEvent::signal(InputEvent::MouseMove);
            move.x = 72; move.y = 26;
            controls.input(move);
            auto hot = lights(.15f);
            check(hot.size() == 3 && hot[0].isCircleOrSoft == 5 && hot[1].isCircleOrSoft == 6 &&
                  hot[2].isCircleOrSoft == 7 && hot[0].w == 14 && hot[1].w == 14 && hot[2].w == 14 &&
                  hot[0].x + hot[0].w / 2 == 26 && hot[1].x + hot[1].w / 2 == 49 &&
                  hot[2].x + hot[2].w / 2 == 72, "Window symbols appear together without changing control geometry");
            context.displayHeadroom = 2;
            move.type = InputEvent::MouseDown;
            controls.input(move);
            const auto lit = lights(.016f);
            check(lit.size() == 3 && lit[2].fillColor.y > 1 && lit[0].fillColor.x == hot[0].fillColor.x,
                  "Only the pressed traffic light uses HDR headroom");
            move.type = InputEvent::MouseUp;
            move.y = 72;
            controls.input(move);
            move.type = InputEvent::MouseMove;
            controls.input(move);
            auto fading = lights(.05f);
            check(fading.size() == 6 && fading.back().fillColor.w > 0 && fading.back().fillColor.w < 1,
                  "Window symbols fade on pointer exit");
            auto idle = lights(.2f);
            check(idle.size() == 3 && idle.back().w == 14 && idle.back().isCircleOrSoft == 4,
                  "Window lights return to rest");
            controls.lights.visible = false;
            check(lights(.1f).empty() && hitTestTrafficLights({72, 26}, controls.lights) == -1,
                  "Native window buttons have no rendered or interactive duplicate");
        }
        for (auto layout : {"compact", "separate", "vertical"}) {
            BrowserToolbar tb;
            tb.tabLayout = layout;
            tb.canGoBack = true;
            tb.tabs.front().address = "https://example.test/";
            tb.layout(1200, 800);
            for (auto group : {&tb.sidebarGroup(), &tb.navigationGroup(), &tb.actionGroup()})
                for (auto& button : group->buttons)
                    check(button.pressedTint == button.hoverTint, "Toolbar presses match hover");
            const auto tab = tb.tabRect(0);
            float x = tb.tabLayout == "compact" ? tabControls(tab).reload : tab.right() - 20;
            ElementContext ctx{}; ctx.vpW = 1200; ctx.vpH = 800; ctx.windowActive = true;
            Renderer renderer;
            auto pressed = [&](auto type, float px) {
                auto e = InputEvent::signal(type);
                e.x = px; e.y = tab.center().y;
                tb.input(e);
                tb.tick(.016f);
                DrawList frame;
                tb.draw(ctx, frame, renderer);
                for (const auto& r : frame.uiMainRects)
                    if (r.w == 20 && r.h == 20 && std::abs(r.x + 10 - x) < .1f) return true;
                return false;
            };
            check(!pressed(InputEvent::MouseMove, x) && !pressed(InputEvent::MouseDown, x),
                  "Reload shows no circular gray press background on mouse down");
            check(!pressed(InputEvent::MouseMove, x - 60) && !pressed(InputEvent::MouseMove, x),
                  "Reload stays free of circular press background on drag");
            check(!pressed(InputEvent::MouseUp, x), "Reload clears on release");
            tb.pageLoading = true;
            check(!pressed(InputEvent::MouseDown, x) && !pressed(InputEvent::Cancel, x),
                  "Stop shows no circular gray press background");
            tb.pageLoading = false;
            tb.pageItems = {{"Reload Page", 1}};
            x = tb.tabLayout == "compact" ? tabControls(tab).page : tab.x + 20;
            check(!pressed(InputEvent::MouseDown, x) && tb.menuOpen() && !pressed(InputEvent::MouseUp, x),
                  "Page menu opens without a circular background behind the three lines");
            for (int i = 0; i < 60; ++i) tb.tick(1.f / 60);
            DrawList page;
            tb.draw(ctx, page, renderer, nullptr, true);
            const auto surface = std::find_if(page.glassOverlay.begin(), page.glassOverlay.end(),
                [](const auto& g) { return g.menuSurface && g.shapeCount == 2; });
            check(surface != page.glassOverlay.end() && surface->darkMode && surface->shapes[0].hx == 122 &&
                  surface->blurMix == 1 && surface->maxLuma > .4f,
                  "A dark window keeps the fully frosted page menu on a light toolbar");
            ctx.darkMode = true;
            DrawList light;
            tb.draw(ctx, light, renderer, nullptr, false);
            check(std::any_of(light.glassOverlay.begin(), light.glassOverlay.end(),
                  [](const auto& g) { return g.menuSurface && !g.darkMode; }),
                  "A dark page cannot force dark menus in a light window");
        }

        {
            ElementContext dark{};
            dark.vpW = 800; dark.vpH = 600; dark.darkMode = true;
            Renderer renderer;
            DownloadPopover downloads;
            downloads.entries.resize(5);
            downloads.entries[0].name = "Archive.zip";
            downloads.entries[1].name = "Extension.crx";
            downloads.toggle();
            downloads.layout({440, 40}, dark.vpW, dark.vpH);
            for (int i = 0; i < 60; ++i) downloads.tick(1.f / 60);
            DrawList panel;
            downloads.draw(dark, panel, renderer);
            check(!panel.glassOverlay.empty() && panel.glassOverlay.front().shapes[0].hx == 246 &&
                  panel.glassOverlay.front().shapes[0].hy == 159 && panel.glassOverlay.front().maxLuma < .3f &&
                  panel.images.size() >= 5, "Downloads uses the deeper panel and five 52-point rows");
            downloads.layout({150, 40}, 300, 600);
            DrawList narrow;
            downloads.draw(dark, narrow, renderer);
            check(!narrow.glassOverlay.empty() && narrow.glassOverlay.front().shapes[0].hx <= 144,
                  "A narrow window constrains the expanded Downloads panel");
            ContextMenu menu;
            safarium::openWebMenu(menu, {{"Back", 1, false}, {"Reload Page", 2}, {}, {"Print Page…", 3}},
                                  {100, 100}, {800, 600}, true, &renderer);
            DrawList web;
            menu.draw(safarium::contextMenuAppearance(dark), web, &renderer);
            check(menu.bounds().w == 178 && menu.bounds().h == 93 && web.texts.size() == 3 &&
                  web.texts[0].color.w == .24f && web.texts[1].color.w == .85f &&
                  !web.glassOverlay.empty() && web.glassOverlay[0].maxLuma > .4f,
                  "Web menu preserves compact rows and separates disabled and active ink");
            ElementContext light = dark;
            light.darkMode = false;
            DrawList plain;
            safarium::openWebMenu(menu, {{"Back", 1, false}}, {100, 100}, {800, 600}, false, &renderer);
            menu.draw(safarium::contextMenuAppearance(light), plain, &renderer);
            check(menu.bounds().w == 220 && !plain.texts.empty() && plain.texts.front().color.x == 0,
                  "Reopening in light mode restores the original menu style");
        }

        // The frosted toolbar uses the full button bounds with a one-point vertical lift.
        {
            BrowserToolbar toolbar;
            toolbar.layout(1200, 800);
            auto& group = toolbar.sidebarGroup();
            ElementContext c{};
            c.frostedToolbar = true;
            for (bool dark : {false, true}) {
                DrawList sdr;
                c.darkMode = dark;
                group.draw(c, sdr);
                check(sdr.uiMainRects.empty(), "Resting toolbar glass has no added SDR tint or border");
            }
            c.displayHeadroom = 2.f;
            c.mouse = group.cell(0).center();
            auto drawButton = [&] {
                DrawList frame;
                group.draw(c, frame);
                return frame.glassMain.at(0);
            };
            for (bool dark : {false, true}) {
                c.darkMode = dark;
                group.tick(.016f, 0, 0, c.mouse);
                auto pressed = drawButton();
                const auto& shape = pressed.shapes[0];
                check(pressed.toolbarSurface == 2 && shape.hx * 2 == group.frame.w &&
                      std::abs(shape.hy * 2 * shape.stretchY - group.frame.h - 1) < .01f &&
                      pressed.hdrRestingExposure >= 1.33f && pressed.hdrMaxHeadroom >= 1.14f &&
                      pressed.hdrPressShine > 0,
                      "Frosted controls keep the reference silhouette and press shine");
            }
            c.darkMode = false;
            const auto held = drawButton();
            DrawList pressedFrame;
            group.draw(c, pressedFrame);
            auto hasCircle = [](const DrawList& frame) {
                if (frame.uiMainRects.size() != 1) return false;
                const auto& circle = frame.uiMainRects.front();
                return circle.fillColor.w > 0 && circle.radius > 0 && circle.w == circle.h &&
                       std::abs(circle.radius * 2 - circle.w) < .001f;
            };
            check(hasCircle(pressedFrame), "Pressed toolbar icon retains its hover circle");
            auto& actions = toolbar.actionGroup();
            const auto target = actions.cell(0).center();
            auto actionFrame = [&](int hover, int press, Vec2 mouse) {
                actions.tick(.016f, hover, press, mouse);
                auto ctx = c;
                ctx.mouse = mouse;
                DrawList frame;
                actions.draw(ctx, frame);
                return frame;
            };
            auto actionDown = actionFrame(0, 0, target);
            check(hasCircle(actionDown) && std::abs(actionDown.uiMainRects.front().fillColor.w -
                  pressedFrame.uiMainRects.front().fillColor.w) < .0001f,
                  "Action and sidebar circles transmit the same press shine");
            const Rect cell = actions.cell(0);
            const auto away = actions.cell(int(actions.buttons.size()) - 1).center();
            const auto dragged = actionFrame(-1, 0, away);
            const Vec2 below{target.x, cell.bottom() + 60};
            const auto moved = actionFrame(-1, 0, below);
            auto pinned = [&](const DrawList& frame) {
                const auto& g = frame.glassMain.at(0);
                return std::abs(g.pointerX - cell.right()) < .001f && std::abs(g.pointerY - target.y) < .001f;
            };
            check(!hasCircle(dragged) && pinned(dragged) && pinned(moved) &&
                  moved.glassMain.at(0).shapes[0].cy > cell.center().y,
                  "Shine stays at the first exit while the toolbar follows the drag");
            const Vec2 inside{target.x + 2, target.y};
            const auto back = actionFrame(0, 0, inside);
            check(back.glassMain.at(0).pointerX == inside.x, "Shine resumes tracking on re-entry");
            actionFrame(-1, 0, away);
            const auto settling = actionFrame(-1, -1, below);
            check(pinned(settling) && settling.glassMain.at(0).pressAmount > 0,
                  "Wide group shine fades at the exit point after release");
            group.tick(.016f, 0, -1, c.mouse);
            DrawList released;
            group.draw(c, released);
            check(hasCircle(released), "Circle stays visible while the glass settles");
            group.tick(.016f, 0, 0, c.mouse);
            for (bool dark : {false, true}) {
                c.darkMode = dark;
                const auto reference = drawButton();
                auto matches = [&](const GlassCmdGPU& other) {
                    return other.hdrHoverShine == reference.hdrHoverShine &&
                           other.hdrPressShine == reference.hdrPressShine &&
                           other.hdrRestingExposure == reference.hdrRestingExposure &&
                           other.hdrRestingRimStrength == reference.hdrRestingRimStrength &&
                           other.hdrMaxHeadroom == reference.hdrMaxHeadroom;
                };
                DrawList controls;
                drawGlassCloseButton(c, controls, {0,0,24,24}, true, true, 1.f);
                drawNativeGlassCapsuleBezel(c, controls, {0,0,64,24}, {});
                check(matches(controls.glassOverlay.at(0)) && matches(controls.glassOverlay.at(1)) &&
                      matches(makeGlassCmd(c, group.frame, 18, GlassVariant::Tinted)),
                      "Glass controls use the toolbar shine defaults in both appearances");
            }
            c.darkMode = false;
            auto custom = c;
            custom.hdrHoverShine = 0.f;
            custom.hdrPressShine = .13f;
            const auto overridden = makeGlassCmd(custom, group.frame, 18, GlassVariant::ControlPill);
            check(overridden.hdrHoverShine == 0.f && overridden.hdrPressShine == .13f,
                  "Explicit shine overrides take precedence");
            check(held.pressAmount == 1.f && held.hdrMaxHeadroom > toolbarGlassCeiling(held, held.hdrRestingExposure) &&
                  std::abs(held.hdrMaxHeadroom - toolbarGlassCeiling(held, 1.45f)) < .0001f,
                  "Pressed toolbar glass has EDR room above the resting rim");
            c.displayHeadroom = 1.08f;
            const auto limited = drawButton();
            check(std::abs(limited.hdrMaxHeadroom - toolbarGlassCeiling(held, 1.08f)) < .0001f,
                  "Press shine follows the display headroom");
            c.displayHeadroom = 2.f;
            c.hdrMaxHeadroom = 1.05f;
            check(drawButton().hdrMaxHeadroom == 1.05f, "Press shine respects the host limit");
            c.enableHoverHdrShine = c.enablePressHdrShine = false;
            c.hdrMaxHeadroom = c.displayHeadroom = 1.f;
            auto flat = drawButton();
            check(flat.hdrPressShine == 0 && flat.hdrHoverShine == 0 && flat.hdrRestingExposure == 1 &&
                  flat.hdrMaxHeadroom == 1, "Frosted controls respect disabled HDR");
            c.frostedToolbar = false;
            check(drawButton().toolbarSurface != 2, "Refractive controls retain their own material");
        }

        auto checkTabPressShine = [&](BrowserToolbar& tb, bool editor) {
            tb.layout(1200, 800);
            if (editor) tb.focusAddress();
            const auto p = tb.tabRect(0).center();
            ElementContext c{};
            c.vpW = 1200; c.vpH = 800; c.windowActive = true; c.displayHeadroom = 2.f;
            Renderer dummy;
            auto send = [&](InputEvent::Type type, float x, float y) {
                auto event = InputEvent::signal(type);
                event.x = x; event.y = y;
                c.mouse = {x, y};
                tb.input(event);
                tb.tick(.016f);
                DrawList dl;
                tb.draw(c, dl, dummy);
                for (auto list : {&dl.glassMain, &dl.glassOverlay})
                    for (const auto& g : *list)
                        if (g.pressAmount > 0 && g.hdrPressShine > 0) return g;
                return GlassCmdGPU{};
            };
            send(InputEvent::MouseMove, p.x, p.y);
            auto down = send(InputEvent::MouseDown, p.x, p.y);
            check(down.pressAmount == 0, "Tab and address mouse-down must never light HDR press shine");
            check(send(InputEvent::MouseMove, p.x, p.y + 28).pressAmount == 0 &&
                  send(InputEvent::MouseMove, p.x + 36, p.y + 44).pressAmount == 0,
                  "Holding or dragging a tab must not produce HDR press shine");
            check(send(InputEvent::Cancel, p.x, p.y).pressAmount == 0, "Cancelling clears the held light");
        };
        for (auto layout : {"compact", "separate"}) {
            BrowserToolbar bar;
            bar.tabLayout = layout;
            bar.tabs = {{"GitHub", "https://github.com"}, {"Apple", "https://apple.com"}};
            checkTabPressShine(bar, false);
            checkTabPressShine(bar, true);
        }

        auto checkDragWithoutShine = [&](auto& strip, BrowserToolbar& toolbar, Vec2 delta) {
            const auto start = strip.tabRect(1).center();
            auto down = InputEvent::signal(InputEvent::MouseDown);
            down.x = start.x; down.y = start.y;
            strip.input(down, toolbar);
            ElementContext pressedContext{};
            pressedContext.windowActive = true;
            pressedContext.displayHeadroom = 2.f;
            pressedContext.mouse = start;
            Renderer pressedRenderer;
            DrawList pressedFrame;
            strip.draw(pressedContext, pressedFrame, pressedRenderer, toolbar);
            for (const auto& glass : pressedFrame.glassMain)
                check(glass.pressAmount == 0 || glass.hdrPressShine == 0, "No HDR shine on tab mouse-down");
            auto move = InputEvent::signal(InputEvent::MouseMove);
            move.x = start.x + delta.x; move.y = start.y + delta.y;
            strip.input(move, toolbar);
            strip.tick(.016f);
            check(strip.dragging(), "Tab reorder entered its drag state");
            ElementContext c{};
            c.displayHeadroom = 2.f;
            c.mouse = {move.x, move.y};
            Renderer renderer;
            DrawList frame;
            strip.draw(c, frame, renderer, toolbar);
            bool shine = false;
            for (auto list : {&frame.glassMain, &frame.glassOverlay})
                for (const auto& g : *list)
                    shine |= (g.pressAmount > 0 && g.hdrPressShine > 0) ||
                             (g.hoverAmount > 0 && g.hdrHoverShine > 0);
            check(!shine, "Reordering tab strips never emits HDR pointer shine");
            strip.input(InputEvent::signal(InputEvent::Cancel), toolbar);
        };
        BrowserToolbar stripBar;
        stripBar.tabs = {{"One", "https://one.example"}, {"Two", "https://two.example"},
                         {"Three", "https://three.example"}};
        stripBar.layout(1200, 800);
        safarium::SeparateStrip strip;
        strip.layout({0, 52, 1200, safarium::SeparateStrip::kHeight}, stripBar);
        checkDragWithoutShine(strip, stripBar, {20.f, 0.f});
        safarium::VerticalRail rail;
        rail.layout({0, 0, safarium::VerticalRail::width, 800}, stripBar);
        checkDragWithoutShine(rail, stripBar, {0.f, 20.f});

        // Regression: ModalSheet plays symmetric close animation while isRendered() remains true.
        ModalSheet sheet;
        sheet.open();
        ElementContext mc{}; mc.vpW = 1200; mc.vpH = 800; mc.time = 1.0f;
        DrawList dl1, dl2, dl3;
        sheet.draw(mc, dl1);
        mc.time = 1.30f;
        sheet.draw(mc, dl1);
        sheet.dismiss();
        check(!sheet.isOpen() && sheet.isRendered(), "Dismissed ModalSheet stays rendered for close animation");
        mc.time = 1.40f;
        sheet.draw(mc, dl2);
        check(sheet.isRendered() && !dl2.uiOverlayRects.empty(), "Mid-close ModalSheet emits faded frames");
        mc.time = 1.65f;
        sheet.draw(mc, dl3);
        check(!sheet.isRendered(), "Completed ModalSheet close animation stops rendering");

        // An address popover owns its gesture until release, even when
        // content fits or the pointer crosses into the page during momentum.
        {
            BrowserToolbar panel;
            panel.tabs = {{"Journal", "https://journal.example.org"}};
            panel.drawAddressContent = [](const ElementContext&, DrawList&, Rect) {};
            panel.layout(1200, 800);
            panel.addressPanelHeight = 360;
            panel.focusAddress();
            panel.tick(.3f);
            const auto center = panel.addressPanel().center();
            using P = ScrollPhase;
            auto wheel = [&](float dy, P phase, bool inside = true) {
                auto e = InputEvent::signal(InputEvent::Scroll);
                e.x = inside ? center.x : 50.f;
                e.y = center.y;
                e.precise = phase != P::Unspecified;
                e.phase = phase;
                e.dy = dy;
                return panel.input(e);
            };
            auto y = [&] { return panel.addressPanelScrollY(); };
            check(wheel(100, P::Began) && y() < -20 && y() > -100, "Fitted panel resists a top pull");
            const float held = y();
            panel.tick(.25f);
            check(y() == held && wheel(5, P::Changed, false) && y() < held, "Trackpad owns stretch while held");
            check(wheel(0, P::Ended, false), "Release outside still returns to the panel");
            panel.tick(.08f);
            check(y() < 0 && y() > held, "Recoil animates back without snapping");
            panel.tick(.7f);
            check(y() == 0 && panel.editing(), "Panel settles without losing focus");
            check(!wheel(-50, P::Began, false) && !wheel(-50, P::Changed) && !wheel(0, P::Ended),
                  "A page gesture stays on the page when crossing the popover");
            check(wheel(-48, P::Unspecified) && y() > 0 && y() < 48, "Wheel stretches the lower edge");
            panel.tick(1.f);
            check(y() == 0, "Phase-less wheel gets an automatic release");
            panel.addressPanelHeight = 660;
            wheel(-75, P::Began);
            check(y() == 75, "In-bounds scroll follows the pointer exactly");
            wheel(-65, P::Changed);
            check(y() > 100 && y() < 140, "Only the distance beyond the lower edge stretches");
            wheel(0, P::Cancelled);
            panel.tick(1.f);
            check(y() == 100, "Cancelled overscroll settles at the bounded position");
            wheel(20, P::Began);
            wheel(0, P::Ended);
            check(wheel(-60, P::MomentumBegan, false) && y() > 100, "Momentum hits the panel edge outside its frame");
            wheel(0, P::MomentumEnded, false);
            panel.tick(1.f);
            check(y() == 100, "Momentum rebound settles at the lower edge");
            panel.input(InputEvent::signal(InputEvent::FocusLost));
            panel.input(InputEvent::signal(InputEvent::FocusGained));
            check(y() == 0, "Focus loss clears panel scrolling");
            panel.setReducedMotion(true);
            check(wheel(-140, P::Began) && y() == 100, "Reduced motion scrolls without rubber banding");
            wheel(0, P::Ended);
            auto escape = InputEvent::signal(InputEvent::KeyDown);
            escape.keyCode = KeyCode::Escape;
            panel.input(escape);
            panel.focusAddress();
            check(y() == 0, "Reopened panel starts at rest");
        }

        // Regression: Address bar panel passes dark toolbar context, translucent Liquid Glass, and wheel scroll to content.
        BrowserToolbar popBar;
        popBar.tabs = {{"GitHub", "https://github.com"}};
        popBar.addressPanelHeight = 800.f;
        popBar.layout(1200, 800);
        bool callbackSawDark = false;
        bool callbackSawScroll = false;
        popBar.drawAddressContent = [&](const ElementContext& ec, DrawList&, Rect) {
            callbackSawDark = ec.darkMode;
        };
        popBar.addressInput = [&](const InputEvent& ev, Rect) {
            if (ev.type == InputEvent::Scroll) callbackSawScroll = true;
        };
        popBar.focusAddress();
        {
            ElementContext dc{}; dc.vpW = 1200; dc.vpH = 800; dc.windowActive = true; dc.darkMode = true;
            DrawList opening, dl; Renderer dummy;
            popBar.tick(.03f);
            popBar.draw(dc, opening, dummy);
            popBar.tick(.30f);
            popBar.draw(dc, dl, dummy);
            check(callbackSawDark, "Address bar panel forwards toolbar darkMode to content callback");
            const auto priority = static_cast<uint8_t>(DrawList::OverlayLayer::Popover);
            check(!dl.glassOverlay.empty() && dl.glassOverlay.back().menuSurface == 1u &&
                  dl.overlayPriorityAtGlass(dl.glassOverlay.size() - 1) == priority &&
                  dl.glassOverlay.back().fillColor.w < .45f && dl.glassOverlay.back().blurMix == 1.f,
                  "Address bar uses a fully frosted translucent popover");
            check(!dl.glassOverlay.empty() && dl.glassOverlay.back().rimHighlightAmount > 0 &&
                  dl.glassOverlay.back().clipRect.z == 0 && dl.uiOverlayRects.empty(),
                  "The glass silhouette owns the rim and unclipped shadow without extra strokes");
            check(!opening.glassOverlay.empty() && !dl.glassOverlay.empty() &&
                  opening.glassOverlay.back().transparency > 0 && opening.glassOverlay.back().transparency < 1 &&
                  dl.glassOverlay.back().transparency == 0 && dl.glassOverlay.back().shadowAlpha > 0 &&
                  opening.glassOverlay.back().shadowAlpha == dl.glassOverlay.back().shadowAlpha,
                  "The panel and shadow fade together exactly once");
            ElementContext light = dc;
            light.darkMode = false;
            light.optRim = light.optShadow = 0;
            DrawList plain;
            popBar.draw(light, plain, dummy);
            check(!plain.glassOverlay.empty() && plain.glassOverlay.back().fillColor.x > .9f &&
                  plain.glassOverlay.back().rimHighlightAmount == 0 && plain.glassOverlay.back().shadowAlpha == 0 &&
                  plain.uiOverlayRects.empty(), "Light popover respects disabled rim and shadow");
            Rect panel = popBar.addressPanel();
            auto mv = InputEvent::signal(InputEvent::MouseMove); mv.x = panel.center().x; mv.y = panel.center().y;
            popBar.input(mv);
            auto sc = InputEvent::signal(InputEvent::Scroll); sc.x = panel.center().x; sc.y = panel.center().y; sc.dy = -24.f;
            popBar.input(sc);
            check(callbackSawScroll, "Address bar panel delivers wheel scroll to content callback");

            auto escape = InputEvent::signal(InputEvent::KeyDown);
            escape.keyCode = KeyCode::Escape;
            popBar.input(escape);
            auto panelOpacity = [&] {
                DrawList frame;
                popBar.draw(dc, frame, dummy);
                return frame.glassOverlay.empty() ? 0.f : 1.f - frame.glassOverlay.back().transparency;
            };
            popBar.tick(.08f);
            const float halfway = panelOpacity();
            check(!popBar.editing() && halfway > .4f && halfway < .6f,
                  "Address exit releases input immediately and fades over the full slide");
            popBar.focusAddress();
            check(std::abs(panelOpacity() - halfway) < .001f, "Refocus reverses in place");
            popBar.tick(.08f);
            check(panelOpacity() == 1.f, "Reversed address slide completes");
            popBar.input(escape);
            popBar.tick(.16f);
            check(panelOpacity() == 0.f, "Address exit settles");
            popBar.focusAddress();
            popBar.tick(.08f);
            check(panelOpacity() > .4f && panelOpacity() < .6f, "Address entry matches exit timing");
            popBar.setReducedMotion(true);
            check(panelOpacity() == 1.f, "Reduced motion skips the remaining address slide");
            popBar.input(escape);
            popBar.tick(.16f);
            Vec2 blankTitlebar{-1, -1};
            for (float x = 5; x < 1200; x += 5) {
                if (popBar.isEmptyTitlebar(x, 5)) {
                    blankTitlebar = {x, 5};
                    break;
                }
            }
            check(blankTitlebar.x >= 0, "Unoccupied toolbar surface can drag a closed window");
            popBar.focusAddress();
            check(!popBar.isEmptyTitlebar(blankTitlebar.x, blankTitlebar.y),
                  "Address popover receives an empty toolbar press before native window dragging");
            auto dismiss = InputEvent::signal(InputEvent::MouseDown);
            dismiss.x = blankTitlebar.x;
            dismiss.y = blankTitlebar.y;
            check(popBar.input(dismiss) && !popBar.editing(),
                  "Clicking empty toolbar space closes the address popover");
            check(popBar.isEmptyTitlebar(blankTitlebar.x, blankTitlebar.y),
                  "Toolbar window dragging resumes after dismissal");
        }

        // Regression: Tab thumbnail meaningfulness, downscaling, disk PNG persistence, and Overview card title fitting.
        {
            std::vector<uint8_t> solid(64 * 40 * 4, 255);
            lg::Image blankImg = lg::Image::fromPixels(64, 40, solid, lg::PixelFormat::PremultipliedRGBA8);
            check(!safarium::isMeaningfulThumbnailFrame(blankImg),
                  "Solid white blank frame is rejected as a thumbnail");

            // At this contrast only red crosses the luminance threshold.
            // Swapping BGRA and RGBA would invert both results.
            std::vector<uint8_t> bands(64 * 40 * 4, 255);
            for (size_t i = 0; i < bands.size() / 2; i += 4) bands[i + 2] = 235;
            auto bgra = lg::Image::fromPixels(64, 40, bands, lg::PixelFormat::PremultipliedBGRA8);
            check(safarium::isMeaningfulThumbnailFrame(bgra), "BGRA red contrast survives sparse sampling");
            auto small = safarium::downscaleThumbnail(bgra, 32);
            check(small.pixels()[0] == 235 && small.pixels()[2] == 255, "BGRA downscale preserves channels");
            for (size_t i = 0; i < bands.size(); i += 4) std::swap(bands[i], bands[i + 2]);
            bgra.update(bands, lg::PixelFormat::PremultipliedBGRA8);
            check(!safarium::isMeaningfulThumbnailFrame(bgra), "BGRA blue contrast stays below threshold");

            const int rw = 1120, rh = 700;
            std::vector<uint8_t> rich(size_t(rw) * size_t(rh) * 4u, 255);
            for (int y = 0; y < rh; ++y) {
                for (int x = 0; x < rw; ++x) {
                    size_t off = (size_t(y) * size_t(rw) + size_t(x)) * 4u;
                    bool header = y < 90;
                    bool card = x > 140 && x < 980 && y > 180 && y < 560;
                    rich[off + 0] = header ? 24 : (card ? 48 : 242);
                    rich[off + 1] = header ? 29 : (card ? 118 : 244);
                    rich[off + 2] = header ? 36 : (card ? 228 : 248);
                    rich[off + 3] = 255;
                }
            }
            lg::Image pageImg = lg::Image::fromPixels(rw, rh, rich, lg::PixelFormat::PremultipliedRGBA8);
            check(safarium::isMeaningfulThumbnailFrame(pageImg),
                  "Rendered webpage frame is accepted as a meaningful thumbnail");

            lg::Image thumb = safarium::downscaleThumbnail(pageImg, 560);
            check(thumb && thumb.width() == 560 && thumb.height() == 350,
                  "Downscaled thumbnail caps width at 560 while preserving aspect ratio");
            // Mutating source in-place must NOT mutate detached thumbnail.
            std::vector<uint8_t> wiped(size_t(rw) * size_t(rh) * 4u, 0);
            pageImg.update(wiped, lg::PixelFormat::PremultipliedRGBA8);
            check(safarium::isMeaningfulThumbnailFrame(thumb),
                  "Detached thumbnail remains immutable when source frame is overwritten");

            check(safarium::thumbnailUrlCacheKey("https://GitHub.com/org/repo#top") ==
                  safarium::thumbnailUrlCacheKey("https://github.com/org/repo"),
                  "Thumbnail URL key normalizes host case and ignores fragment");
            check(safarium::thumbnailUrlCacheKey("https://github.com/org/repo/actions/1") !=
                  safarium::thumbnailUrlCacheKey("https://github.com/org/repo/actions/2"),
                  "Distinct paths on the same host map to distinct thumbnail cache keys");

            namespace fs = std::filesystem;
            const fs::path tmpDir = fs::temp_directory_path() / "safarium_thumb_cache_test";
            std::error_code ec;
            fs::remove_all(tmpDir, ec);
            {
                safarium::TabThumbnailCache writer(tmpDir.string());
                lg::Image freshPage = lg::Image::fromPixels(rw, rh, rich, lg::PixelFormat::PremultipliedRGBA8);
                auto saved = writer.put("https://github.com/org/repo/actions", freshPage, true);
                check(bool(saved), "TabThumbnailCache::put stores valid thumbnail");
                // Attempt to overwrite with blank frame must fail and keep valid cached thumbnail intact.
                check(!writer.put("https://github.com/org/repo/actions", blankImg, true),
                      "TabThumbnailCache::put rejects blank frame overwrite");
            }
            {
                // Fresh cache simulates app restart / session restore from disk.
                safarium::TabThumbnailCache reader(tmpDir.string());
                auto restored = reader.get("https://github.com/org/repo/actions");
                check(restored && restored.width() == 560 && restored.height() == 350 &&
                      safarium::isMeaningfulThumbnailFrame(restored),
                      "Session-restored TabThumbnailCache reloads valid PNG thumbnail from disk");
                // Duplicate tab with same URL hits cache cleanly.
                auto dupRestored = reader.get("https://github.com/org/repo/actions#section");
                check(dupRestored && dupRestored.width() == 560,
                      "Duplicate URL tab resolves cached thumbnail immediately");
            }
            fs::remove_all(tmpDir, ec);

            Renderer dummy;
            const std::string longTitle = "Build Desktop Apps (macOS, Windows & Linux) - Workflow Runs";
            const float maxW = 180.f;
            const std::string fitted = safarium::fitOverviewCardTitle(dummy, longTitle, maxW);
            check(!fitted.empty() && fitted.size() < longTitle.size(),
                  "Long Overview card title is truncated");
            check(fitted.size() >= 3 && fitted.substr(fitted.size() - 3) == "\xE2\x80\xA6",
                  "Truncated Overview card title ends with UTF-8 ellipsis");
            check(dummy.measureTextWidth(fitted, 12.0f, FontWeight::Semibold) <= maxW + 0.5f,
                  "Truncated Overview card title fits strictly inside safe header width");
            check(safarium::fitOverviewCardTitle(dummy, "GitHub", 180.f) == "GitHub",
                  "Short Overview card title is preserved unchanged");
        }
    }
    return failures != 0;
}
