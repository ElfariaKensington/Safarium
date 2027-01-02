#include "../resources/fonts/ui_fonts.hpp"
#include "site_permission.hpp"
#include "youtube_theater.hpp"
#include "dialog_motion_cases.hpp"
#include "welcome_cases.hpp"
#include "sf_icons.hpp"
#include "trackpad_replay_cases.hpp"
#include "overlay_chrome.hpp"
#include "default_toolbar_reflection.hpp"
#include "video_overlay_cases.hpp"
#include "reader_mode.hpp"
#include "reader_menu_button.hpp"
#include "pip_overlay_cases.hpp"
#include "page_translate_cases.hpp"
#include "swipe_navigation_cases.hpp"
#include "page_pinch_cases.hpp"
#include "pull_refresh_cases.hpp"
#include "refresh_interruption_cases.hpp"
#include "elastic_scroll_cases.hpp"
#include "bookmark_sidebar.hpp"
#include "distraction_dust_cases.hpp"
#include "website_data_cases.hpp"
#include "browser_toolbar.hpp"
#include "browser_backdrop.hpp"
#include "fullscreen_zoom.hpp"
#include "settings_ui_state.hpp"
#include "download_popover.hpp"
#include "toolbar_menu_style.hpp"
#include "tab_thumbnail_cache.hpp"
#include "separate_strip.hpp"
#include "vertical_rail.hpp"
#include "safarium_metrics.hpp"
#include "sheet_actions.hpp"
#include "sticky_scroll_opt.hpp"
#include "tab_drop_window.hpp"
#include "tab_reorder_cases.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <random>

int main(int argc, char** argv) {
    safarium::configureUI();
    runWelcomeTests(argc > 1 ? std::filesystem::path(argv[1]) : safarium::BrowserSettingsStore::componentsDir().parent_path());
    runPagePinchTests();
    runPullRefreshTests();
    runRefreshInterruptionTests();
    runElasticScrollTests();
    runDistractionDustTests();
    runTrackpadReplayTests();
    runVideoOverlayTests();
    runPipOverlayTests();
    runPageTranslateTests();
    runWebsiteDataTests();
    runDialogMotionTests();
    runSwipeNavigationTests();
    using namespace lg;
    using safarium::BrowserTab;
    using safarium::BrowserToolbar;
    using safarium::DownloadPopover;
    BrowserToolbar bar;
    bar.canGoBack = false;
    int failures = 0;
    auto check = [&](bool good, const char* what) {
        if (!good) { ++failures; std::cerr << what << '\n'; }
    };
    auto shineOnPillRim = [](const GlassCmdGPU& glass) {
        const auto& s = glass.shapes[0];
        const float halfWidth = s.hx * s.scale * s.stretchX;
        const float radius = s.hy * s.scale * s.stretchY;
        // A horizontal capsule's rim is one radius from its center segment.
        const float dx = std::max(0.f, std::abs(glass.pointerX - s.cx) - (halfWidth - radius));
        return std::abs(std::hypot(dx, glass.pointerY - s.cy) - radius) < .01f;
    };
    checkTabReorderMotion(check);
    {
        using safarium::youtube::rememberTheaterMode;
        check(rememberTheaterMode("https://www.youtube.com/watch?v=test", false) &&
              rememberTheaterMode("https://youtube.com/", false) &&
              !rememberTheaterMode("https://www.youtube.com/", true) &&
              !rememberTheaterMode("https://www.youtube.com.example.org/", false) &&
              !rememberTheaterMode("https://www.youtube.com@other.example.org/", false) &&
              !rememberTheaterMode("http://www.youtube.com/", false),
              "Theater preference must be scoped to regular HTTPS YouTube pages");
    }
    {
        safarium::StickyHeaderScrollState s;
        s.hasNativeChildView = true;
        s.hasFullWidthOpaqueStickyHeader = true;
        s.stickyHeaderSettled = true;
        check(safarium::shouldSkipStickyHeaderScrollRedraw(s), "Settled full-width opaque sticky header skips scroll redraw");
        auto unstick = s; unstick.hasFullWidthOpaqueStickyHeader = false;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(unstick), "Unstuck or non-full-width header resumes scroll redraw");
        auto transition = s; transition.stickyHeaderSettled = false;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(transition), "Stick/unstick transition frame must still redraw once");
        auto osr = s; osr.hasNativeChildView = false;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(osr), "OSR mode never skips scroll redraw");
        auto pinch = s; pinch.pinching = true;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(pinch), "Pinch gesture never skips scroll redraw");
        auto elastic = s; elastic.elasticActive = true;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(elastic), "Elastic overscroll never skips scroll redraw");
        auto pull = s; pull.pullRefreshActive = true;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(pull), "Pull-to-refresh never skips scroll redraw");
        auto zoom = s; zoom.scaleUnchanged = false;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(zoom), "Scale change never skips scroll redraw");
        auto horiz = s; horiz.xUnchanged = false;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(horiz), "Horizontal scroll never skips scroll redraw");
        auto resize = s; resize.heightUnchanged = false;
        check(!safarium::shouldSkipStickyHeaderScrollRedraw(resize), "Viewport resize never skips scroll redraw");
    }
    {
        auto mask = [](const char* name) {
            std::vector<uint8_t> alpha;
            int w, h;
            sficons::rasterizeSymbol(name, 18, 2, alpha, w, h);
            return alpha;
        };
        const auto fallback = mask("missing.symbol");
        for (auto name : {"square.grid.2x2","house","clock.arrow.circlepath","textformat.size","ladybug"}) {
            const auto icon = mask(name);
            check(icon != fallback && std::count_if(icon.begin(), icon.end(), [](auto a) { return a > 128; }) > 40,
                  "Toolbar customization needs distinct, visible artwork");
        }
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
        // Verify hover-revealed left/right scroll arrow capsules and smooth step easing.
        recent.scrollImmediate(-100);
        recent.layout({12, 100, 218, 98}, 90, 8);
        check(recent.offset == 0 && !recent.canScrollLeft() && recent.canScrollRight(),
              "Shelf starts at offset 0 with only right scroll arrow available");
        recent.tick(0.2f, true, true);
        check(recent.hoverAlpha == 1.f && recent.hitArrow(recent.rightArrowRect.center()) == 1 &&
              recent.hitArrow(recent.leftArrowRect.center()) == 0,
              "Hovered shelf exposes right arrow and hides left arrow at start");
        recent.stepBy(recent.stepSize);
        recent.tick(0.05f, true, false);
        check(recent.offset > 0 && recent.offset < recent.limit,
              "Stepping shelf arrow animates scroll offset smoothly");
        recent.tick(0.5f, true, true);
        check(recent.offset == recent.limit && recent.canScrollLeft() && !recent.canScrollRight() &&
              recent.hitArrow(recent.leftArrowRect.center()) == -1 &&
              recent.hitArrow(recent.rightArrowRect.center()) == 0,
              "Shelf reaches end with left arrow active and right arrow hidden");
        recent.tick(0.2f, false, true);
        check(recent.hoverAlpha == 0.f && recent.hitArrow(recent.leftArrowRect.center()) == 0,
              "Leaving shelf hides scroll arrows");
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
            auto send = [&](InputEvent::Type type, Vec2 pt) {
                event.type = type;
                event.x = pt.x; event.y = pt.y;
                ctx.mouse = pt;
                sheet.input(event);
                frame.clear();
                sheet.draw(ctx, frame, renderer);
                return frame.glassOverlay.at(frame.glassOverlay.size() - (narrow ? 2 : 1));
            };
            send(InputEvent::MouseDown, target);
            auto edge = send(InputEvent::MouseMove, target + Vec2{0, 48});
            auto farDrag = send(InputEvent::MouseMove, target + Vec2{100, 80});
            check(edge.pressAmount > 0 && farDrag.pressAmount > 0 && edge.pointerX == target.x &&
                  edge.pointerY > target.y && shineOnPillRim(edge) && shineOnPillRim(farDrag) &&
                  farDrag.pointerX > edge.pointerX && farDrag.pointerY > target.y,
                  "Permission sheet shine follows the captured drag around the button rim");
            auto released = send(InputEvent::MouseUp, target + Vec2{100, 80});
            check(released.pressAmount == 0 && sheet.isRendered(), "Outside release neither lights nor accepts");
            send(InputEvent::MouseDown, target);
            send(InputEvent::MouseMove, target + Vec2{0, 60});
            auto back = send(InputEvent::MouseMove, target + Vec2{4, 2});
            check(back.pointerX == target.x + 4 && back.pointerY == target.y + 2, "Captured shine resumes inside");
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
        BackdropUniforms backdrop{};
        safarium::configureBrowserBackdrop(backdrop, false, 0.f, 6.f);
        const auto covered = backdrop.time;
        safarium::configureBrowserBackdrop(backdrop, false, 0.f, 8.f);
        check(backdrop.time == covered, "An opaque page should stop the hidden wallpaper clock");
        safarium::configureBrowserBackdrop(backdrop, true, 1.f, 10.f);
        check(backdrop.time == 0.f, "Native window blur should let the browser sleep");
    }
    for (bool dark : {false, true}) {
        ModalSheet sheet;
        ElementContext ctx{};
        ctx.vpW = 800; ctx.vpH = 600; ctx.darkMode = dark;
        DrawList out;
        sheet.open();
        safarium::drawBrowserSheet(sheet, ctx, out);
        ctx.time += 1.f;
        out.clear();
        safarium::drawBrowserSheet(sheet, ctx, out);
        check(!out.glassOverlay.empty() && out.glassOverlay.front().rimHighlightAmount == 0.f &&
              out.glassOverlay.front().hdrRestingRimStrength == 0.f &&
              out.glassOverlay.front().hdrRestingSheenOpacity == 0.f,
              "History and import panels should have no bright outline");
        check(!out.uiOverlayRects.empty() && out.uiOverlayRects.front().fillColor.w > 0.f &&
              out.uiOverlayRects.front().fillColor.w < (dark ? .30f : .12f),
              "The sheet should dim the page gently");
    }
    for (bool importing : {false, true}) {
        safarium::SheetActions buttons(importing ? "Open System Settings" : "?", importing ? "Import" : "Clear History");
        ElementContext ctx{};
        ctx.vpW = 800; ctx.vpH = 600; ctx.windowActive = true;
        DrawList out;
        int accepted = 0, cancelled = 0;
        buttons.primary.config.onClick = [&] { ++accepted; };
        buttons.cancel.config.onClick = [&] { ++cancelled; };
        auto draw = [&](bool enabled = true) {
            out.clear();
            buttons.draw(ctx, out, {100, 100, 424, 200}, importing ? 0 : 26, importing ? 78 : 116, enabled);
            return out.glassOverlay.back().shapes[0];
        };
        auto pointer = [&](InputEvent::Type type, Vec2 point) {
            ctx.mouse = point;
            auto event = InputEvent::signal(type);
            event.x = point.x; event.y = point.y;
            buttons.input(event);
            for (int i = 0; i < 10; ++i) buttons.tick(1.f / 120, false);
        };
        auto rest = draw();
        auto center = buttons.primary.frame.center();
        pointer(InputEvent::MouseDown, center);
        pointer(InputEvent::MouseMove, center + Vec2{28, 0});
        auto held = draw();
        check(held.cx > rest.cx && held.stretchX == rest.stretchX && held.stretchY == rest.stretchY &&
              std::abs(held.scale - rest.scale) < .001f &&
              out.glassOverlay.back().pressAmount > 0, "Glass sheet action follows the held pointer");
        pointer(InputEvent::MouseUp, buttons.cancel.frame.center());
        check(!accepted && !cancelled, "Dragging between actions cancels both");
        for (int i = 0; i < 120; ++i) buttons.tick(1.f / 120, false);
        auto released = draw();
        check(std::abs(released.cx - rest.cx) < .01f && std::abs(released.stretchX - 1.f) < .001f,
              "Glass sheet action returns to rest");
        pointer(InputEvent::MouseDown, center);
        pointer(InputEvent::FocusLost, center);
        pointer(InputEvent::MouseUp, center);
        check(!accepted, "Losing focus cancels the pending action");
        pointer(InputEvent::MouseDown, center);
        pointer(InputEvent::MouseUp, center);
        draw(false);
        pointer(InputEvent::MouseDown, center);
        pointer(InputEvent::MouseUp, center);
        check(accepted == 1, "Enabled glass action fires once and disabled action ignores clicks");
    }
    {
        using safarium::DefaultToolbarReflection;
        auto transition = [&](int hz) {
            DefaultToolbarReflection reflection;
            Vec4 top, fill;
            auto draw = [&](int tick, bool dark) {
                top = Vec4::hex(dark ? 0 : 0xffffff);
                reflection.update(float(tick) / hz, top);
                fill = reflection.fill();
            };
            draw(0, false);
            check(top.x == 1, "Default starts at the page color");
            draw(1, true);
            check(top.x > .8f && top.x < 1 && fill.w > .81f && fill.w < .84f,
                  "Default eases brightness and opacity together");
            for (int i = 2; i <= hz/10; ++i) draw(i, true);
            const float after100ms = top.x;
            draw(hz/10 + 1, false);
            check(std::abs(top.x - after100ms) < .2f, "Scroll reversal stays continuous");
            for (int i = hz/10 + 2; i <= hz/2; ++i) draw(i, false);
            check(top.x > .999f, "Default returns to the original tint at rest");
            reflection.reset();
            draw(hz/2 + 1, true);
            check(!top.x && fill.w == .84f,
                  "Returning from Glass starts fresh with the current colors");
            reflection.update(float(hz/2 + 2) / hz, top);
            check(!reflection.animating(), "A settled color should let the display sleep");
            reflection.reset();
            check(!reflection.animating(), "Switching toolbar modes should end reflection work");
            return after100ms;
        };
        // A changing video near the contrast threshold must not toggle
        // toolbar ink or snap the color on a zoom change.
        DefaultToolbarReflection video;
        auto sample = [&](float time, float gray) {
            Vec4 color{gray, gray, gray, 1.f};
            video.update(time, color);
            return color.x;
        };
        video.beginDocument(1);
        sample(0, .6f);
        for (int i = 1; i <= 40; ++i) {
            video.beginDocument(1);
            sample(i * .05f, i % 2 ? .47f : .52f);
            check(!video.dark() && video.fill().w < .82f, "Small video luminance changes preserve toolbar contrast");
        }
        check(sample(3.f, 0.f) > .25f, "A paint arriving after idle still fades");
        for (int i = 1; i <= 20; ++i) sample(3.f + i / 60.f, 0.f);
        check(video.dark(), "Sustained dark content changes the toolbar contrast");
        video.beginDocument(2);
        check(sample(4.f, 1.f) == 1.f && !video.dark(), "A different page starts with its own tint");
        const float at60 = transition(60), at120 = transition(120);
        check(at60 > .1f && at60 < .3f && std::abs(at60 - at120) < .0001f,
              "Default reflection timing is independent of display refresh rate");

        // Safari 27.3 toolbar ink polarity & accent-collision tint rules.
        using safarium::toolbarUsesDarkAppearance;
        using safarium::toolbarTintCollidesWithAccent;
        using safarium::resolveSafariToolbarTint;
        using safarium::ToolbarTintInput;
        for (uint32_t darkHex : {0x787878u, 0x0077f0u, 0x0066ccu, 0x00a854u, 0xe02424u, 0x7700f0u, 0x1d1d1fu})
            check(toolbarUsesDarkAppearance(Vec4::hex(darkHex)), "Dark/mid-chroma toolbar color uses white ink");
        for (uint32_t lightHex : {0x828282u, 0x3399ffu, 0x55aaffu, 0xff6600u, 0xf57c00u, 0xffd400u, 0xf5f5f7u, 0xffffffu})
            check(!toolbarUsesDarkAppearance(Vec4::hex(lightHex)), "Light toolbar color uses black ink");

        const Vec4 blueAccent = Vec4::hex(0x007aff);
        for (uint32_t dropHex : {0x007affu, 0x0088ffu, 0x0077f0u, 0x0070eeu, 0x006ce0u,
                                 0x1a73e8u, 0x0099ffu, 0x00aaffu, 0x00bbffu, 0x3399ffu, 0x4499ffu})
            check(toolbarTintCollidesWithAccent(Vec4::hex(dropHex), blueAccent),
                  "Safari suppresses tints colliding with macOS Blue accent");
        for (uint32_t keepHex : {0x0066ccu, 0x55aaffu, 0x66a3ffu, 0x0055aau, 0x003399u, 0x00b8d4u,
                                 0x008080u, 0x7700f0u, 0xff0000u, 0x00a854u, 0xff6600u, 0x808080u})
            check(!toolbarTintCollidesWithAccent(Vec4::hex(keepHex), blueAccent),
                  "Safari keeps non-colliding toolbar tints");
        check(!toolbarTintCollidesWithAccent(Vec4::hex(0x0077f0), Vec4::hex(0x8e8e93)),
              "Graphite system accent does not suppress chromatic tints");

        // ipsw.me: fixed #0077f0 navbar on white body drops to white toolbar with black ink.
        {
            ToolbarTintInput ipsw{};
            ipsw.hasPageBackground = true;
            ipsw.pageBackground = Vec4::hex(0xffffff);
            ipsw.hasFixedHeader = true;
            ipsw.fixedHeaderColor = Vec4::hex(0x0077f0, 1.f);
            const auto d = resolveSafariToolbarTint(ipsw);
            check(!d.usesFixedHeader && !d.darkAppearance && d.color.x > .99f && d.color.y > .99f && d.color.z > .99f,
                  "ipsw.me colliding fixed blue bar falls back to white body with black ink");
        }
        // Solid colliding body color falls back to neutral system appearance.
        {
            ToolbarTintInput blueBody{};
            blueBody.hasPageBackground = true;
            blueBody.pageBackground = Vec4::hex(0x0077f0);
            const auto d = resolveSafariToolbarTint(blueBody);
            check(!d.usesFixedHeader && !d.darkAppearance && d.color.x > .99f && d.color.y > .99f && d.color.z > .99f,
                  "Colliding body color falls back to neutral light toolbar");
        }
        // Darker blue fixed navbar (#0066cc) keeps tint with white ink.
        {
            ToolbarTintInput medBlue{};
            medBlue.hasPageBackground = true;
            medBlue.pageBackground = Vec4::hex(0xffffff);
            medBlue.hasFixedHeader = true;
            medBlue.fixedHeaderColor = Vec4::hex(0x0066cc, 1.f);
            const auto d = resolveSafariToolbarTint(medBlue);
            check(d.usesFixedHeader && d.darkAppearance && d.color.z > .75f && d.color.x < .05f,
                  "Non-colliding #0066cc fixed bar tints toolbar with white ink");
        }
        // Translucent fixed navbar (< 0.75 alpha) blends over body background.
        {
            ToolbarTintInput alphaBar{};
            alphaBar.hasPageBackground = true;
            alphaBar.pageBackground = Vec4::hex(0xffffff);
            alphaBar.hasFixedHeader = true;
            alphaBar.fixedHeaderColor = Vec4::rgba(18.f/255.f, 52.f/255.f, 86.f/255.f, 0.5f);
            const auto d = resolveSafariToolbarTint(alphaBar);
            check(d.usesFixedHeader && !d.darkAppearance && std::abs(d.color.x - .535f) < .02f,
                  "Translucent fixed bar blends over body canvas");
        }
        // showColorInTabBar = false always returns neutral system chrome.
        {
            ToolbarTintInput off{};
            off.showColorInTabBar = false;
            off.systemDarkMode = false;
            off.hasPageBackground = true;
            off.pageBackground = Vec4::hex(0x030303);
            const auto d = resolveSafariToolbarTint(off);
            check(!d.usesFixedHeader && !d.darkAppearance && d.color.x > .99f,
                  "Disabling showColorInCompactTabBar keeps neutral system toolbar");
        }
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

        // Tab drop zoom easing and geometry checks (reference 0.265s ease-out curve).
        check(safarium::tabDropZoomEase(-0.2f) == 0.f && safarium::tabDropZoomEase(0.f) == 0.f,
              "Tab drop zoom ease clamps lower endpoint to 0");
        check(safarium::tabDropZoomEase(1.f) == 1.f && safarium::tabDropZoomEase(1.5f) == 1.f,
              "Tab drop zoom ease clamps upper endpoint to 1");
        check(safarium::tabDropZoomEase(0.5f) > 0.5f,
              "Tab drop zoom ease is front-loaded (ease-out)");
        float prevEase = 0.f;
        bool monotonic = true;
        for (int step = 1; step <= 20; ++step) {
            const float curEase = safarium::tabDropZoomEase(float(step) / 20.f);
            if (curEase < prevEase - 1e-5f) monotonic = false;
            prevEase = curEase;
        }
        check(monotonic, "Tab drop zoom ease is monotonically increasing");

        const lg::Rect preview{600, 200, 160, 100};
        const lg::Rect endWin{100, 120, 1200, 800};
        const lg::Rect zStart = safarium::tabDropZoomRect(preview, endWin, 0.f);
        const lg::Rect zMid = safarium::tabDropZoomRect(preview, endWin, 0.5f);
        const lg::Rect zEnd = safarium::tabDropZoomRect(preview, endWin, 1.f);
        const float targetAspect = endWin.w / endWin.h;
        check(std::fabs(zStart.center().x - preview.center().x) < 0.1f &&
              std::fabs(zStart.center().y - preview.center().y) < 0.1f,
              "Tab drop zoom starts centered on the dragged preview card");
        check(std::fabs((zStart.w / zStart.h) - targetAspect) < 0.001f &&
              std::fabs((zMid.w / zMid.h) - targetAspect) < 0.001f,
              "Tab drop zoom preserves target window aspect ratio throughout");
        check(std::fabs(zEnd.x - endWin.x) < 0.01f && std::fabs(zEnd.y - endWin.y) < 0.01f &&
              std::fabs(zEnd.w - endWin.w) < 0.01f && std::fabs(zEnd.h - endWin.h) < 0.01f,
              "Tab drop zoom lands exactly on target window frame");
        const lg::Rect zFallback = safarium::tabDropZoomRect({500, 300, 0, 0}, endWin, 0.f);
        check(std::fabs(zFallback.center().x - 500.f) < 0.1f &&
              std::fabs(zFallback.center().y - 300.f) < 0.1f &&
              zFallback.w >= endWin.w * 0.12f - 0.1f,
              "Empty preview rect falls back to default preview dimensions centered on pointer");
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
        auto countProgressSlices = [](const DrawList& dl) {
            int slices = 0;
            for (const auto& r : dl.uiMainRects) {
                if (std::abs(r.h - 0.5f) < 0.01f && r.fillColor.z > 0.7f && r.fillColor.w > 0.05f) ++slices;
            }
            return slices;
        };
        Renderer renderer;
        for (const char* layoutMode : {"compact", "separate"}) {
            progress.tabLayout = layoutMode;
            progress.tabs = {{"Example", "https://example.org/", {}}};
            progress.selected = 0;
            progress.layout(900, 52);
            progress.updateLoadingProgress(2, .62f, true, "https://example.org/");
            progress.tick(.20f);
            ElementContext ctx{};
            ctx.windowActive = true;
            DrawList dlNotEditing;
            progress.draw(ctx, dlNotEditing, renderer);
            check(countProgressSlices(dlNotEditing) == 5,
                  "Loading progress bar renders while not editing");
            progress.focusAddress();
            progress.tick(.25f);
            DrawList dlEditing;
            progress.draw(ctx, dlEditing, renderer);
            check(progress.editing() && countProgressSlices(dlEditing) == 0,
                  "Loading progress bar hides while editing");
            InputEvent esc{};
            esc.type = InputEvent::KeyDown;
            esc.keyCode = KeyCode::Escape;
            progress.input(esc);
            progress.tick(.25f);
            DrawList dlAfterEdit;
            progress.draw(ctx, dlAfterEdit, renderer);
            check(!progress.editing() && countProgressSlices(dlAfterEdit) == 5,
                  "Loading progress bar reappears when editing ends while still loading");
        }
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
    {
        // Original Safari 27 rules for reflecting search terms and magnifying glass icon
        using safarium::SearchEngineId;
        BrowserToolbar searchBar;
        searchBar.searchEngine = SearchEngineId::Google;
        const BrowserTab googleSearch{"da - Google Search", "https://www.google.com/search?q=da&udm=2"};
        const BrowserTab googleMulti{"dwd waffle - Google Search", "https://www.google.co.uk/search?q=dwd+waffle&hl=en"};
        const BrowserTab googleCpp{"c++ std::string - Google Search", "https://www.google.com/search?q=c%2B%2B+std%3A%3Astring"};
        const BrowserTab googleSpoofDot{"apple.com - Google Search", "https://www.google.com/search?q=apple.com"};
        const BrowserTab googleSpoofNum{"3.14 - Google Search", "https://www.google.com/search?q=what+is+3.14"};
        const BrowserTab googleSpoofScheme{"foo:bar - Google Search", "https://www.google.com/search?q=foo:bar"};
        const BrowserTab ddgSearch{"da at DuckDuckGo", "https://duckduckgo.com/?q=da&ia=web"};
        const BrowserTab bingImages{"da - Bing", "https://www.bing.com/images/search?q=da"};
        check(searchBar.displayAddress(googleSearch) == "da", "Default search engine reflects query");
        check(searchBar.displayAddress(googleMulti) == "dwd waffle", "Regional Google search decodes plus-spaces");
        check(searchBar.displayAddress(googleCpp) == "c++ std::string", "Colon after space is allowed in search terms");
        check(searchBar.displayAddress(googleSpoofDot) == "google.com", "Dot-containing query falls back to domain");
        check(searchBar.displayAddress(googleSpoofNum) == "google.com", "Any dot in query falls back to domain");
        check(searchBar.displayAddress(googleSpoofScheme) == "google.com", "Scheme-like colon falls back to domain");
        check(searchBar.displayAddress(ddgSearch) == "duckduckgo.com", "Non-default search engine keeps domain");
        check(searchBar.displayAddress(bingImages) == "bing.com", "Non-default Bing search keeps domain");
        searchBar.showFullWebsiteAddress = true;
        check(searchBar.displayAddress(googleSearch) == googleSearch.address, "Full address disables search term reflection");
        searchBar.showFullWebsiteAddress = false;
        searchBar.searchEngine = SearchEngineId::DuckDuckGo;
        check(searchBar.displayAddress(ddgSearch) == "da" && searchBar.displayAddress(googleSearch) == "google.com",
              "Switching default search engine switches reflected search terms");
        searchBar.searchEngine = SearchEngineId::Bing;
        check(searchBar.displayAddress(bingImages) == "da", "Bing vertical search reflects query when default");

        // Verify magnifying glass replaces favicon on active search tab (Compact, Separate, Vertical),
        // while inactive tabs keep their site favicon and page title.
        for (auto mode : {"compact", "separate", "vertical"}) {
            BrowserToolbar tb;
            tb.tabLayout = mode;
            tb.searchEngine = SearchEngineId::Google;
            bool drewSearchFavicon = false;
            bool drewOtherFavicon = false;
            BrowserTab inactiveTab{"dwd - Google Search", "https://www.google.com/search?q=dwd"};
            inactiveTab.favicon = [&](const ElementContext&, DrawList&, Rect, float) { drewOtherFavicon = true; };
            BrowserTab activeTab{"da - Google Search", "https://www.google.com/search?q=da"};
            activeTab.favicon = [&](const ElementContext&, DrawList&, Rect, float) { drewSearchFavicon = true; };
            tb.tabs = {inactiveTab, activeTab};
            tb.selected = 1;
            tb.layout(1060, 640);
            ElementContext ctx{};
            ctx.windowActive = true;
            Renderer renderer;
            DrawList frame;
            tb.draw(ctx, frame, renderer);
            auto hasText = [&](std::string_view s) {
                return std::any_of(frame.texts.begin(), frame.texts.end(), [&](const auto& t) { return t.text == s; });
            };
            check(hasText("da") && hasText("sf:magnifyingglass"),
                  "Active search address bar shows query and magnifying glass");
            check(!drewSearchFavicon, "Active search address bar hides site favicon");
            if (std::string_view(mode) == "compact") {
                check(drewOtherFavicon && hasText("dwd - Google Search"),
                      "Inactive compact search tab keeps page title and site favicon");
            }
            tb.focusAddress();
            check(tb.addressEditorText() == "da",
                  "Focusing reflected search address bar edits search query");
        }
    }
    for (auto mode : {"compact", "separate", "vertical"}) {
        BrowserToolbar field;
        field.tabLayout = mode;
        field.tabs = {{"Local", "file:///folder/" + std::string(180, 'x') + ".html"}};
        field.layout(1060, 640);
        ElementContext ctx{};
        ctx.windowActive = true;
        Renderer renderer;
        auto draw = [&] {
            for (int i = 0; i < 30; ++i) field.tick(1.f / 60);
            DrawList frame;
            field.draw(ctx, frame, renderer);
            return frame;
        };
        const auto resting = draw();
        float opacity = 1.f;
        bool compass = false;
        for (const auto& label : resting.texts) {
            if (label.text == "sf:safari") compass = true;
            if (!label.text.starts_with("file:///")) continue;
            check(label.clipRect.z > 0 && label.color.w < opacity && !label.text.ends_with("…"),
                  "An overflowing address fades within its clip without an ellipsis");
            opacity = label.color.w;
        }
        check(opacity < .08f && (field.tabLayout != "compact" || compass),
              "Long local paths fade and the compact tab uses the compass");
        field.tabs[0].address = "https://example.test/selected";
        field.focusAddress();
        const auto focused = draw();
        float x = 0;
        for (const auto& label : focused.texts)
            if (label.text == field.addressEditorText()) x = label.x + 18;
        check(x > 18, "The editor draws a selected address");
        std::string dragged;
        field.onDragAddressText = [&](const std::string& text) { dragged = text; return true; };
        auto mouse = [&](auto type, float delta) {
            auto event = InputEvent::signal(type);
            event.x = x + delta;
            event.y = field.tabRect(0).center().y;
            event.clickCount = 1;
            field.input(event);
        };
        mouse(InputEvent::MouseDown, 0);
        mouse(InputEvent::MouseMove, 2);
        check(field.addressHasSelection() && dragged.empty(), "Small motion preserves the pending selection");
        mouse(InputEvent::MouseMove, 12);
        check(dragged == field.tabs[0].address && field.addressHasSelection(),
              "Dragging selected text exports the full selection without editing the address");
        mouse(InputEvent::MouseDown, 0);
        mouse(InputEvent::MouseUp, 0);
        check(!field.addressHasSelection() && field.addressCaretByte() > 0, "A click still places the caret");
        field.setAddressCompletion("prefix café", 7);
        draw();
        const auto left = Vec2{field.tabRect(0).x + 2, field.tabRect(0).center().y};
        check(field.dropAddressText(left, "café", true, false) && field.addressEditorText() == "caféprefix ",
              "A local move preserves UTF-8 characters");
        draw();
        check(field.dropAddressText(left, "café", true, true) && field.addressEditorText() == "cafécaféprefix ",
              "Option copies selected text");
    }
    for (auto mode : {"compact", "separate", "vertical"}) {
        BrowserToolbar chrome;
        safarium::ToolbarCustomizationStore store(false, false);
        chrome.customization = &store;
        chrome.tabLayout = mode;
        chrome.tabs.resize(4);
        chrome.tabs[0].address = "https://example.test/";
        bool drewFavicon = false;
        chrome.tabs[0].favicon = [&](const ElementContext&, DrawList&, Rect, float) { drewFavicon = true; };
        chrome.extensions.buttons.resize(3);
        chrome.setTranslateState(true, false);
        chrome.layout(900, 600);
        for (int i = 0; i < 30; ++i) chrome.tick(1.f / 60.f);
        const auto field = chrome.tabRect(0);
        check(field.x - chrome.extensions.frame.right() >= 10.f,
              "The address field must clear neighboring extension glass");
        DrawList frame;
        Renderer renderer;
        ElementContext ctx{};
        ctx.windowActive = true;
        chrome.draw(ctx, frame, renderer);
        const bool compact = chrome.tabLayout == "compact";
        const float pageX = compact ? field.right() - 20 : field.x + 20;
        std::vector<float> bars;
        float pageAlpha = -1.f;
        for (const auto& rect : frame.uiMainRects)
            if (std::abs(rect.x - (pageX - 6.0f)) < .01f && std::abs(rect.h - 1.0f) < .01f) {
                bars.push_back(rect.w);
                pageAlpha = rect.fillColor.w;
            }
        check(bars.size() == 3 && bars[0] == bars[1] && bars[1] > bars[2],
              "Page Menu has two equal strokes and a short final stroke on the correct side");
        check(std::any_of(frame.texts.begin(), frame.texts.end(), [](const auto& text) {
            return text.text == "sf:arrow.clockwise";
        }) == !compact, "Only Separate and Vertical keep Reload visible before hover");
        check(drewFavicon == compact,
              "Separate and Vertical omit the site favicon from the resting address bar");
        check(std::none_of(frame.texts.begin(), frame.texts.end(), [](const auto& text) {
            return text.text == "sf:globe";
        }) || compact, "Separate and Vertical never draw a fallback globe next to a webpage domain");
        if (!compact) {
            float domainX = -1.f, reloadAlpha = -1.f, translateAlpha = -1.f;
            for (const auto& text : frame.texts) {
                if (text.text == "example.test") domainX = text.x;
                if (text.text == "sf:arrow.clockwise") reloadAlpha = text.color.w;
                if (text.text == "sf:translate") translateAlpha = text.color.w;
            }
            const float expectedX = field.center().x - renderer.measureTextWidth("example.test", 13, FontWeight::Regular) * .5f;
            check(domainX > 0 && std::abs(domainX - expectedX) < .5f,
                  "Standalone address bar centers the domain without a leading icon slot");
            check(pageAlpha > 0 && std::abs(reloadAlpha - pageAlpha) < .01f && std::abs(translateAlpha - pageAlpha) < .01f,
                  "Standalone Page Menu, Translate, and Reload share matching resting opacity");
            // Active frosted standalone address bar must match toolbar capsule glass (toolbarSurface == 2)
            // so light-page HDR reflection matches adjacent buttons, while inactive light keeps gray fill.
            DrawList frostedActive, frostedInactive;
            ElementContext fc{};
            fc.windowActive = true;
            fc.frostedToolbar = true;
            fc.displayHeadroom = 4.f;
            chrome.draw(fc, frostedActive, renderer);
            const bool hasToolbarSurface2 = std::any_of(frostedActive.glassMain.begin(), frostedActive.glassMain.end(),
                [&](const auto& g) {
                    return g.shapeCount && std::abs(g.shapes[0].cx - field.center().x) < 1.f && g.toolbarSurface == 2u;
                });
            check(hasToolbarSurface2, "Active frosted standalone address bar uses toolbar capsule HDR glass");
            fc.windowActive = false;
            chrome.input(InputEvent::signal(InputEvent::FocusLost));
            chrome.draw(fc, frostedInactive, renderer);
            const bool hasGrayInactiveFill = std::any_of(frostedInactive.uiMainRects.begin(), frostedInactive.uiMainRects.end(),
                [&](const auto& r) {
                    return std::abs(r.w - (field.w - .5f)) < 1.f && r.fillColor.x < .95f && r.fillColor.w >= .4f;
                });
            check(hasGrayInactiveFill, "Inactive light standalone address bar keeps neutral gray fill instead of hollow white");
        }
    }
    {
        BrowserToolbar bar;
        bar.tabLayout = "separate";
        bar.tabs = {{"chromiumembedded/cef: Chromium Embedded Framework (CEF). A simple framework for embedding Chromium",
                     "https://github.com/chromiumembedded/cef"}, {"Start Page", {}}};
        bar.layout(1029, 1190);
        safarium::SeparateStrip strip;
        strip.layout({0, 52, 1029, 38}, bar);
        Renderer renderer;
        auto event = [&](InputEvent::Type type, float dx) {
            auto e = InputEvent::signal(type);
            e.x = 250 + dx;
            e.y = 68;
            strip.input(e, bar);
        };
        auto checkTitle = [&](bool held) {
            DrawList dl;
            strip.draw(ElementContext{}, dl, renderer, bar);
            const auto r = strip.tabRect(0).inset(2.5f, 3.f);
            const auto label = std::find_if(dl.texts.begin(), dl.texts.end(), [](const auto& t) {
                return t.text.starts_with("chromiumembedded");
            });
            check(label != dl.texts.end() && label->tier == (held ? 2 : 1) &&
                  label->clipRect.x >= r.x && label->clipRect.x + label->clipRect.z <= r.right() &&
                  label->x >= r.x && label->x + label->drawScale *
                      renderer.measureTextWidth(label->text, label->sizePt, label->weight) <= r.right(),
                  "Long titles must fit inside the lifted glass, including during landing");
        };
        event(InputEvent::MouseDown, 0);
        event(InputEvent::MouseMove, 16);
        strip.tick(.05f);
        checkTitle(true);
        strip.tick(.15f);
        checkTitle(true);
        event(InputEvent::MouseUp, 16);
        strip.tick(.03f);
        checkTitle(false);
    }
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
        // Removing the selected tab from a range can leave the strip in motion.
        auto pt = bar.captureVisualTabRects().at(index).center();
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
#ifdef __APPLE__
        ev.cmd = ch != 0;
#else
        ev.ctrl = ch != 0;
#endif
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
    check(bar.selected == 1, "Background tab drag switches to dragged tab first");
    dragEvent.type = InputEvent::MouseUp;
    bar.input(dragEvent);
    check(bar.selected == 3 && bar.tabs[3].title == "Alpha", "Reordering dragged background tab keeps it active at target index");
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
    previews.tick(.64f);
    check(!previews.addressPreviewVisible(), "Address preview waits for hover");
    previews.tick(.02f);
    check(previews.addressPreviewVisible() && previews.previewTab() == -1,
          "Active compact address shows only a passive title preview");
    previewPointer({20, 600});
    check(!previews.addressPreviewVisible(), "Title preview disappears on pointer exit");
    previewPointer(previews.tabRect(1).center());
    previews.tick(.7f);
    previewPointer(previews.tabRect(1).center(), InputEvent::MouseDown);
    check(!previews.addressPreviewVisible(), "Pressing the address dismisses the title preview");
    previewPointer(previews.tabRect(1).center(), InputEvent::MouseUp);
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
        check(toolbar.extensionZones == std::vector<std::string>{"afterSidebar", "afterSidebar",
              "leftOfAddressBar", "leftOfAddressBar", "rightOfAddressBar", "trailing", "trailing"},
              "Legacy toolbar zones move to separate extension capsules");
        for (int i = 0; i < int(buttons.buttons.size()); ++i) {
            auto cell = buttons.cell(i);
            check(cell.w > 0 && buttons.hit(cell.center()) == i, "Extension slot keeps its hit target");
            if (i) check(buttons.cell(i-1).right() <= cell.x, "Extension zones stay separate");
            check(toolbar.extensionDropZone(cell.center().x, toolbar.extensionZones[i]) == toolbar.extensionZones[i],
                  "Dropping a toolbar extension in place preserves its zone");
        }
        const auto side = toolbar.sidebarGroup().frame;
        const auto nav = toolbar.navigationGroup().frame;
        const auto actions = toolbar.actionGroup().frame;
        check(buttons.cell(0).x > side.right() && buttons.cell(1).right() < nav.x &&
              buttons.cell(2).x > nav.right() && buttons.cell(4).right() < actions.x &&
              buttons.cell(5).x > actions.right(), "Native controls and extensions have distinct bounds");
        for (auto previous : {"inSidebarGroup", "inBackForwardGroup", "inRightActionsGroup", "trailing"})
            for (auto group : {side, nav, actions}) {
                auto zone = toolbar.extensionDropZone(group.center().x, previous);
                check(zone == "afterSidebar" || zone == "leftOfAddressBar" ||
                      zone == "rightOfAddressBar" || zone == "trailing",
                      "Dropping on a native group chooses a separate extension zone");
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
        hoverBar.privacyShieldToolTip = [] { return std::string("3 trackers prevented — Click to view Privacy Report"); };
        hoverBar.layout(1200, 800);
        const Rect dlBtn = hoverBar.downloadButton();
        const Rect privBtn = hoverBar.actionButtonFrame(Item::privacyReport);
        check(dlBtn.w > 0 && privBtn.w > 0, "Default toolbar exposes downloads and privacy shield frames");
        ElementContext hc{};
        hc.vpW = 1200; hc.vpH = 800; hc.windowActive = true;
        Renderer dummyRenderer;
        DrawList idleOut, hoverOut;
        hoverBar.draw(hc, idleOut, dummyRenderer);
        check(privBtn.w == 36 && privBtn.h == 36 && std::any_of(idleOut.texts.begin(), idleOut.texts.end(), [](const auto& text) {
            return text.text == "sf:shield.lefthalf.filled" && std::abs(text.color.x - .2f) < .001f &&
                   std::abs(text.color.y - .78f) < .003f &&
                   std::abs(text.color.z - .35f) < .003f && text.color.w == 1.f;
        }), "Standalone shield is a 36x36 circle and keeps its active page tint");
        {
            // Verify pressed roundness on Privacy shield, single-button action capsule, single-button extension capsule, and GlassButton.
            auto checkPressedRoundShape = [&](const GlassCmdGPU& cmd, const char* msg) {
                const auto& cap = cmd.shapes[0];
                check(cmd.shapeCount >= 1 &&
                      std::abs(cap.radius * std::min(cap.stretchX, cap.stretchY) -
                               std::min(cap.hx * cap.stretchX, cap.hy * cap.stretchY)) < .001f, msg);
            };

            BrowserToolbar roundBar;
            safarium::ToolbarCustomizationStore singleCust(false, false);
            singleCust.leftActionOrder = {Item::privacyReport};
            singleCust.rightActionOrder = {Item::newTab};
            singleCust.leftClusters = {Item::sidebar};
            singleCust.rightClusters = {};
            roundBar.customization = &singleCust;
            roundBar.privacyShieldTint = [] { return Vec4::hex(0xff9500); };
            roundBar.privacyShieldToolTip = [] { return std::string("Not Secure (HTTP) — Click to view Privacy Report"); };
            roundBar.extensions.buttons.resize(1);
            roundBar.extensionZones = {"trailing"};
            roundBar.layout(1200, 800);
            const Rect actionPriv = roundBar.actionButtonFrame(Item::privacyReport);
            const Rect actionNewTab = roundBar.actionButtonFrame(Item::newTab);
            const Rect singleExt = roundBar.extensions.cell(0);
            check(actionPriv.w == 36 && actionPriv.h == 36 && actionNewTab.w == 36 && actionNewTab.h == 36 &&
                  singleExt.w == 32 && roundBar.extensions.frame.w == 36,
                  "Single-item action and extension capsules are 36x36 circles");

            ElementContext pressCtx{};
            pressCtx.vpW = 1200; pressCtx.vpH = 800; pressCtx.windowActive = true; pressCtx.frostedToolbar = true;
            auto pressAndVerify = [&](BrowserToolbar& tb, Vec2 pt, const char* label) {
                auto mv = InputEvent::signal(InputEvent::MouseMove);
                mv.x = pt.x; mv.y = pt.y;
                tb.input(mv);
                auto dn = InputEvent::signal(InputEvent::MouseDown);
                dn.x = pt.x; dn.y = pt.y;
                tb.input(dn);
                for (int i = 0; i < 6; ++i) tb.tick(0.016f);
                DrawList dl;
                pressCtx.mouse = pt;
                tb.draw(pressCtx, dl, dummyRenderer);
                bool matched = false;
                for (const auto& g : dl.glassMain) {
                    if (g.shapeCount == 1 && std::abs(g.shapes[0].cx - pt.x) < 4.f && std::abs(g.shapes[0].cy - pt.y) < 4.f) {
                        matched = true;
                        checkPressedRoundShape(g, label);
                    }
                }
                check(matched, label);
                auto up = InputEvent::signal(InputEvent::Cancel);
                tb.input(up);
            };
            pressAndVerify(hoverBar, privBtn.center(), "Pressed standalone Privacy shield stays circular");
            pressAndVerify(roundBar, actionPriv.center(), "Pressed action-group Privacy button stays circular");
            pressAndVerify(roundBar, singleExt.center(), "Pressed single-extension button stays circular");

            GlassButton gb;
            gb.interactiveMotion = true;
            gb.config.label = "Privacy Report…";
            gb.config.height = 30.f;
            gb.config.cornerRadius = -1.f;
            gb.config.glass.variant = GlassVariant::ControlPill;
            gb.frame = {40, 40, 140, 30};
            auto gmv = InputEvent::signal(InputEvent::MouseMove);
            gmv.x = 80; gmv.y = 55;
            gb.input(gmv);
            auto gdn = InputEvent::signal(InputEvent::MouseDown);
            gdn.x = 80; gdn.y = 55;
            gb.input(gdn);
            auto gdrag = InputEvent::signal(InputEvent::MouseMove);
            gdrag.x = 115; gdrag.y = 55;
            gb.input(gdrag);
            for (int i = 0; i < 6; ++i) gb.tick(0.016f);
            DrawList gdl;
            pressCtx.mouse = {115, 55};
            gb.draw(pressCtx, gdl);
            check(!gdl.glassMain.empty(), "Pressed GlassButton emits glass shape");
            if (!gdl.glassMain.empty())
                checkPressedRoundShape(gdl.glassMain.back(), "Pressed capsule GlassButton retains rounded ends");
        }
        auto moveEv = InputEvent::signal(InputEvent::MouseMove);
        moveEv.x = dlBtn.center().x; moveEv.y = dlBtn.center().y;
        hoverBar.input(moveEv);
        hoverBar.tick(0.016f);
        hoverBar.draw(hc, hoverOut, dummyRenderer);
        check(hoverOut.uiMainRects.size() > idleOut.uiMainRects.size(),
              "Hovering Downloads button emits hover highlight rect");
    }
    // Both sides of the compact icon-only breakpoint, including the old close hit target.
    for (float width : {58.f, 83.f, 84.f}) {
        BrowserToolbar compact;
        compact.tabs.assign(7, {"Example", "https://example.org"});
        ElementContext ctx{};
        ctx.vpH = 700;
        for (ctx.vpW = 800; ctx.vpW <= 1400; ++ctx.vpW) {
            compact.layout(ctx.vpW, ctx.vpH);
            if (compact.tabRect(1).w == width) break;
        }
        const Rect slot = compact.tabRect(1);
        check(slot.w == width, "Compact tab reaches the requested width");
        auto pointer = [&](InputEvent::Type type) {
            auto e = InputEvent::signal(type);
            e.x = slot.x + 12; e.y = slot.center().y;
            compact.input(e);
        };
        pointer(InputEvent::MouseMove);
        compact.tick(.05f);
        Renderer renderer;
        DrawList frame;
        compact.draw(ctx, frame, renderer);
        const bool hasClose = std::any_of(frame.texts.begin(), frame.texts.end(), [&](const auto& cmd) {
            return cmd.text == "sf:xmark.circle.fill" && slot.contains({cmd.x, cmd.y});
        });
        check(hasClose == (width >= 84), "Only labeled inactive tabs show the hover close button");
        if (width < 84) {
            pointer(InputEvent::MouseDown);
            pointer(InputEvent::MouseUp);
            check(compact.selected == 1 && compact.tabs.size() == 7,
                  "Clicking the leading edge of an icon-only tab selects it");
        }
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

        // 4. Hovering another window only opens the destination gap.
        // A tear-off never emits a glass overlay, even before the first tick.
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
        sendPtr(InputEvent::MouseMove, {tab2Center.x, tab2Center.y + 9.f});
        check(!srcBar.dragging(), "Perpendicular pickup flashed a reorder tab");
        const Vec2 outside{tab2Center.x, srcBar.visualTrackRect().bottom() + 1.f};
        sendPtr(InputEvent::MouseMove, outside);
        auto preview = [&](bool full) {
            ElementContext ctx{};
            Renderer renderer;
            DrawList frame, popup;
            frame.popupTarget = &popup;
            srcBar.draw(ctx, frame, renderer);
            check(srcBar.dragDetached() && popup.popupIgnoresMouse && popup.glassOverlay.empty() &&
                  frame.glassOverlay.empty() && !popup.uiOverlayRects.empty(),
                  "Detached tab flashed glass in its source or floating canvas");
            if (full) {
                const TabDrag defaults;
                check(std::abs(popup.popupFrame.w - defaults.previewWidth - 24) < .01f &&
                      std::abs(popup.popupFrame.h - defaults.previewHeight - 24) < .01f,
                      "Cross-window hover shrank the page preview");
            }
        };
        preview(false);
        for (int f = 0; f < 40; ++f) {
            if (f == 3) dropBar.setExternalDrop(1);
            if (f == 12) sendPtr(InputEvent::MouseMove, {outside.x, outside.y - 2});
            if (f == 25) dropBar.clearExternalDrop();
            srcBar.tick(.016f);
            dropBar.tick(.016f);
            preview(f >= 10);
        }
        sendPtr(InputEvent::MouseMove, tab2Center);
        srcBar.tick(.25f);
        check(!srcBar.dragDetached(), "Deliberate reentry resumes reordering");
        sendPtr(InputEvent::MouseMove, {tab2Center.x, tab2Center.y + 80.f});
        preview(false);
        srcBar.tick(.2f);
        preview(true);
        {
            ElementContext c{};
            Renderer renderer;
            DrawList frame;
            srcBar.draw(c, frame, renderer);
            const auto sourcePills = std::count_if(frame.glassMain.begin(), frame.glassMain.end(),
                [](const auto& glass) { return glass.tabContact > 0.f; });
            check(srcBar.dragDetached() && srcBar.selected == 2 && sourcePills == 0,
                  "A detached background tab switches first and leaves no active pill in the source track");
        }
        sendPtr(InputEvent::MouseUp, {tab2Center.x, tab2Center.y + 80.f});
        check(detachedCalled && capturedWidth0 > 0.f,
              "Detach reflow starts cleanly after switching to the dragged tab");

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
                        check(current[i].w > 0.f, "Drag out and reentry keep neighbor tabs visible");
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
        sepBar.tabLayout = "separate";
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
        const BrowserTab incoming{"Incoming", "https://in.example"};
        sepBar.setExternalDrop(1, false, &incoming, sepGap.center());
        sepBar.tick(.07f);
        DrawList entering;
        Renderer dropRenderer;
        strip.draw(ElementContext{}, entering, dropRenderer, sepBar);
        check(!entering.glassOverlay.empty() &&
              std::any_of(entering.texts.begin(), entering.texts.end(), [](const auto& text) {
                  return text.text == "Incoming" && text.tier == 2 && text.color.w > 0 && text.color.w < .8f;
              }), "Separate destination shows the incoming tab fading in over the insertion gap");
        strip.clearExternalDrop();
        sepBar.clearExternalDrop();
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
                    if ((r.isCircleOrSoft >= 4 && r.isCircleOrSoft <= 7) || r.isCircleOrSoft == 10)
                        result.push_back(r);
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
            controls.input(InputEvent::signal(InputEvent::FocusLost));
            context.windowActive = false;
            context.darkMode = true;
            context.blackBackdrop = true;
            auto inactive = lights(.1f);
            check(inactive.size() == 3 && std::all_of(inactive.begin(), inactive.end(), [](const auto& disc) {
                return disc.isCircleOrSoft == 10 && disc.w == 14 && disc.fillColor.x > 0 &&
                       disc.borderColor.x != disc.fillColor.x && disc.borderWidth > 0;
            }), "Inactive window lights keep their glass shading on a dark backdrop");
            for (bool dark : {true, false}) {
                context.darkMode = dark;
                for (float x : {72.f, 63.f, 49.f, 36.f, 26.f}) {
                    move.x = x;
                    move.y = 26;
                    controls.input(move);
                    auto hover = lights(.016f);
                    check(hover.size() == 3 && hover[0].isCircleOrSoft == 5 &&
                          hover[1].isCircleOrSoft == 6 && hover[2].isCircleOrSoft == 7 &&
                          hover[0].fillColor.x > .8f && hover[1].fillColor.x > .8f && hover[2].fillColor.y > .7f,
                          "Background hover paints three colored controls including the gaps between buttons");
                }
                controls.input(InputEvent::signal(InputEvent::PointerLeave));
                auto resting = lights(.016f);
                check(resting.size() == 3 && resting.front().isCircleOrSoft == 10,
                      "Leaving the inactive titlebar restores the shaded discs");
            }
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
            float x = tab.right() - (tb.tabLayout == "compact" ? 42.f : 20.f);
            auto hoverAddress = [&](float px) {
                auto e = InputEvent::signal(InputEvent::MouseMove);
                e.x = px; e.y = tab.center().y;
                tb.input(e);
                tb.tick(.7f);
                return tb.addressPreviewVisible();
            };
            check(hoverAddress(tab.center().x), "Address hover works in every tab layout");
            check(!hoverAddress(x), "Reload keeps its own tooltip");
            {
                ElementContext c{}; c.vpW = 1200; c.vpH = 800; c.windowActive = true;
                Renderer r;
                DrawList frame;
                tb.draw(c, frame, r);
                check(std::any_of(frame.texts.begin(), frame.texts.end(), [&](const auto& glyph) {
                    return glyph.text == "sf:arrow.clockwise" && glyph.sizePt == 13.5f && std::abs(glyph.x - x) < .5f;
                }), "Reload uses the compact pitch and keeps the standalone trailing inset");
            }
            check(!hoverAddress(tb.tabLayout == "compact" ? tabControls(tab).page : tab.x + 20),
                  "Page Menu keeps its own tooltip");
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
            int prepared = 0;
            tb.preparePageMenu = [&] { ++prepared; };
            pressed(InputEvent::MouseDown, x);
            pressed(InputEvent::MouseMove, tab.center().x);
            pressed(InputEvent::MouseUp, tab.center().x);
            check(!tb.menuOpen() && !prepared, "Releasing away from Page Menu cancels the press");
            pressed(InputEvent::MouseDown, x);
            pressed(InputEvent::Cancel, x);
            pressed(InputEvent::MouseUp, x);
            check(!tb.menuOpen() && !prepared, "Cancelled Page Menu presses cannot activate");
            int holds = 0;
            tb.onReaderHold = [&] { ++holds; return true; };
            for (bool reduced : {false, true}) {
                tb.setReducedMotion(reduced);
                const int before = holds;
                pressed(InputEvent::MouseDown, x);
                tb.tick(.30f);
                check(holds == before && !tb.menuOpen(), "Reader waits for the hold threshold");
                tb.tick(.05f);
                check(holds == before + 1 && tb.capturesPointer(), "Holding Page opens Reader before release");
                tb.tick(.6f);
                pressed(InputEvent::MouseUp, x);
                check(holds == before + 1 && !tb.capturesPointer() && !prepared && !tb.menuOpen(),
                      "Reader consumes exactly one press without opening Page Menu");
                pressed(InputEvent::MouseDown, x);
                pressed(InputEvent::MouseMove, tab.center().x);
                pressed(InputEvent::MouseMove, x);
                tb.tick(.5f);
                pressed(InputEvent::MouseUp, x);
                pressed(InputEvent::MouseDown, x);
                pressed(InputEvent::Cancel, x);
                tb.tick(.5f);
                pressed(InputEvent::MouseUp, x);
                check(holds == before + 1 && !prepared, "Leaving the button or cancelling disarms the hold");
                tb.tabs[tb.selected].readerActive = true;
                const bool compact = tb.tabLayout == "compact";
                const float activeX = compact ? tab.right() - 18.f : tab.x + 20.f;
                DrawList activeFrame;
                tb.draw(ctx, activeFrame, renderer);
                check(std::any_of(activeFrame.uiMainRects.begin(), activeFrame.uiMainRects.end(), [&](const auto& rect) {
                    return rect.w == 10.5f && rect.h == 13.f && std::abs(rect.x + rect.w / 2 - activeX) < 1.f;
                }), "Reader glyph stays in the Page button slot in every layout");
                check(std::any_of(activeFrame.uiMainRects.begin(), activeFrame.uiMainRects.end(), [&](const auto& rect) {
                    if (rect.clipRect.w < 28 || rect.clipRect.w > 34 || rect.fillColor.w < .8f) return false;
                    return compact ? std::abs(rect.clipRect.x + rect.clipRect.w - tab.right()) < 4.f
                                   : std::abs(rect.clipRect.x - tab.x) < 2.f;
                }), "Reader cap follows the correct rounded end of the address field");
                pressed(InputEvent::MouseDown, activeX);
                tb.tick(.36f);
                check(holds == before + 2 && tb.capturesPointer(), "Holding the active Reader icon requests exit");
                tb.tabs[tb.selected].readerActive = false;
                tb.tick(.5f);
                pressed(InputEvent::MouseUp, activeX);
                check(holds == before + 2 && !tb.capturesPointer() && !prepared && !tb.menuOpen(),
                      "Closing Reader consumes release in every layout");
            }
            tb.setReducedMotion(false);
            check(!pressed(InputEvent::MouseDown, x) && !tb.menuOpen() && !prepared &&
                  !pressed(InputEvent::MouseUp, x) && tb.menuOpen() && prepared == 1,
                  "Page menu opens once on release without a circular background behind the three lines");
            for (int i = 0; i < 60; ++i) tb.tick(1.f / 60);
            DrawList page;
            tb.draw(ctx, page, renderer, nullptr, true);
            const auto surface = std::find_if(page.glassOverlay.begin(), page.glassOverlay.end(),
                [](const auto& g) { return g.menuSurface && g.shapeCount == 2; });
            check(surface != page.glassOverlay.end() && surface->darkMode && surface->shapes[0].hx == 132 &&
                  surface->shapes[0].hy == 30 &&
                  surface->blurMix >= .90f && surface->blurMix < 1.f && surface->maxLuma > .43f &&
                  surface->fillColor.w <= .20f,
                  "A dark window keeps the translucent glassy page menu on a light toolbar");
            for (bool toolbarDark : {true, false, true}) {
                ctx.darkMode = toolbarDark;
                DrawList frame;
                tb.draw(ctx, frame, renderer, nullptr, false);
                check(std::any_of(frame.glassOverlay.begin(), frame.glassOverlay.end(),
                      [=](const auto& g) { return g.menuSurface && bool(g.darkMode) == toolbarDark; }),
                      "The open Page menu follows toolbar tint changes in a light window");
            }
        }

        {
            ElementContext dark{};
            dark.vpW = 800; dark.vpH = 600; dark.darkMode = true;
            Renderer renderer;
            check(safarium::downloadProgress(115200000, 5120000000LL, 9900000) ==
                      "115.2 MB of 5.1 GB (9.9 MB/sec) — 8 minutes remaining",
                  "Downloads scale large files and round the estimate to minutes");
            check(safarium::downloadProgress(1024000, -1, 200000) == "1 MB (200 KB/sec)" &&
                  safarium::downloadProgress(0, 1000000, 0) == "0 B of 1 MB",
                  "Unknown sizes and unmeasured rates omit the estimate");
            check(safarium::downloadETA(59.6, false) == "1 minute" &&
                  safarium::downloadETA(3599, false) == "1 hour" &&
                  safarium::downloadETA(3660, true) == "1 hr 1 min",
                  "Download estimates carry rounded units across boundaries");
            auto narrowStatus = [](size_t limit) {
                return safarium::compactDownloadProgress(115200000, 5120000000LL, 9900000,
                    [=](const std::string& text) { return text.size() <= limit; });
            };
            check(narrowStatus(50) == "115.2 MB of 5.1 GB (9.9 MB/s) — 8 min left" &&
                  narrowStatus(35) == "115.2 MB of 5.1 GB — 8 min left" && narrowStatus(12) == "8 min left",
                  "Narrow download rows retain the estimate before dropping progress");
            DownloadPopover downloads;
            downloads.entries.resize(5);
            downloads.entries[0].name = "Archive.zip";
            downloads.entries[1].name = "Extension.crx";
            downloads.toggle();
            downloads.layout({440, 40}, dark.vpW, dark.vpH);
            for (int i = 0; i < 60; ++i) downloads.tick(1.f / 60);
            DrawList panel;
            downloads.draw(dark, panel, renderer);
            DownloadPopover emptyDownloads;
            emptyDownloads.toggle();
            emptyDownloads.layout({440, 40}, dark.vpW, dark.vpH);
            for (int i = 0; i < 60; ++i) emptyDownloads.tick(1.f / 60);
            DrawList emptyPanel;
            emptyDownloads.draw(dark, emptyPanel, renderer);
            check(!emptyPanel.glassOverlay.empty() && emptyPanel.glassOverlay.front().shapes[0].hx == 146,
                  "Empty Downloads popover uses compact proportional width");
            check(!panel.glassOverlay.empty() &&
                  panel.glassOverlay.front().shapes[0].hx >= 160 &&
                  panel.glassOverlay.front().shapes[0].hx <= 198 &&
                  panel.glassOverlay.front().shapes[0].hy == 159 &&
                  panel.glassOverlay.front().menuSurface == 1u &&
                  panel.glassOverlay.front().blurMix >= .90f && panel.glassOverlay.front().blurMix < 1.f &&
                  panel.glassOverlay.front().maxLuma > .43f &&
                  panel.glassOverlay.front().fillColor.w <= .20f &&
                  panel.images.size() >= 5, "Downloads uses proportional glassy transparent panel width and five 52-point rows");
            // Track both the header control and the small row actions through
            // the same off-axis drag. No action should fire on an outside release.
            int actions = 0;
            downloads.onAction = [&](int, const auto&) { ++actions; };
            downloads.entries.front().progress = .5f;
            auto actionFrame = [&](InputEvent::Type type, Vec2 pt, size_t index) {
                auto e = InputEvent::signal(type);
                e.x = pt.x; e.y = pt.y;
                dark.mouse = pt;
                downloads.input(e);
                for (int i = 0; i < 40; ++i) downloads.tick(1.f / 60);
                panel.clear();
                downloads.draw(dark, panel, renderer);
                return panel.glassOverlay.at(index);
            };
            {
                const size_t i = 1; // Clear glass button
                auto face = actionFrame(InputEvent::MouseMove, {}, i).shapes[0];
                Vec2 point{face.cx, face.cy};
                actionFrame(InputEvent::MouseDown, point, i);
                auto edge = actionFrame(InputEvent::MouseMove, point + Vec2{0, -35}, i);
                auto farDrag = actionFrame(InputEvent::MouseMove, point + Vec2{80, -80}, i);
                check(farDrag.pressAmount > .95f && shineOnPillRim(edge) && edge.pointerY < edge.shapes[0].cy &&
                      shineOnPillRim(farDrag) && farDrag.pointerX > edge.pointerX &&
                      farDrag.shapes[0].stretchX == 1 && farDrag.shapes[0].stretchY == 1 && farDrag.shapes[0].scale == 1,
                      "Download Clear shine follows the fixed-size rim during a drag");
                auto back = actionFrame(InputEvent::MouseMove, point + Vec2{1, 2}, i);
                check(std::abs(back.pointerX - back.shapes[0].cx - 1) < .5f &&
                      std::abs(back.pointerY - back.shapes[0].cy - 2) < .5f,
                      "Download Clear shine follows re-entry");
                check(actionFrame(InputEvent::MouseUp, point + Vec2{120, 0}, i).pressAmount < .01f &&
                      !actions && downloads.entries.size() == 5, "Release outside Downloads disarms the action");
                ElementContext light = dark;
                light.darkMode = false;
                light.displayHeadroom = 2.f;
                auto clearFrame = [&](InputEvent::Type type, Vec2 pt) {
                    auto event = InputEvent::signal(type);
                    event.x = pt.x; event.y = pt.y;
                    light.mouse = pt;
                    downloads.input(event);
                    panel.clear();
                    downloads.draw(light, panel, renderer);
                    return panel.glassOverlay.at(i);
                };
                auto down = clearFrame(InputEvent::MouseDown, point);
                auto drag = clearFrame(InputEvent::MouseMove, point + Vec2{70, 0});
                check(down.pressAmount == 1.f && drag.pressAmount == 1.f &&
                      drag.hdrPressShine == GlassShine::defaults(false).press &&
                      drag.hdrMaxHeadroom == toolbarGlassCeiling(drag, GlassShine::pressedExposure) &&
                      drag.hdrMaxHeadroom > 1.f && drag.fillColor.w == safarium::glassButtonWhiteTint(false).w &&
                      drag.pointerX > drag.shapes[0].cx && shineOnPillRim(drag),
                      "Light Clear uses default glass shine from first press through an outside drag");
                light.enablePressHdrShine = false;
                check(clearFrame(InputEvent::MouseMove, point).hdrPressShine == 0.f &&
                      clearFrame(InputEvent::MouseUp, point + Vec2{70, 0}).pressAmount == 0.f &&
                      !actions && downloads.entries.size() == 5,
                      "Clear honors disabled HDR and releases immediately without clearing outside");
                check(panel.glassOverlay.size() == 2,
                      "Download row controls use restored circular discs instead of glass pills");
            }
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
            check(menu.bounds().w == 178 && !plain.texts.empty() && plain.texts.front().color.x == 0,
                  "Reopening in light mode restores the original menu style with adaptive compact width");
        }

        // Downloads can arrive between any two input events, even while a
        // context menu is open. Include restored files without a Chromium ID.
        for (bool reduced : {false, true}) {
            DownloadPopover panel;
            auto file = [](int n) {
                DownloadPopover::Entry entry;
                entry.name = std::to_string(n) + ".zip";
                entry.path = "/files/" + entry.name;
                if (n > 3) entry.id = n;
                return entry;
            };
            panel.entries = {file(1), file(2), file(3)};
            panel.toggle();
            panel.layout({440, 40}, 800, 600);
            auto settle = [&] { for (int i = 0; i < 60; ++i) panel.tick(1.f / 60, reduced); };
            auto key = [&](uint32_t code, bool shift = false) {
                auto e = InputEvent::signal(InputEvent::KeyDown);
                e.keyCode = code;
                e.shift = shift;
                panel.input(e);
            };
            auto pointer = [&](InputEvent::Type type, float x) {
                auto e = InputEvent::signal(type);
                e.x = x;
                e.y = panel.bounds().y + 72;
                panel.input(e);
            };
            std::vector<std::string> actions;
            panel.onAction = [&](int i, const std::string& action) {
                actions.push_back(action + " " + panel.entries.at(i).name);
            };
            settle();
            key(KeyCode::DownArrow);
            key(KeyCode::DownArrow, true);
            panel.prepend(file(4));
            key(KeyCode::Return);
            key(KeyCode::DownArrow, true);
            key(KeyCode::ForwardDelete);
            check(actions == std::vector<std::string>{"open 2.zip", "remove 3.zip", "remove 2.zip", "remove 1.zip"} &&
                  panel.entries.size() == 1 && panel.entries.front().name == "4.zip",
                  "Incoming downloads preserve the focused file, multi-selection and range anchor");
            settle();
            actions.clear();
            const float revealX = panel.bounds().right() - 26;
            pointer(InputEvent::MouseDown, revealX);
            panel.prepend(file(5));
            pointer(InputEvent::MouseUp, revealX);
            check(actions.empty(), "Incoming downloads disarm a held row button");
            panel.tick(1.f / 60, reduced);
            pointer(InputEvent::MouseDown, 440);
            pointer(InputEvent::MouseUp, 440);
            key(KeyCode::Return);
            check(actions == std::vector<std::string>{reduced ? "open 5.zip" : "open 4.zip"},
                  "Download hit testing follows the visible row during reflow and with reduced motion");
            settle();
            actions.clear();
            pointer(InputEvent::ContextMenu, 440);
            panel.prepend(file(6));
            key(KeyCode::Home);
            key(KeyCode::Return);
            check(actions == std::vector<std::string>{"open 5.zip"},
                  "An open Downloads context menu stays bound to its original file");
            settle();
            check(!panel.animating(), "Downloads reflow stops requesting frames once settled");
        }

        // Drag travel must not resize either a single button or a shared toolbar pill.
        for (bool frosted : {false, true}) for (int count : {1, 5}) {
            safarium::ToolbarGroup group;
            group.buttons.resize(count);
            group.frame = {40, 8, 36.f * count, 36};
            ElementContext ctx{};
            ctx.frostedToolbar = frosted;
            const auto start = group.cell(0).center();
            auto sample = [&](Vec2 delta, bool held) {
                ctx.mouse = start + delta;
                for (int i = 0; i < 45; ++i)
                    group.tick(1.f / 60, group.hit(ctx.mouse), held ? 0 : -1, ctx.mouse);
                DrawList frame;
                group.draw(ctx, frame);
                return frame.glassMain.at(0).shapes[0];
            };
            const auto pressed = sample({}, true);
            for (auto delta : {Vec2{220, 0}, Vec2{0, 100}, Vec2{-90, 90}}) {
                const auto drag = sample(delta, true);
                check(drag.hx * drag.scale * drag.stretchX == pressed.hx * pressed.scale * pressed.stretchX &&
                      drag.hy * drag.scale * drag.stretchY == pressed.hy * pressed.scale * pressed.stretchY &&
                      drag.radius == pressed.radius, "Toolbar drag preserves pressed dimensions and radius");
                check((!delta.x || (drag.cx - pressed.cx) * delta.x > 0) &&
                      (!delta.y || (drag.cy - pressed.cy) * delta.y > 0),
                      "Toolbar glass still follows the drag");
            }
            const auto released = sample({-90, 90}, false);
            check(std::abs(released.cx - pressed.cx) < .01f && std::abs(released.cy - pressed.cy) < .01f,
                  "Toolbar glass returns after release");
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
            auto onLowerRim = [&](const DrawList& frame) {
                const auto& g = frame.glassMain.at(0);
                return shineOnPillRim(g) && g.pointerY > g.shapes[0].cy && g.pointerX < cell.right();
            };
            check(!hasCircle(dragged) && std::abs(dragged.glassMain.at(0).pointerX - away.x) < .001f &&
                  std::abs(dragged.glassMain.at(0).pointerY - away.y) < .001f && onLowerRim(moved) &&
                  moved.glassMain.at(0).shapes[0].cy > cell.center().y,
                  "Captured shine crosses toolbar cells and follows the moving capsule rim");
            const Vec2 inside{target.x + 2, target.y};
            const auto back = actionFrame(0, 0, inside);
            check(back.glassMain.at(0).pointerX == inside.x, "Shine resumes tracking on re-entry");
            actionFrame(-1, 0, away);
            const auto settling = actionFrame(-1, -1, below);
            check(onLowerRim(settling) && settling.glassMain.at(0).pressAmount > 0,
                  "Wide group shine fades on the rim nearest the release point");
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
                check(matches(controls.glassOverlay.at(0)) && matches(controls.glassOverlay.at(1)),
                      "Glass controls share toolbar shine configuration in both appearances");
                const auto expectedTint = safarium::glassButtonWhiteTint(dark);
                if (dark) {
                    check(expectedTint.w < .11f, "Dark mode glass button tint stays rich rather than washed out");
                    const auto tabSel = safarium::darkTabSelectionStyle(c);
                    check(tabSel.fillColor.has_value() && tabSel.fillColor->x < .25f,
                          "Dark mode active tab pill uses a rich dark surface override");
                }
                auto sameTint = [&](const Vec4& actual) {
                    return std::abs(actual.x - expectedTint.x) < .0001f &&
                           std::abs(actual.y - expectedTint.y) < .0001f &&
                           std::abs(actual.z - expectedTint.z) < .0001f &&
                           std::abs(actual.w - expectedTint.w) < .0001f;
                };
                check(sameTint(reference.fillColor),
                      "Frosted toolbar glass buttons use uniform SDR white tint");
                {
                    auto glassCtx = c;
                    glassCtx.frostedToolbar = false;
                    DrawList glassFrame;
                    group.draw(glassCtx, glassFrame);
                    check(!glassFrame.glassMain.empty() && sameTint(glassFrame.glassMain.at(0).fillColor),
                          "Refractive toolbar glass buttons use uniform SDR white tint");
                }
                {
                    DrawList buttons;
                    Rect r{10, 20, 100, 24};
                    auto state = safarium::buttonState(c, r, false);
                    state.hovered = state.pressed = true;
                    safarium::drawGlassCapsuleButton(c, buttons, r, "Edit", state, false, false);
                    state.enabled = false;
                    safarium::drawGlassCapsuleButton(c, buttons, r, "Next", state, true);
                    const auto& edit = buttons.glassMain.at(0);
                    const auto& disabled = buttons.glassOverlay.at(0);
                    check(sameTint(edit.fillColor) && matches(edit) && edit.shapes[0].radius == 12 &&
                          edit.pressAmount > 0 && buttons.uiMainRects.empty(),
                          "Inline actions use the toolbar glass material and press feedback");
                    check(disabled.transparency > .4f && !disabled.pressAmount && !disabled.hoverAmount &&
                          buttons.texts.back().color.w < .5f, "Disabled glass actions remain visibly disabled");
                    PopUpButton picker;
                    safarium::configureSettingsPopup(picker);
                    picker.frame = r;
                    DrawList pickerFrame;
                    picker.draw(c, pickerFrame);
                    const auto gray = pickerFrame.uiOverlayRects.at(0).fillColor;
                    check(pickerFrame.glassOverlay.empty() && gray.x == gray.y && gray.y == gray.z &&
                          gray.w == 1 && (dark ? gray.x < .5f : gray.x > .5f),
                          "Dropdowns stay opaque gray in either appearance");
                }
                {
                    GlassButton capsule;
                    safarium::configureGlassCapsuleButton(capsule, "Privacy Report…", false, 30.f);
                    capsule.frame = {0, 0, 140, 30};
                    DrawList capFrame;
                    capsule.draw(c, capFrame);
                    check(!capFrame.glassOverlay.empty() && sameTint(capFrame.glassOverlay.back().fillColor),
                          "Settings and popover glass buttons use uniform SDR white tint");
                }
                {
                    Renderer dummy;
                    DownloadPopover downloads;
                    downloads.toggle();
                    downloads.layout({400, 44}, 800, 600);
                    for (int s = 0; s < 30; ++s) downloads.tick(1.f / 60.f);
                    DrawList dlFrame;
                    downloads.draw(c, dlFrame, dummy);
                    check(dlFrame.glassOverlay.size() >= 2 &&
                          dlFrame.glassOverlay.back().fillColor.x > 0.99f &&
                          dlFrame.glassOverlay.back().fillColor.y > 0.99f &&
                          dlFrame.glassOverlay.back().fillColor.z > 0.99f &&
                          dlFrame.glassOverlay.back().fillColor.w >= (c.darkMode ? 0.13f : 0.70f),
                          "Downloads popover Clear glass button uses white tint that lifts from popover background");
                }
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
            check(!frame.glassOverlay.empty() &&
                  frame.glassOverlay.back().blurMix < .01f &&
                  frame.glassOverlay.back().fillColor.w > .20f && frame.glassOverlay.back().fillColor.w < .45f &&
                  frame.glassOverlay.back().refractionAmount >= 9.f && frame.glassOverlay.back().lensSoftness > .5f,
                  "Reordering lifts the entire strip control in crystal lens glass");
            strip.tick(.15f);
            DrawList raised;
            c.darkMode = true;
            strip.draw(c, raised, renderer, toolbar);
            check(!raised.glassOverlay.empty() && !frame.glassOverlay.empty() &&
                  raised.glassOverlay.back().blurMix < .01f &&
                  raised.glassOverlay.back().fillColor.x < .30f &&
                  raised.glassOverlay.back().shapes[0].hy > frame.glassOverlay.back().shapes[0].hy,
                  "The lifted glass grows smoothly and follows the dark toolbar");
            const Vec2 edge = delta.x ? Vec2{start.x, start.y + 20.f} : Vec2{start.x + 30.f, start.y};
            move.x = edge.x; move.y = edge.y;
            strip.input(move, toolbar);
            DrawList detached, popup;
            detached.popupTarget = &popup;
            strip.draw(c, detached, renderer, toolbar);
            check(strip.detached() && detached.glassOverlay.empty() && popup.glassOverlay.empty() &&
                  popup.popupIgnoresMouse && (delta.x ? popup.popupFrame.h == 50 : popup.popupFrame.h > 100),
                  "The horizontal strip starts at pill height and the rail retains its full preview");
            move.x = start.x; move.y = start.y;
            strip.input(move, toolbar);
            check(!strip.detached(), "Returning to the strip resumes the reorder");
            strip.input(InputEvent::signal(InputEvent::Cancel), toolbar);
            strip.tick(.45f);
            DrawList settled;
            strip.draw(c, settled, renderer, toolbar);
            check(!strip.dragging() && settled.glassOverlay.empty() && toolbar.tabs[1].title == "Two",
                  "Cancellation removes the lifted layer and keeps the original order");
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

        // The rail should move by a single step, even when X11 supplies
        // the step as a pixel distance rather than a detent count.
        stripBar.tabs.resize(48);
        rail.layout({0, 0, safarium::VerticalRail::width, 525}, stripBar);
        auto wheel = InputEvent::signal(InputEvent::Scroll);
        wheel.x = 20;
        wheel.y = 300;
        // SafariumApp delivers the desktop distance in points to the rail.
        const float step = 23.5f;
        wheel.dy = -step;
        const auto firstY = rail.tabRect(3).y;
        check(rail.input(wheel, stripBar) && rail.tabRect(3).y == firstY - step,
              "The tab rail must preserve the system wheel distance");
        wheel.dy = -wheel.dy;
        check(rail.input(wheel, stripBar) && rail.tabRect(3).y == firstY,
              "Reversing the wheel returns the tab rail to its first row");
        wheel.precise = true;
        wheel.phase = ScrollPhase::Began;
        wheel.dy = -8.5f;
        check(rail.input(wheel, stripBar) && rail.tabRect(3).y == firstY - 8.5f,
              "The rail preserves fractional touchpad distances");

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
            auto escape = InputEvent::signal(InputEvent::KeyDown);
            escape.keyCode = KeyCode::Escape;
            panel.tick(.3f);
            check(wheel(-48, P::Unspecified) && y() == 48 && panel.hasActiveAnimation(),
                  "An in-bounds wheel scroll keeps the panel ticking until release");
            panel.tick(1.f / 60);
            panel.input(escape);
            for (int i = 0; i < 120; ++i) panel.tick(1.f / 60);
            check(!panel.editing() && !panel.hasActiveAnimation(),
                  "Closing the panel before wheel release lets the toolbar settle");
            panel.focusAddress();
            panel.setReducedMotion(true);
            check(wheel(-140, P::Began) && y() == 100, "Reduced motion scrolls without rubber banding");
            wheel(0, P::Ended);
            panel.input(escape);
            panel.focusAddress();
            check(y() == 0, "Reopened panel starts at rest");
        }

        for (const auto layout : {"compact", "separate", "vertical"}) {
            BrowserToolbar bar;
            bar.tabLayout = layout;
            bar.tabs = {{"Example", "https://www.example.org/guide/project"}};
            bar.addressSelectionColor = Vec4::rgba(.25f, .5f, .75f, 1.f);
            bar.layout(1200, 800);
            ElementContext dc{};
            dc.vpW = 1200;
            dc.vpH = 800;
            dc.windowActive = true;
            Renderer dummy;
            struct Frame {
                float ring = 0, selection = 0, origin = 0, clip = 0, ink = 0;
                bool host = false;
            };
            auto frame = [&] {
                DrawList dl;
                bar.draw(dc, dl, dummy);
                Frame f;
                for (const auto &r : dl.uiMainRects) {
                    if (r.isCircleOrSoft == 11) f.ring = r.fillColor.w;
                    if (r.fillColor.x == .25f && r.fillColor.y == .5f && r.fillColor.z == .75f)
                        f.selection = r.fillColor.w;
                }
                for (const auto &text : dl.texts) {
                    if (text.text == "example.org") f.host = true;
                    if (text.text != bar.tabs[0].address) continue;
                    f.origin = text.x;
                    f.clip = text.clipRect.x;
                    f.ink = text.color.w;
                }
                return f;
            };
            auto escape = InputEvent::signal(InputEvent::KeyDown);
            escape.keyCode = KeyCode::Escape;
            const float expectedRing = dc.darkMode ? safarium::kSafariAddressFocusRingAlphaDark
                                                   : safarium::kSafariAddressFocusRingAlphaLight;
            bar.focusAddress();
            bar.tick(.095f);
            const auto opening = frame();
            check(opening.ring > 0 && opening.ring < expectedRing &&
                  std::abs(opening.selection * expectedRing - opening.ring) < .001f && opening.host && opening.ink > 0 && opening.ink < 1,
                  "Address selection and focus ring emerge during entry");
            bar.tick(.06f);
            const auto focused = frame();
            check(focused.ring == expectedRing && focused.ink == 1, "Address focus settles with the slide");
            bar.input(escape);
            bar.tick(.06f);
            const auto closing = frame();
            check(!bar.editing() && closing.host && std::abs(closing.ring - opening.ring) < .001f &&
                  std::abs(closing.selection - opening.selection) < .001f &&
                  std::abs(closing.ink - opening.ink) < .001f && std::abs(closing.origin - opening.origin) < .01f &&
                  std::abs(closing.clip - opening.clip) < .01f, "Address exit retraces the same URL and focus ring");
            bar.focusAddress();
            check(std::abs(frame().origin - closing.origin) < .01f, "Refocus preserves the displayed address position");
            bar.setAddressCompletion("discarded draft", 15);
            bar.input(escape);
            check(frame().host, "Dismissed input immediately restores the page identity");
            bar.setReducedMotion(true);
            bar.focusAddress();
            check(frame().ring == expectedRing, "Reduced motion focuses immediately");
            bar.input(escape);
            check(frame().ring == 0 && frame().host, "Reduced motion dismisses immediately");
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
            popBar.draw(dc, dl, dummy, nullptr, false);
            check(callbackSawDark, "Address bar panel forwards toolbar darkMode to content callback");
            const auto priority = static_cast<uint8_t>(DrawList::OverlayLayer::Popover);
            check(!dl.glassOverlay.empty() && dl.glassOverlay.back().menuSurface >= 1u &&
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
            popBar.setReducedMotion(false);
            const Vec2 center = popBar.tabRect(0).center();
            auto click = InputEvent::signal(InputEvent::MouseDown);
            click.x = center.x;
            click.y = center.y;
            popBar.input(click);
            click.type = InputEvent::MouseUp;
            popBar.input(click);
            popBar.tick(.08f);
            const float clicked = panelOpacity();
            check(popBar.editing() && clicked > .4f && clicked < .6f, "Clicking the hostname animates entry");
            popBar.input(dismiss);
            check(!popBar.editing() && std::abs(panelOpacity() - clicked) < .001f,
                  "An outside click reverses entry without jumping");
            popBar.tick(.08f);
            check(panelOpacity() == 0, "Click dismissal reaches the resting state");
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

            // At 65x5 -> 32x2, pixel (2, 2) belongs to four overlapping 3x3 boxes.
            std::vector<uint8_t> edges(65 * 5 * 4);
            const uint8_t shared[] = {23, 48, 8, 91};
            const uint8_t corner[] = {4, 6, 1, 17};
            std::copy_n(shared, 4, edges.data() + (2 * 65 + 2) * 4);
            std::copy_n(corner, 4, edges.data());
            auto odd = lg::Image::fromPixels(65, 5, edges, lg::PixelFormat::PremultipliedRGBA8);
            auto reduced = safarium::downscaleThumbnail(odd, 32);
            const auto pixels = reduced.pixels();
            const uint8_t top[] = {3, 6, 1, 12, 2, 5, 0, 10};
            const uint8_t bottom[] = {2, 5, 0, 10, 2, 5, 0, 10};
            check(reduced.width() == 32 && reduced.height() == 2 && pixels.size() == 32 * 2 * 4 &&
                  std::equal(top, top + 8, pixels.begin()) &&
                  std::equal(bottom, bottom + 8, pixels.begin() + 32 * 4),
                  "Fractional thumbnail boxes include shared edges and round only after both axes");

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
            const fs::path tmpDir = fs::temp_directory_path() / ("SafariumThumb-" + std::to_string(std::random_device{}()));
            std::error_code ec;
            if (!fs::create_directory(tmpDir, ec)) {
                std::cerr << "Could not create isolated thumbnail cache directory\n";
                return 1;
            }
            {
                safarium::TabThumbnailCache writer(tmpDir.string());
                lg::Image freshPage = lg::Image::fromPixels(rw, rh, rich, lg::PixelFormat::PremultipliedRGBA8);
                auto saved = writer.put("https://github.com/org/repo/actions", freshPage, true);
                check(bool(saved), "TabThumbnailCache::put stores valid thumbnail");
                auto bgra = lg::Image::fromPixels(rw, rh, rich, lg::PixelFormat::PremultipliedBGRA8);
                writer.saveHistoryPreview("visit-one", "https://example.org/#page", freshPage, {});
                writer.saveHistoryPreview("visit-two", "https://example.org/#page", bgra, {});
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
                const std::string address = "https://github.com/org/repo/actions";
                reader.setCacheDirectory((tmpDir / "second").string());
                check(!reader.get(address), "Switching cache directories drops the previous memory cache");
                auto smaller = reader.put(address, safarium::downscaleThumbnail(thumb, 64), false);
                reader.setCacheDirectory(tmpDir.string());
                check(smaller && smaller.width() == 64 && reader.get(address).width() == 560,
                      "Switching back restores the original directory's thumbnail");
                auto one = reader.historyPreview("visit-one", "https://example.org/#page");
                auto two = reader.historyPreview("visit-two", "https://example.org/#page");
                check(one && two && one.width() == rw && one.height() == rh && two.width() == rw && two.height() == rh &&
                      one.pixels()[0] == rich[0] && two.pixels()[0] == rich[2],
                      "Full-size visit previews for the same address keep separate RGBA and BGRA content");
                check(!reader.historyPreview("visit-one", "https://example.org/#other") &&
                      !reader.historyPreview("unknown", "https://example.org/#page") &&
                      !reader.historyPreview("", "https://github.com/org/repo/actions"),
                      "Unmatched visits and legacy sessions never substitute an overview thumbnail");
                reader.saveHistoryPreview("visit-one", "https://example.org/#page", thumb, {});
                auto replacement = reader.historyPreview("visit-one", "https://example.org/#page");
                check(replacement && replacement.width() == thumb.width(),
                      "An immediate visit lookup observes its queued replacement over the old file");
                std::ofstream(tmpDir / "unrelated.preview") << "keep";
                reader.clearHistoryPreviews();
                check(!reader.historyPreview("visit-one", "https://example.org/#page") &&
                      !reader.historyPreview("visit-two", "https://example.org/#page") &&
                      fs::exists(tmpDir / "unrelated.preview"),
                      "Clearing history removes only persisted viewport captures");
            }
            {
                const auto shortSessions = tmpDir / "short-sessions";
                fs::create_directory(shortSessions);
                const auto other = shortSessions / "unrelated.png";
                std::ofstream(other) << "keep";
                fs::last_write_time(other, fs::file_time_type::clock::now() - std::chrono::hours(2));
                const auto tiny = safarium::downscaleThumbnail(thumb, 64);
                for (int i = 0; i < 12; ++i) {
                    safarium::TabThumbnailCache cache(shortSessions.string(), 4, 8);
                    cache.put("https://preview.example/" + std::to_string(i), tiny);
                }
                const auto files = std::distance(fs::directory_iterator(shortSessions), fs::directory_iterator{});
                check(files == 9 && fs::exists(other),
                      "Short sessions keep eight cached thumbnails without evicting unrelated images");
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

            // Incognito toolbar exact sizing, alignments, Liquid Glass active pill, and traffic lights parity.
            {
                BrowserToolbar normalBar, privBar;
                safarium::ToolbarCustomizationStore normCust(false, false), privCust(true, false);
                normalBar.customization = &normCust;
                privBar.customization = &privCust;
                privBar.privateMode = true;
                normalBar.tabs = {{"Apple", "https://apple.com/"}, {"Second", "https://second.example/"}};
                privBar.tabs = {{"Apple", "https://apple.com/"}, {"Second", "https://second.example/"}};
                normalBar.layout(1200, 800);
                privBar.layout(1200, 800);

                // Leading sidebar icon exact size, weight, and center alignment (114.0, 25.5).
                const auto& normSide = normalBar.sidebarGroup();
                const auto& privSide = privBar.sidebarGroup();
                check(normSide.frame.x == 95.f && normSide.frame.y == 8.f && normSide.frame.h == 36.f &&
                      privSide.frame.x == 95.f && privSide.frame.y == 8.f && privSide.frame.w == 104.f && privSide.frame.h == 36.f,
                      "Incognito sidebar capsule matches exact 52pt toolbar Y=8, H=36, X=95, W=104 geometry");
                const Vec2 normSbCenter = normSide.cell(0).center() + normSide.buttons[0].opticalOffset;
                const Vec2 privSbCenter = privSide.cell(0).center() + privSide.buttons[0].opticalOffset;
                check(std::abs(normSbCenter.x - 114.f) < .01f && std::abs(normSbCenter.y - 25.5f) < .01f &&
                      std::abs(privSbCenter.x - normSbCenter.x) < .01f && std::abs(privSbCenter.y - normSbCenter.y) < .01f &&
                      std::abs(privSide.buttons[0].size - normSide.buttons[0].size) < .01f &&
                      privSide.buttons[0].weight == normSide.buttons[0].weight &&
                      privSide.buttons[1].symbol == "text:Private" && std::abs(privSide.buttons[1].size - 13.5f) < .01f,
                      "Incognito sidebar icon matches normal mode center (114.0, 25.5), 16.8pt size, and Medium weight");

                int sidebarActions = 0;
                privBar.onAction = [&](BrowserToolbar::Action action, int) {
                    if (action == BrowserToolbar::Action::Sidebar) ++sidebarActions;
                };
                auto sideEvent = [&](InputEvent::Type type, Vec2 pt) {
                    auto ev = InputEvent::signal(type);
                    ev.x = pt.x;
                    ev.y = pt.y;
                    privBar.input(ev);
                    privBar.tick(1.f / 60);
                };
                const auto labelPoint = privSide.cell(1).center();
                for (bool reduced : {false, true}) {
                    privBar.setReducedMotion(reduced);
                    for (bool dark : {false, true}) {
                        ElementContext ctx{};
                        ctx.windowActive = true;
                        ctx.darkMode = dark;
                        for (auto point : {privSbCenter, labelPoint}) {
                            sideEvent(InputEvent::MouseMove, point);
                            DrawList hover;
                            privSide.draw(ctx, hover);
                            check(hover.uiMainRects.size() == 1 && hover.uiMainRects.front().w == 100.f,
                                  "Private icon and text share one capsule highlight");
                        }
                        const int before = sidebarActions;
                        sideEvent(InputEvent::MouseDown, privSbCenter);
                        sideEvent(InputEvent::MouseMove, labelPoint);
                        sideEvent(InputEvent::MouseUp, labelPoint);
                        sideEvent(InputEvent::MouseDown, labelPoint);
                        sideEvent(InputEvent::MouseMove, {300, 150});
                        sideEvent(InputEvent::MouseUp, {300, 150});
                        check(sidebarActions == before + 1, "Private button captures across label and cancels outside");
                    }
                }
                privBar.onAction = {};
                privBar.setReducedMotion(false);
                privBar.tick(.5f);

                // Traffic light coordinates identical between normal and private toolbars.
                check(normalBar.lights.offsetX == privBar.lights.offsetX &&
                      normalBar.lights.offsetY == privBar.lights.offsetY &&
                      normalBar.lights.diameter == privBar.lights.diameter &&
                      normalBar.lights.spacing == privBar.lights.spacing,
                      "Incognito traffic lights match normal toolbar coordinates and diameter");

                // Active incognito pill uses Liquid Glass in BOTH light and dark toolbar themes across layouts.
                for (const char* lay : {"compact", "separate", "vertical"}) {
                    normalBar.tabLayout = lay;
                    privBar.tabLayout = lay;
                    normalBar.layout(1200, 800);
                    privBar.layout(1200, 800);
                    for (bool darkTheme : {false, true}) {
                        ElementContext tctx{};
                        tctx.vpW = 1200; tctx.vpH = 800; tctx.darkMode = darkTheme;
                        tctx.windowActive = true; tctx.displayHeadroom = 2.5f;
                        DrawList pFrame;
                        privBar.draw(tctx, pFrame, dummy);
                        const Rect expectedPill = std::string_view(lay) == "compact"
                            ? privBar.tabRect(0).inset(3.f, 3.f) : privBar.tabRect(0);
                        const GlassCmdGPU* pillGlass = nullptr;
                        for (const auto& g : pFrame.glassMain) {
                            if (g.shapeCount == 1 && g.refractionHeight > .5f &&
                                std::abs(g.shapes[0].cx - expectedPill.center().x) < 1.f &&
                                std::abs(g.shapes[0].cy - expectedPill.center().y) < 1.f &&
                                std::abs(g.shapes[0].hx * 2.f - expectedPill.w) < 1.5f &&
                                std::abs(g.shapes[0].hy * 2.f - expectedPill.h) < 1.5f) {
                                pillGlass = &g;
                            }
                        }
                        check(pillGlass != nullptr && pillGlass->darkMode == 1u &&
                              pillGlass->hdrRestingExposure == 1.f && pillGlass->hdrMaxHeadroom == 1.f,
                              "Incognito active address/tab pill renders as dark charcoal Liquid Glass with SDR resting exposure");
                        if (darkTheme && std::string_view(lay) == "compact") {
                            DrawList regular;
                            normalBar.draw(tctx, regular, dummy);
                            const auto selected = std::find_if(regular.glassMain.begin(), regular.glassMain.end(),
                                [](const auto& g) { return g.tabContact > 0; });
                            check(selected != regular.glassMain.end() && pillGlass &&
                                  selected->fillColor == pillGlass->fillColor &&
                                  selected->faceWhite == pillGlass->faceWhite &&
                                  selected->faceBlack == pillGlass->faceBlack,
                                  "A private tab on a dark web page keeps the same translucent selection as a regular tab");
                        }
                        bool foundWhiteUrl = false;
                        bool foundInactiveContrast = std::string_view(lay) != "compact";
                        for (const auto& txt : pFrame.texts) {
                            if (txt.text == "apple.com")
                                foundWhiteUrl = txt.color.x > .95f && txt.color.y > .95f && txt.color.z > .95f;
                            if (txt.text == "Second")
                                foundInactiveContrast = darkTheme ? (txt.color.x > .9f) : (txt.color.x < .25f);
                        }
                        check(foundWhiteUrl && foundInactiveContrast,
                              "Incognito active pill uses white ink while inactive compact tabs match toolbar light/dark track");
                    }
                }
            }

            // Follow-up regressions: 100% opaque dragged tab backing, glassy transparent popovers/menus in light & dark,
            // and narrow active tab speaker hit + right-click context menu on audio badge.
            {
                BrowserToolbar dragBar;
                dragBar.tabs = {{"First", "https://first.example/"}, {"Second", "https://second.example/"}, {"Third", "https://third.example/"}};
                dragBar.selected = 0;
                dragBar.layout(1200, 800);
                const Rect t1 = dragBar.tabRect(1);
                auto md = InputEvent::signal(InputEvent::MouseDown); md.x = t1.center().x; md.y = t1.center().y;
                dragBar.input(md);
                auto mv = InputEvent::signal(InputEvent::MouseMove); mv.x = t1.center().x - 80.f; mv.y = t1.center().y;
                dragBar.input(mv);
                for (bool darkTheme : {false, true}) {
                    ElementContext dc{}; dc.vpW = 1200; dc.vpH = 800; dc.darkMode = darkTheme;
                    DrawList df;
                    dragBar.draw(dc, df, dummy);
                    bool foundOpaqueDragCard = false;
                    for (const auto& r : df.uiOverlayRects) {
                        if (r.w > 80.f && r.h >= 28.f && std::abs(r.fillColor.w - 1.0f) < .001f)
                            foundOpaqueDragCard = true;
                    }
                    check(!foundOpaqueDragCard && !df.glassOverlay.empty() &&
                          df.glassOverlay.back().blurMix < .01f &&
                          df.glassOverlay.back().fillColor.w > .20f && df.glassOverlay.back().fillColor.w < .45f &&
                          df.glassOverlay.back().refractionAmount >= 9.f &&
                          df.glassOverlay.back().refractionHeight >= 6.f &&
                          df.glassOverlay.back().lensSoftness > .5f,
                          "Dragged compact tab uses crystal lifted glass without an opaque overlay card");
                }
                auto mu = InputEvent::signal(InputEvent::MouseUp); mu.x = mv.x; mu.y = mv.y;
                dragBar.input(mu);

                // Active compact tab >= 112pt keeps speaker clickable and right-clicking speaker opens Tab context menu.
                BrowserToolbar narrowAudio;
                narrowAudio.tabs.clear();
                auto dummySpk = [](const ElementContext&, DrawList&, Rect, float) {};
                for (int k = 0; k < 7; ++k) {
                    narrowAudio.tabs.push_back({"Tab " + std::to_string(k), "https://audio" + std::to_string(k) + ".example/"});
                    narrowAudio.tabs.back().pageIndicator = dummySpk;
                }
                narrowAudio.selected = 0;
                narrowAudio.layout(620, 700);
                const Rect narAct = narrowAudio.tabRect(0);
                if (narAct.w >= 112.f) {
                    int clickedIdx = -1;
                    narrowAudio.onAction = [&](BrowserToolbar::Action a, int idx) {
                        if (a == BrowserToolbar::Action::Audio) clickedIdx = idx;
                    };
                    auto ad = InputEvent::signal(InputEvent::MouseDown); ad.x = narAct.right() - 47.f; ad.y = narAct.center().y;
                    auto au = InputEvent::signal(InputEvent::MouseUp);   au.x = ad.x; au.y = ad.y;
                    narrowAudio.input(ad); narrowAudio.input(au);
                    check(clickedIdx == 0, "Narrow active compact tab (>= 112pt) keeps trailing speaker indicator clickable");
                    int ctxTabIdx = -1;
                    narrowAudio.prepareTabMenu = [&](int idx, std::vector<ContextMenu::Item>& items) {
                        ctxTabIdx = idx;
                        items.push_back({"Mute Tab", 101});
                    };
                    auto rd = InputEvent::signal(InputEvent::ContextMenu); rd.x = ad.x; rd.y = ad.y;
                    narrowAudio.input(rd);
                    check(ctxTabIdx == 0 && narrowAudio.menuOpen(),
                          "Right-clicking tab speaker indicator opens Tab context menu for that tab");
                }

                // Light & Dark DownloadPopover + ContextMenu share deep blur (menuSurface == 1) and translucent fill alpha <= 0.44.
                for (bool darkTheme : {false, true}) {
                    ElementContext mc{}; mc.vpW = 800; mc.vpH = 600; mc.darkMode = darkTheme;
                    DownloadPopover dlp;
                    dlp.toggle();
                    dlp.layout({400, 40}, 800, 600);
                    for (int s = 0; s < 30; ++s) dlp.tick(1.f / 60.f);
                    DrawList dlOut;
                    dlp.draw(mc, dlOut, dummy);
                    const float expectedMaxFillA = .23f;
                    check(!dlOut.glassOverlay.empty() && dlOut.glassOverlay.front().menuSurface == 1u &&
                          dlOut.glassOverlay.front().blurMix >= .90f && dlOut.glassOverlay.front().blurMix < 1.f &&
                          dlOut.glassOverlay.front().fillColor.w <= expectedMaxFillA &&
                          dlOut.glassOverlay.front().faceBlack <= .19f &&
                          dlOut.glassOverlay.front().saturation >= 1.45f,
                          "DownloadPopover uses vibrant glassy translucent menuSurface==1u in both light and dark themes");

                    ContextMenu cm;
                    safarium::openWebMenu(cm, {{"Open Link in New Tab", 1}, {"Copy Link", 2}}, {120, 120}, {800, 600}, darkTheme, &dummy);
                    DrawList cmOut;
                    cm.draw(safarium::contextMenuAppearance(mc), cmOut, &dummy);
                    check(!cmOut.glassOverlay.empty() && cmOut.glassOverlay.front().menuSurface == 1u &&
                          cmOut.glassOverlay.front().blurMix >= .90f && cmOut.glassOverlay.front().blurMix < 1.f &&
                          cmOut.glassOverlay.front().fillColor.w <= expectedMaxFillA &&
                          cmOut.glassOverlay.front().faceBlack <= .19f &&
                          cmOut.glassOverlay.front().saturation >= 1.45f,
                          "ContextMenu uses vibrant glassy translucent menuSurface==1u in both light and dark themes");
                }

                // Batch 2 regression: Address bar inline suggestion auto-fill (prefix unselected, remainder + descriptor selected, leading icon override, top restore).
                {
                    BrowserToolbar acBar;
                    std::string proto = "https";
                    acBar.tabs = {{"Google", proto + "://www.google.com/"}};
                    acBar.selected = 0;
                    acBar.layout(1253, 903);
                    acBar.focusAddress();
                    acBar.tick(0.25f);
                    acBar.setAddressCompletion("fast.com", 1, " — Internet Speed Test | Fast.com", true, {}, "sf:globe");
                    check(acBar.addressEditorText() == "fast.com" &&
                          acBar.addressSelectionStart() == 1 &&
                          acBar.addressSelectionEnd() == 8 &&
                          acBar.addressHasSelection() &&
                          acBar.addressCompletion.suffixSelected,
                          "Top Hit auto-fill keeps typed prefix unselected and selects completed domain + inline title suffix");
                    ElementContext acCtx{}; acCtx.vpW = 1253; acCtx.vpH = 903; acCtx.windowActive = true;
                    DrawList acOut;
                    acBar.draw(acCtx, acOut, dummy);
                    bool sawFullDomain = false, sawDescriptor = false, sawLeadingGlobe = false;
                    for (const auto& tc : acOut.texts) {
                        if (tc.text == "fast.com") sawFullDomain = true;
                        if (tc.text.find(" — Internet Speed Test") == 0) sawDescriptor = true;
                        if (tc.text == "sf:globe") sawLeadingGlobe = true;
                    }
                    check(sawFullDomain && sawDescriptor && sawLeadingGlobe,
                          "Focused address pill draws auto-filled domain, inline descriptor suffix, and overridden leading icon");

                    // Search suggestion row switches leading icon to magnifyingglass and draws ' — Search Google' suffix.
                    acBar.setAddressCompletion("fixbet", 1, " — Search Google", true, {}, "sf:magnifyingglass");
                    DrawList srchOut;
                    acBar.draw(acCtx, srchOut, dummy);
                    bool sawSearchText = false, sawSearchSfx = false, sawMag = false;
                    for (const auto& tc : srchOut.texts) {
                        if (tc.text == "fixbet") sawSearchText = true;
                        if (tc.text == " — Search Google") sawSearchSfx = true;
                        if (tc.text == "sf:magnifyingglass") sawMag = true;
                    }
                    check(sawSearchText && sawSearchSfx && sawMag,
                          "Search suggestion auto-fill swaps leading icon to magnifyingglass and highlights ' — Search Google'");

                    // UpArrow past Row 0 restores original typed query with no selection + ghost suffix.
                    acBar.setAddressCompletion("f", 1, " — Search Google", false, {}, "sf:magnifyingglass");
                    check(acBar.addressEditorText() == "f" && !acBar.addressHasSelection() &&
                          !acBar.addressCompletion.suffixSelected,
                          "Restoring above Row 0 clears selection while keeping ghost search suffix");

                    // Typing a character replaces selected completion cleanly and clears stale suffix.
                    acBar.setAddressCompletion("fast.com", 1, " — Internet Speed Test | Fast.com", true, {}, "sf:globe");
                    auto typeA = InputEvent::signal(InputEvent::KeyDown);
                    typeA.text = "a";
                    acBar.input(typeA);
                    check(acBar.addressEditorText() == "fa" && acBar.addressCompletion.suffix.empty(),
                          "Typing over inline completion replaces selected remainder and clears stale completion suffix");

                    // PlatformApp::isMaximizeButton defaults to false unless overridden by window chrome.
                    struct DummyPlatformApp : PlatformApp {
                        WindowConfig cfg{};
                        const WindowConfig& windowConfig() const override { return cfg; }
                        void setViewport(float, float) override {}
                        void tick(float) override {}
                        void buildDrawList(DrawList&, Renderer&) override {}
                        void onInput(const InputEvent&) override {}
                        void setWindowActionCallback(std::function<void(int)>) override {}
                        bool isEmptyTitlebar(float, float) const override { return false; }
                    } dummyApp;
                    check(!dummyApp.isMaximizeButton(40.f, 16.f),
                          "PlatformApp::isMaximizeButton defaults to false");

                    // Start Page Favorites & boxes roundness parity
                    check(std::abs(safarium::Metrics::kFavIconRadius - safarium::Metrics::kFavIconSize * 0.33f) < 0.01f &&
                          std::abs(safarium::Metrics::kRecentCardRadius - 22.0f) < 0.01f &&
                          std::abs(safarium::Metrics::kPrivacyCardRadius - 22.0f) < 0.01f,
                          "Start Page metrics match 0.33f squircle radius and 22pt card roundness");

                    // Addressbar Popover stays isolated on its frosted blurMix == 1.0f & higher fill alpha (untouched by glassy popovers/menus)
                    for (bool darkTheme : {false, true}) {
                        BrowserToolbar apBar;
                        apBar.tabs = {{"Start Page", ""}};
                        apBar.selected = 0;
                        apBar.drawAddressContent = [](const ElementContext&, DrawList&, Rect) {};
                        apBar.layout(1200, 800);
                        apBar.focusAddress();
                        for (int s = 0; s < 20; ++s) apBar.tick(1.f / 60.f);
                        ElementContext apCtx{}; apCtx.vpW = 1200; apCtx.vpH = 800; apCtx.darkMode = darkTheme; apCtx.windowActive = true;
                        DrawList apOut;
                        apBar.draw(apCtx, apOut, dummy);
                        bool sawIsolatedFrostedAddressPopover = false;
                        const float expectedFillA = darkTheme ? .34f : .42f;
                        const float expectedFaceBlack = darkTheme ? .11f : .32f;
                        for (const auto& g : apOut.glassOverlay) {
                            if (g.menuSurface >= 1u && g.blurMix == 1.f &&
                                std::abs(g.fillColor.w - expectedFillA) < .002f &&
                                std::abs(g.faceBlack - expectedFaceBlack) < .002f)
                                sawIsolatedFrostedAddressPopover = true;
                        }
                        check(sawIsolatedFrostedAddressPopover, "Addressbar/Suggestions Popover retains isolated full-frost appearance");
                    }

                    // Dragging an unselected background tab switches to it FIRST, then starts drag from its new active state:
                    // 1) Compact BrowserToolbar
                    {
                        BrowserToolbar dragBar;
                        dragBar.tabs = {{"Tab Zero", "https://a.test/"}, {"Tab One", "https://b.test/"}, {"Tab Two", "https://c.test/"}};
                        dragBar.selected = 0;
                        dragBar.layout(1200, 800);
                        const Rect bgRectBefore = dragBar.tabRect(2);
                        int switchedTo = -1;
                        dragBar.onAction = [&](BrowserToolbar::Action a, int idx) { if (a == BrowserToolbar::Action::Select) switchedTo = idx; };
                        auto md = InputEvent::signal(InputEvent::MouseDown);
                        md.x = bgRectBefore.center().x; md.y = bgRectBefore.center().y;
                        dragBar.input(md);
                        check(dragBar.selected == 0 && !dragBar.dragging(), "Initial press on background tab waits for drag threshold before switching");
                        auto mv = InputEvent::signal(InputEvent::MouseMove);
                        mv.x = md.x - 16.f; mv.y = md.y;
                        dragBar.input(mv);
                        check(dragBar.selected == 2 && switchedTo == 2 && dragBar.dragging() && dragBar.draggedTab() == 2,
                              "Compact tab bar switches to background tab first, then begins drag from new active state");
                        auto mu = InputEvent::signal(InputEvent::MouseUp);
                        mu.x = mv.x; mu.y = mv.y;
                        dragBar.input(mu);
                    }
                    // 2) SeparateStrip
                    {
                        BrowserToolbar sepBar;
                        sepBar.tabLayout = "separate";
                        sepBar.tabs = {{"Tab Zero", "https://a.test/"}, {"Tab One", "https://b.test/"}, {"Tab Two", "https://c.test/"}};
                        sepBar.selected = 0;
                        sepBar.layout(1200, 800);
                        safarium::SeparateStrip strip;
                        strip.layout({0, 52, 1200, 34}, sepBar);
                        const Rect bgRect = strip.tabRect(2);
                        int switchedTo = -1;
                        sepBar.onAction = [&](BrowserToolbar::Action a, int idx) { if (a == BrowserToolbar::Action::Select) switchedTo = idx; };
                        auto md = InputEvent::signal(InputEvent::MouseDown);
                        md.x = bgRect.center().x; md.y = bgRect.center().y;
                        strip.input(md, sepBar);
                        auto mv = InputEvent::signal(InputEvent::MouseMove);
                        mv.x = md.x - 18.f; mv.y = md.y;
                        strip.input(mv, sepBar);
                        check(sepBar.selected == 2 && switchedTo == 2 && strip.dragging(),
                              "Separate tab strip switches to background tab first, then starts drag from new active state");
                        auto mu = InputEvent::signal(InputEvent::MouseUp);
                        mu.x = mv.x; mu.y = mv.y;
                        strip.input(mu, sepBar);
                    }
                    // 3) VerticalRail
                    {
                        BrowserToolbar vBar;
                        vBar.tabLayout = "vertical";
                        vBar.tabs = {{"Tab Zero", "https://a.test/"}, {"Tab One", "https://b.test/"}, {"Tab Two", "https://c.test/"}};
                        vBar.selected = 0;
                        vBar.layout(1200, 800);
                        safarium::VerticalRail rail;
                        rail.layout({0, 52, 52, 748}, vBar);
                        for (int s = 0; s < 15; ++s) rail.tick(1.f / 60.f);
                        const Rect bgRow = rail.tabRect(2);
                        int switchedTo = -1;
                        vBar.onAction = [&](BrowserToolbar::Action a, int idx) { if (a == BrowserToolbar::Action::Select) switchedTo = idx; };
                        auto md = InputEvent::signal(InputEvent::MouseDown);
                        md.x = bgRow.center().x; md.y = bgRow.center().y;
                        rail.input(md, vBar);
                        auto mv = InputEvent::signal(InputEvent::MouseMove);
                        mv.x = md.x; mv.y = md.y + 18.f;
                        rail.input(mv, vBar);
                        check(vBar.selected == 2 && switchedTo == 2 && rail.dragging(),
                              "Vertical tab rail switches to background tab first, then starts drag from new active state");
                        auto mu = InputEvent::signal(InputEvent::MouseUp);
                        mu.x = mv.x; mu.y = mv.y;
                        rail.input(mu, vBar);
                    }

                    // 4) Smooth animated background-tab drag morph + effortless 14-tab crowded reordering (both directions)
                    {
                        BrowserToolbar crowd;
                        crowd.tabs.clear();
                        for (int k = 0; k < 14; ++k)
                            crowd.tabs.push_back({"Tab " + std::to_string(k), "https://t" + std::to_string(k) + ".example/"});
                        crowd.selected = 0;
                        crowd.layout(1200, 800);
                        const float preActiveW = crowd.tabRect(0).w;
                        const Rect preBg6 = crowd.tabRect(6);
                        check(preActiveW > 200.f && preBg6.w < 60.f, "Crowded 14-tab bar has wide active pill and narrow background tabs");

                        auto sendCrowd = [&](InputEvent::Type type, float x, float y) {
                            auto e = InputEvent::signal(type);
                            e.x = x; e.y = y;
                            crowd.input(e);
                        };
                        auto liftedCardWidth = [&]() {
                            ElementContext ec{}; ec.vpW = 1200; ec.vpH = 800; ec.windowActive = true;
                            DrawList dl;
                            crowd.draw(ec, dl, dummy);
                            return dl.glassOverlay.empty() ? 0.f : dl.glassOverlay.back().shapes[0].hx * 2.f;
                        };

                        // Frame 0 right as background Tab 6 crosses the 5pt drag threshold: zero abrupt width jump!
                        sendCrowd(InputEvent::MouseDown, preBg6.center().x, preBg6.center().y);
                        sendCrowd(InputEvent::MouseMove, preBg6.center().x + 6.f, preBg6.center().y);
                        const auto v0 = crowd.captureVisualTabRects();
                        const float w0 = liftedCardWidth();
                        check(crowd.selected == 6 && crowd.dragging() &&
                              std::abs(v0[0].w - preActiveW) < 1.f &&
                              std::abs(w0 - (preBg6.w - 5.f)) < 2.f,
                              "Background tab drag frame 0 starts at exact narrow width without 1-frame snap");

                        crowd.tick(.07f);
                        const auto vMid = crowd.captureVisualTabRects();
                        const float wMid = liftedCardWidth();
                        crowd.tick(.20f);
                        const float wEnd = liftedCardWidth();
                        const auto equal = crowd.captureVisualTabRects();
                        check(vMid[0].w < preActiveW && vMid[0].w > equal[0].w &&
                              wMid > w0 && wMid < wEnd, "Pickup eases into equal slots without overshooting");
                        for (const Rect slot : equal)
                            check(std::abs(wEnd + 5 - slot.w) < .1f,
                                  "Lifted tab must match neighboring slots after the glass transform");

                        // Drag right across narrow tabs all the way to the rightmost slot (index 13).
                        const float rightEnd = crowd.tabRect(13).right() - 6.f;
                        for (float x = preBg6.center().x + 12.f; x <= rightEnd; x += 14.f) {
                            sendCrowd(InputEvent::MouseMove, x, preBg6.center().y);
                            crowd.tick(1.f / 120.f);
                        }
                        sendCrowd(InputEvent::MouseMove, rightEnd, preBg6.center().y);
                        sendCrowd(InputEvent::MouseUp, rightEnd, preBg6.center().y);
                        check(crowd.selected == 13 && crowd.tabs[13].title == "Tab 6",
                              "Crowded tab drag smoothly reorders background tab all the way to rightmost narrow slot");
                        check(std::abs(crowd.captureVisualTabRects()[13].w - wEnd - 5) < .1f,
                              "Release starts at the lifted width");
                        crowd.tick(.05f);
                        const float landing = crowd.captureVisualTabRects()[13].w;
                        check(landing > wEnd + 5 && landing < crowd.tabRect(13).w,
                              "The active field widens only after release");
                        crowd.tick(.25f);

                        for (bool reduced : {false, true}) {
                            crowd.setReducedMotion(reduced);
                            const auto active = crowd.tabRect(13);
                            sendCrowd(InputEvent::MouseDown, active.center().x, active.center().y);
                            sendCrowd(InputEvent::MouseMove, active.center().x - 16, active.center().y);
                            if (!reduced) {
                                const float start = liftedCardWidth();
                                crowd.tick(.05f);
                                check(liftedCardWidth() < start && liftedCardWidth() > wEnd,
                                      "Active address width shrinks smoothly on pickup");
                            }
                            crowd.tick(.3f);
                            check(std::abs(liftedCardWidth() - wEnd) < .1f, "Active tab stays at peer width");
                            crowd.input(InputEvent::signal(InputEvent::Cancel));
                            if (!reduced) check(std::abs(crowd.captureVisualTabRects()[13].w - wEnd - 5) < .1f,
                                                "Cancellation starts at the held width");
                            crowd.tick(.3f);
                            check(!crowd.dragging() && std::abs(crowd.captureVisualTabRects()[13].w - active.w) < .1f,
                                  "Cancelling restores the active address width");
                        }
                        crowd.setReducedMotion(false);
                        // Drag another background tab all the way left.
                        const Rect preBg10 = crowd.tabRect(10);
                        const float leftEnd = crowd.tabRect(0).x + 6.f;
                        sendCrowd(InputEvent::MouseDown, preBg10.center().x, preBg10.center().y);
                        for (float x = preBg10.center().x - 8.f; x >= leftEnd; x -= 14.f) {
                            sendCrowd(InputEvent::MouseMove, x, preBg10.center().y);
                            crowd.tick(1.f / 120.f);
                        }
                        sendCrowd(InputEvent::MouseMove, leftEnd, preBg10.center().y);
                        sendCrowd(InputEvent::MouseUp, leftEnd, preBg10.center().y);
                        check(crowd.selected == 0 && crowd.tabs[0].title == "Tab 11",
                              "Crowded tab drag smoothly reorders narrow background tab all the way to leftmost slot");
                    }

                    {
                        BrowserToolbar pinned;
                        pinned.tabs = {{"First", "https://a.example"}, {"Second", "https://b.example"},
                                       {"Third", "https://c.example"}, {"Fourth", "https://d.example"}};
                        pinned.tabs[0].pinned = pinned.tabs[1].pinned = true;
                        pinned.selected = 0;
                        pinned.layout(1200, 800);
                        const auto point = pinned.tabRect(0).center();
                        auto event = InputEvent::signal(InputEvent::MouseDown);
                        event.x = point.x; event.y = point.y;
                        pinned.input(event);
                        event.type = InputEvent::MouseMove;
                        event.x = pinned.tabRect(3).center().x;
                        pinned.input(event);
                        pinned.tick(.3f);
                        const auto slots = pinned.captureVisualTabRects();
                        check(pinned.dragging() && std::abs(slots[0].w - slots[1].w) < .01f &&
                              slots[0].w <= 36 && slots[2].w > slots[1].w,
                              "An active pin matches other pins during reorder");
                        event.type = InputEvent::MouseUp;
                        pinned.input(event);
                        check(pinned.selected == 1 && pinned.tabs[1].title == "First",
                              "A pin cannot be reordered across a group boundary");
                    }

                    // 5) OverlayChromeKeeper preserves pre-overlay toolbar color across lightbox open, early OnPaint IPC race,
                    //    zoom inside open lightbox, and resumes live sampling on close & navigation.
                    {
                        safarium::OverlayChromeKeeper keeper;
                        const safarium::OverlayChromeKeeper::Color lightPage{1.f, 1.f, 1.f, 1.f};
                        const safarium::OverlayChromeKeeper::Color darkScrim{0.32f, 0.32f, 0.33f, 1.f};
                        const safarium::OverlayChromeKeeper::Color scrolledHeader{0.94f, 0.95f, 0.97f, 1.f};
                        const safarium::OverlayChromeKeeper::Color nextDarkSite{0.08f, 0.08f, 0.09f, 1.f};

                        auto c0 = keeper.resolve(lightPage, 1, 0.f, false, 10.0);
                        check(std::abs(c0.r - 1.f) < .001f, "Initial frame commits pre-overlay light page color");

                        // Simulate CEF OnPaint of dark lightbox arriving 16ms BEFORE sx.telemetry(viewportOverlay=true) at zero scroll.
                        (void)keeper.resolve(darkScrim, 1, 0.f, false, 10.016);
                        auto cLocked = keeper.resolve(darkScrim, 1, 0.f, true, 10.024);
                        check(std::abs(cLocked.r - 1.f) < .001f && std::abs(cLocked.g - 1.f) < .001f,
                              "Lightbox overlay preserves pre-overlay light toolbar color even if OnPaint arrived 1 frame early");

                        // Zooming / panning inside the open lightbox keeps the pre-overlay toolbar color preserved.
                        auto cZoomed = keeper.resolve({0.22f, 0.22f, 0.24f, 1.f}, 1, 140.f, true, 12.5);
                        check(std::abs(cZoomed.r - 1.f) < .001f,
                              "Zooming inside an open image lightbox keeps the pre-overlay toolbar color");

                        // Closing the lightbox resumes live top-edge sampling immediately.
                        auto cClosed = keeper.resolve(scrolledHeader, 1, 220.f, false, 13.0);
                        check(std::abs(cClosed.r - scrolledHeader.r) < .001f,
                              "Closing the lightbox immediately resumes live page top-edge color");

                        // Navigating to a new page resets saved chrome color immediately.
                        auto cNav = keeper.resolve(nextDarkSite, 2, 0.f, false, 14.0);
                        check(std::abs(cNav.r - nextDarkSite.r) < .001f,
                              "New navigation resets OverlayChromeKeeper and adopts new page color immediately");

                        // Initial tab arrival while an overlay is already open seeds from underlying pageBackground.
                        safarium::OverlayChromeKeeper freshOverlay;
                        auto cOverlayInit = freshOverlay.resolve(darkScrim, 5, 0.f, true, 15.0, lightPage);
                        check(std::abs(cOverlayInit.r - 1.f) < .001f && std::abs(cOverlayInit.g - 1.f) < .001f,
                              "Initial overlay frame seeds toolbar color from underlying page background instead of dark scrim");

                        // Contrast guard: cached appearance never leaves black ink on a dark backdrop
                        // or white ink on a light backdrop, while preserving mid-luma hysteresis.
                        check(safarium::resolveToolbarDarkAppearance(Vec4::hex(0x000000), false),
                              "Pure black backdrop forces dark toolbar appearance even if cached appearance was light");
                        check(safarium::resolveToolbarDarkAppearance(Vec4::hex(0x1c1c1e), false),
                              "Dark #1c1c1e backdrop forces dark toolbar appearance even if cached appearance was light");
                        check(!safarium::resolveToolbarDarkAppearance(Vec4::hex(0xffffff), true),
                              "Pure white backdrop forces light toolbar appearance even if cached appearance was dark");
                        check(!safarium::resolveToolbarDarkAppearance(Vec4::hex(0xf2f2f7), true),
                              "Light #f2f2f7 backdrop forces light toolbar appearance even if cached appearance was dark");
                        check(safarium::resolveToolbarDarkAppearance(Vec4::hex(0x7e7e7e), true) &&
                              !safarium::resolveToolbarDarkAppearance(Vec4::hex(0x7e7e7e), false),
                              "Mid-luma backdrop preserves cached fixed toolbar appearance");
                        check(safarium::resolveToolbarDarkAppearance(Vec4::hex(0x606060), std::nullopt) &&
                              !safarium::resolveToolbarDarkAppearance(Vec4::hex(0x909090), std::nullopt),
                              "Unset fixed appearance matches perceived luminance threshold");

                        // Private mode 2-tab toolbar on a #000000 backdrop with guarded appearance
                        // must emit crisp light ink for Private label, right-side icons, and unselected tab text.
                        BrowserToolbar privBar;
                        privBar.privateMode = true;
                        privBar.tabs = {
                            {"Google", "https://www.google.com/", {}},
                            {"Dark Overlay Page", "https://example.com/", {}}
                        };
                        privBar.selected = 1;
                        privBar.layout(1200.f, 800.f);
                        ElementContext privCtx{};
                        privCtx.darkMode = safarium::resolveToolbarDarkAppearance(Vec4::hex(0x000000), false);
                        privCtx.adaptToBackdrop(Vec4::hex(0x000000));
                        DrawList privDl;
                        Renderer privRenderer;
                        privBar.draw(privCtx, privDl, privRenderer, nullptr, false);
                        auto isLightInk = [](Vec4 col) { return col.x > 0.7f && col.y > 0.7f && col.z > 0.7f && col.w > 0.3f; };
                        bool sawLightPrivate = false, sawLightUnselected = false;
                        for (const auto& t : privDl.texts) {
                            if (t.text == "Private" && isLightInk(t.color)) sawLightPrivate = true;
                            if (t.text.find("Google") != std::string::npos && isLightInk(t.color)) sawLightUnselected = true;
                        }
                        check(sawLightPrivate && sawLightUnselected,
                              "Private mode toolbar on #000000 backdrop renders light ink for Private label and unselected tab");
                    }

                    // 6) FullscreenZoom 1:1 parity with Swift FullscreenVideoZoom.swift:
                    //    pinch zoom in, double-tap SmartMagnify toggle, rubber-band sub-1x hold while 2 fingers rest,
                    //    re-pinch continuation from held rubber-band, finger release snap-back, and zoomed pan.
                    {
                        safarium::FullscreenZoom fz;
                        auto mkMag = [](float mag, ScrollPhase ph, float x = 500.f, float y = 300.f,
                                        int fingers = -1) {
                            InputEvent e;
                            e.type = InputEvent::Magnify;
                            e.magnification = mag;
                            e.phase = ph;
                            e.x = x;
                            e.y = y;
                            if (fingers >= 0) {
                                e.contactSource = GestureContactSource::PhysicalIndirect;
                                e.contactCount = fingers;
                            }
                            return e;
                        };
                        auto mkContacts = [](int count, ScrollPhase ph = ScrollPhase::Changed) {
                            InputEvent e;
                            e.type = InputEvent::GestureContacts;
                            e.contactSource = GestureContactSource::PhysicalIndirect;
                            e.contactCount = count;
                            e.phase = ph;
                            return e;
                        };

                        // SmartMagnify toggles 1.0 -> 2.5 -> 1.0 with focal point and animated flag
                        InputEvent dbl;
                        dbl.type = InputEvent::SmartMagnify;
                        dbl.x = 250.f;
                        dbl.y = 150.f;
                        auto a1 = fz.input(dbl, 1000.f, 600.f);
                        check(a1.consumed && std::abs(fz.scale() - 2.5f) < .001f &&
                              a1.script.find("z(2.5,0.25,0.25,1)") != std::string::npos,
                              "SmartMagnify zooms fullscreen video to 2.5x around cursor focal point");

                        // Precise 2-finger pan works while zoomed > 1x
                        InputEvent pan;
                        pan.type = InputEvent::Scroll;
                        pan.precise = true;
                        pan.dx = 100.f;
                        pan.dy = -60.f;
                        auto ap = fz.input(pan, 1000.f, 600.f);
                        check(ap.consumed && ap.script.find("pan(0.1,-0.1)") != std::string::npos,
                              "Two-finger precise scroll pans fullscreen video when zoomed in");

                        auto a2 = fz.input(dbl, 1000.f, 600.f);
                        check(a2.consumed && std::abs(fz.scale() - 1.f) < .001f &&
                              a2.script.find("z(1,0.25,0.25,1)") != std::string::npos,
                              "Second SmartMagnify smoothly resets fullscreen video zoom back to 1x");

                        // Sub-1x rubber-band stays compressed while 2 physical fingers remain resting on trackpad
                        (void)fz.input(mkContacts(2, ScrollPhase::Began), 1000.f, 600.f);
                        (void)fz.input(mkMag(-0.20f, ScrollPhase::Began, 500.f, 300.f, 2), 1000.f, 600.f);
                        auto rb = fz.input(mkMag(-0.15f, ScrollPhase::Changed, 500.f, 300.f, 2), 1000.f, 600.f);
                        const float heldScale = fz.scale();
                        check(rb.consumed && heldScale < 0.96f && heldScale >= 0.82f,
                              "Pinching below 1x compresses fullscreen video along Swift rubber-band curve");

                        auto endHeld = fz.input(mkMag(0.f, ScrollPhase::Ended, 500.f, 300.f, 2), 1000.f, 600.f);
                        check(endHeld.consumed && endHeld.script.empty() && std::abs(fz.scale() - heldScale) < .001f,
                              "Magnify Ended while 2 fingers stay touching holds rubber-band without premature snap-back");

                        // Scroll drift while rubber-banding is swallowed cleanly
                        auto drift = fz.input(pan, 1000.f, 600.f);
                        check(drift.consumed && drift.script.empty(),
                              "Stray scroll drift is swallowed while fullscreen video is rubber-banding");

                        // Re-pinching while 2 fingers never lifted continues seamlessly from held raw scale
                        auto cont = fz.input(mkMag(-0.10f, ScrollPhase::Began, 500.f, 300.f, 2), 1000.f, 600.f);
                        check(cont.consumed && fz.scale() < heldScale,
                              "Resuming pinch while 2 fingers stayed down continues smoothly from held rubber-band");
                        (void)fz.input(mkMag(0.f, ScrollPhase::Ended, 500.f, 300.f, 2), 1000.f, 600.f);

                        // Lifting a finger (<2 contacts) springs back to 1x with animation
                        auto lift = fz.input(mkContacts(1, ScrollPhase::Changed), 1000.f, 600.f);
                        check(!lift.consumed && std::abs(fz.scale() - 1.f) < .001f &&
                              lift.script.find("z(1,0.5,0.5,1)") != std::string::npos,
                              "Lifting fingers after held rubber-band animates fullscreen video back to 1x");
                    }

                    // 7) Toolbar Glass Mode HDR parity with Default Mode (active tab resting HDR, recessed track cap, and toolbar backdrop lens headroom).
                    {
                        BrowserToolbar hdrBar;
                        hdrBar.tabs = {{"Example", "https://example.com"}, {"Other", "https://other.example"}};
                        hdrBar.selected = 0;
                        hdrBar.layout(1120, 760);

                        auto findActiveTabCmd = [](const DrawList& dl) -> const GlassCmdGPU* {
                            for (const auto& g : dl.glassMain) {
                                if (g.shapeCount == 1 && g.tabContact > 0.9f) return &g;
                            }
                            return nullptr;
                        };
                        auto findTrackCmd = [](const DrawList& dl) -> const GlassCmdGPU* {
                            for (const auto& g : dl.glassMain) {
                                if (g.shapeCount == 1 && g.tabContact == 0.f && g.shapes[0].hx > 120.f && g.refractionAmount > 0.f) return &g;
                            }
                            return nullptr;
                        };

                        for (bool native : {false, true}) {
                            hdrBar.nativeToolbarBackdrop = native;
                            for (bool frosted : {false, true}) {
                                ElementContext dark{};
                                dark.vpW = 1120; dark.vpH = 760;
                                dark.windowActive = dark.darkMode = true;
                                dark.frostedToolbar = frosted;
                                DrawList list;
                                hdrBar.draw(dark, list, dummy);
                                const auto center = hdrBar.tabRect(0).center();
                                const auto tab = std::find_if(list.glassMain.begin(), list.glassMain.end(),
                                    [center](const auto& g) {
                                        return g.shapeCount == 1 && g.tabContact > 0.f &&
                                               std::abs(g.shapes[0].cx - center.x) < 1.f &&
                                               std::abs(g.shapes[0].cy - center.y) < 1.f;
                                    });
                                check(tab != list.glassMain.end() && tab->rimHighlightAmount > 0.f &&
                                      tab->fillColor.x * tab->fillColor.w + tab->faceBlack > .05f &&
                                      (tab->faceWhite - tab->faceBlack) * (1.f - tab->fillColor.w) >= .8f,
                                      "Dark active web tab lifts the face while retaining the rim and page color");
                            }
                        }
                        hdrBar.nativeToolbarBackdrop = false;

                        // Default (Frosted) Mode on HDR display
                        ElementContext defCtx{};
                        defCtx.vpW = 1120; defCtx.vpH = 760;
                        defCtx.windowActive = true;
                        defCtx.frostedToolbar = true;
                        defCtx.displayHeadroom = 2.0f;
                        DrawList defaultDL;
                        drawToolbarBackdrop(defCtx, defaultDL, {0.f, 0.f, 1120.f, 52.f}, false, 6.f, Vec4::hex(0xededf0, .65f), 1.f);
                        hdrBar.draw(defCtx, defaultDL, dummy);
                        const GlassCmdGPU* defaultTab = findActiveTabCmd(defaultDL);
                        check(defaultTab != nullptr &&
                              defaultTab->rimHighlightAmount > .22f &&
                              defaultTab->fillColor.w <= 0.72f &&
                              std::abs(defaultTab->hdrRestingExposure - 260.3f / 203.f) < .005f &&
                              defaultTab->hdrRestingSheenOpacity == .26f &&
                              defaultTab->hdrRestingRimStrength >= .90f &&
                              defaultTab->hdrMaxHeadroom >= 1.114f,
                              "Light active tab reserves HDR headroom for both horizontal reflections");
                        auto limited = defCtx;
                        limited.displayHeadroom = 1.12f;
                        DrawList limitedDL;
                        hdrBar.draw(limited, limitedDL, dummy);
                        const auto* limitedTab = findActiveTabCmd(limitedDL);
                        check(limitedTab && limitedTab->hdrRestingExposure == limited.displayHeadroom &&
                              limitedTab->hdrMaxHeadroom <= toolbarGlassCeiling(*limitedTab, limited.displayHeadroom),
                              "Active tab reflections stay within the display's available headroom");
                        auto sdr = defCtx;
                        sdr.displayHeadroom = 1.f;
                        DrawList sdrDL;
                        hdrBar.draw(sdr, sdrDL, dummy);
                        const auto* sdrTab = findActiveTabCmd(sdrDL);
                        check(sdrTab && defaultTab && sdrTab->rimHighlightAmount == defaultTab->rimHighlightAmount &&
                              sdrTab->hdrMaxHeadroom == 1.f && sdrTab->hdrRestingExposure == 1.f,
                              "Light active tab retains the bevel with no HDR headroom");

                        // Native glass is already composited behind Metal.
                        // Keep strong live backdrop transmission while applying
                        // calibrated HDR face (~217 nits) and lip (~260 nits) lift.
                        hdrBar.nativeToolbarBackdrop = true;
                        for (auto material : {sdr, defCtx}) {
                            DrawList live;
                            hdrBar.draw(material, live, dummy);
                            const auto* lens = findActiveTabCmd(live);
                            const bool hdrExpected = material.displayHeadroom > 1.02f;
                            check(lens &&
                                  (hdrExpected ? std::abs(lens->hdrRestingSheenOpacity - .27f) < .005f
                                               : lens->hdrRestingSheenOpacity == 0.f) &&
                                  (hdrExpected ? std::abs(lens->hdrRestingExposure - 1.11f) < .005f
                                               : lens->hdrRestingExposure == 1.f) &&
                                  lens->rimHighlightAmount > 0.f &&
                                  (lens->faceWhite - lens->faceBlack) * (1.f - lens->fillColor.w) >= .65f,
                                  "Live address field transmits the native inset on SDR and HDR");
                        }
                        hdrBar.focusAddress();
                        DrawList focusedLive;
                        hdrBar.draw(defCtx, focusedLive, dummy);
                        const auto* focusedLens = findActiveTabCmd(focusedLive);
                        check(focusedLens &&
                              std::abs(focusedLens->hdrRestingExposure - 260.3f / 203.f) < .005f &&
                              focusedLens->hdrRestingSheenOpacity == .26f &&
                              focusedLens->hdrRestingRimStrength >= .90f &&
                              focusedLens->hdrMaxHeadroom >= 1.114f,
                              "Focused light active tab keeps 217-nit face and 260-nit lip HDR glow while editing");
                        auto escFocused = InputEvent::signal(InputEvent::KeyDown);
                        escFocused.keyCode = KeyCode::Escape;
                        hdrBar.input(escFocused);
                        hdrBar.nativeToolbarBackdrop = false;

                        // Light Start Page active tab keeps calibrated 193-nit face and 276-nit HDR lips.
                        {
                            BrowserToolbar spBar;
                            spBar.tabs.front().address = "https://example.com/";
                            spBar.tabs.push_back({"Start Page", {}});
                            spBar.selected = 1;
                            spBar.layout(1120.f, 700.f);
                            DrawList spDL;
                            spBar.draw(defCtx, spDL, dummy);
                            const auto* spTab = findActiveTabCmd(spDL);
                            check(spTab &&
                                  std::abs(spTab->hdrRestingExposure - 276.4f / 203.f) < .005f &&
                                  std::abs(spTab->hdrRestingSheenOpacity - .10f) < .005f &&
                                  spTab->hdrRestingRimStrength >= .95f &&
                                  spTab->hdrMaxHeadroom >= 1.14f,
                                  "Light Start Page active tab keeps calibrated HDR face and specular lips");
                        }

                        // Glass (Refractive) Mode on HDR display
                        ElementContext glassCtx = defCtx;
                        glassCtx.frostedToolbar = false;
                        DrawList glassDL;
                        drawToolbarBackdrop(glassCtx, glassDL, {0.f, 0.f, 1120.f, 52.f}, true, 6.f, Vec4::hex(0xededf0, .06f), 1.f);
                        hdrBar.draw(glassCtx, glassDL, dummy);
                        const GlassCmdGPU* glassTab = findActiveTabCmd(glassDL);
                        const GlassCmdGPU* glassTrack = findTrackCmd(glassDL);
                        check(!glassDL.glassMain.empty() && glassDL.glassMain.front().hdrMaxHeadroom > 1.05f,
                              "Glass mode toolbar lens preserves EDR headroom ceiling");
                        check(glassTrack != nullptr && glassTrack->hdrRestingSheenOpacity == 0.f &&
                              glassTrack->hdrMaxHeadroom <= 1.20f,
                              "Glass mode recessed tab track keeps resting sheen off and caps HDR rim below active tab");
                        check(glassTab != nullptr && defaultTab != nullptr &&
                              std::abs(glassTab->hdrRestingExposure - defaultTab->hdrRestingExposure) < .001f &&
                              std::abs(glassTab->hdrRestingSheenOpacity - defaultTab->hdrRestingSheenOpacity) < .001f &&
                              std::abs(glassTab->hdrRestingRimStrength - defaultTab->hdrRestingRimStrength) < .001f,
                              "Active tab HDR resting sheen, rim, and exposure in Glass mode match Default mode identically");
                    }

                    // 8) Address bar mid-URL editing preserves caret byte offset without jumping to end.
                    {
                        BrowserToolbar editBar;
                        editBar.tabs = {{"Repo", "https://example.org/user/repo"}};
                        editBar.selected = 0;
                        editBar.layout(1120, 760);
                        editBar.focusAddress();

                        auto sendKey = [&](uint32_t kc) {
                            auto ev = InputEvent::signal(InputEvent::KeyDown);
                            ev.keyCode = kc;
                            (void)editBar.input(ev);
                        };
                        auto sendText = [&](std::string s) {
                            auto ev = InputEvent::signal(InputEvent::KeyDown);
                            ev.text = std::move(s);
                            (void)editBar.input(ev);
                        };

                        // Collapse full selection to end, then step 5 chars left (before "/repo", byte 24).
                        sendKey(KeyCode::RightArrow);
                        for (int i = 0; i < 5; ++i) sendKey(KeyCode::LeftArrow);
                        check(editBar.addressCaretByte() == 24,
                              "Moving 5 chars left from end of URL places caret right before /repo");

                        // Updating visual suggestion hint must never touch editText or caret position.
                        editBar.setAddressVisualHint("https://example.org/user/repository");
                        check(editBar.addressCaretByte() == 24 && editBar.addressEditorText() == "https://example.org/user/repo",
                              "setAddressVisualHint keeps mid-URL caret and user text untouched");

                        // Typing mid-URL advances caret by 1 byte each keystroke even with visual hints refreshing.
                        sendText("s");
                        editBar.setAddressVisualHint("https://example.org/users/repository");
                        check(editBar.addressCaretByte() == 25 && editBar.addressEditorText() == "https://example.org/users/repo",
                              "Mid-URL typing inserts at caret without jumping to the end");

                        // Backspace mid-URL deletes before caret and preserves mid-URL caret.
                        sendKey(KeyCode::Backspace);
                        editBar.setAddressVisualHint("https://example.org/user/repository");
                        check(editBar.addressCaretByte() == 24 && editBar.addressEditorText() == "https://example.org/user/repo",
                              "Mid-URL Backspace keeps caret in place");

                        // ForwardDelete mid-URL deletes after caret ('/') and keeps caret at byte 24.
                        sendKey(KeyCode::ForwardDelete);
                        editBar.setAddressVisualHint("https://example.org/userrepo");
                        check(editBar.addressCaretByte() == 24 && editBar.addressEditorText() == "https://example.org/userrepo",
                              "Mid-URL ForwardDelete deletes next character without jumping caret");

                        // TopHit completion when typing at end + LeftArrow collapse + mid-word insert.
                        editBar.tabs[0].address = "";
                        editBar.focusAddress();
                        sendText("ex");
                        editBar.setAddressCompletion("example.org", 2);
                        check(editBar.addressEditorText() == "example.org",
                              "TopHit completion appends selected suffix when typing at end");
                        sendKey(KeyCode::LeftArrow);
                        editBar.setAddressVisualHint("example.org");
                        check(editBar.addressCaretByte() == 2,
                              "LeftArrow collapses TopHit selection to start of suffix without re-selecting");
                        sendText("-");
                        editBar.setAddressVisualHint("ex-ample.org");
                        check(editBar.addressCaretByte() == 3 && editBar.addressEditorText() == "ex-ample.org",
                              "Typing after collapsing TopHit inserts mid-string rather than jumping to end");
                    }

                    // 9) ContextMenu & DownloadPopover preserve exact live-glass transparency parameters.
                    {
                        ElementContext lightMenuCtx{};
                        lightMenuCtx.darkMode = false;
                        ContextMenu cm;
                        cm.open({120.f, 120.f}, {{"Open Image in New Tab", 1}, {"Copy Image", 2}}, 800.f, 600.f);
                        DrawList cmDL;
                        cm.draw(lightMenuCtx, cmDL, &dummy);
                        check(!cmDL.glassOverlay.empty(), "Light ContextMenu emits glassOverlay command");
                        if (!cmDL.glassOverlay.empty()) {
                            const auto& g = cmDL.glassOverlay.front();
                            check(std::abs(g.fillColor.w - 0.20f) < 0.005f &&
                                  std::abs(g.faceBlack - 0.18f) < 0.005f &&
                                  std::abs(g.saturation - 1.54f) < 0.01f &&
                                  std::abs(g.blurMix - 0.97f) < 0.01f,
                                  "Light ContextMenu preserves 65.6% live glass transmission (fillAlpha=0.20, faceBlack=0.18, sat=1.54, blurMix=0.97)");
                        }
                        DrawList dpDL;
                        (void)safarium::drawToolbarPopover(lightMenuCtx, dpDL, {280.f, 56.f, 260.f, 180.f}, {400.f, 44.f}, 1.0f);
                        check(!dpDL.glassOverlay.empty() && dpDL.glassOverlay.front().fillColor.w <= 0.24f,
                              "Light ToolbarPopover transparency stays untouched (fillAlpha <= 0.23)");

                        DownloadPopover dlPop;
                        DownloadPopover::Entry doneEntry;
                        doneEntry.name = "Archive.zip";
                        doneEntry.detail = "1.1 MB";
                        doneEntry.progress = 1.0f;
                        dlPop.entries.push_back(doneEntry);
                        dlPop.toggle();
                        dlPop.layout({440.f, 40.f}, 800.f, 600.f);
                        for (int step = 0; step < 60; ++step) dlPop.tick(1.f / 60.f);
                        DrawList popDraw;
                        dlPop.draw(lightMenuCtx, popDraw, dummy);
                        InputEvent rclick = InputEvent::signal(InputEvent::ContextMenu);
                        rclick.x = 440.f;
                        rclick.y = 112.f;
                        (void)dlPop.input(rclick);
                        check(dlPop.isContextMenuOpen() &&
                              dlPop.contextMenuBounds().w >= 122.f &&
                              dlPop.contextMenuBounds().w <= 165.f,
                              "Downloads right-click context menu fits 'Remove From List' tightly without 220pt dead whitespace");

                        // Privacy button is inactive in Tab Overview, and history/recent menus size to content.
                        BrowserToolbar ovBar;
                        ovBar.layout(1200.f, 700.f);
                        ovBar.setOverviewActive(true, true);
                        ovBar.layout(1200.f, 700.f);
                        const Rect privBtn = ovBar.actionButtonFrame(safarium::ToolbarItem::privacyReport);
                        int privClicks = 0;
                        ovBar.onCustomAction = [&](safarium::ToolbarItem item) {
                            if (item == safarium::ToolbarItem::privacyReport) ++privClicks;
                        };
                        if (privBtn.w > 0.f) {
                            InputEvent down = InputEvent::signal(InputEvent::MouseDown);
                            down.x = privBtn.center().x; down.y = privBtn.center().y;
                            ovBar.input(down);
                            InputEvent up = InputEvent::signal(InputEvent::MouseUp);
                            up.x = privBtn.center().x; up.y = privBtn.center().y;
                            ovBar.input(up);
                        }
                        check(privClicks == 0, "Privacy button is inactive in Tab Overview");

                        // GlassPress translates a capsule without deforming it.
                        safarium::GlassPress gp;
                        const Rect gpRect{100.f, 100.f, 96.f, 28.f};
                        InputEvent gpDown = InputEvent::signal(InputEvent::MouseDown);
                        gpDown.x = gpRect.center().x; gpDown.y = gpRect.center().y;
                        gp.input(gpDown);
                        InputEvent gpDrag = InputEvent::signal(InputEvent::MouseMove);
                        gpDrag.x = gpRect.center().x + 48.f; gpDrag.y = gpRect.center().y;
                        gp.input(gpDrag);
                        ElementContext gpCtx = lightMenuCtx;
                        gpCtx.mouse = {gpDrag.x, gpDrag.y};
                        gpCtx.time = 0.0f;
                        auto st0 = gp.button(gpCtx, gpRect, true, true);
                        gpCtx.time = 0.05f;
                        auto st1 = gp.button(gpCtx, gpRect, true, true);
                        (void)st0;
                        DrawList gpDL;
                        safarium::drawGlassCapsuleButton(gpCtx, gpDL, gpRect, "Import", st1);
                        check(!gpDL.glassOverlay.empty() &&
                              gpDL.glassOverlay.back().shapes[0].stretchX == 1.f &&
                              gpDL.glassOverlay.back().shapes[0].stretchY == 1.f &&
                              gpDL.glassOverlay.back().shapes[0].scale == 1.f &&
                              gpDL.glassOverlay.back().shapes[0].cx > gpRect.center().x,
                              "GlassPress keeps capsule dimensions during a drag");

                        // 10) Reader mode URL eligibility, fragment normalization, scripts, and active toolbar badge.
                        check(safarium::readerEligibleUrl("https://en.wikipedia.org/wiki/Father") &&
                              safarium::readerEligibleUrl("http://127.0.0.1:8080/article") &&
                              !safarium::readerEligibleUrl("safarium://start") &&
                              !safarium::readerEligibleUrl("chrome-extension://abc/index.html") &&
                              !safarium::readerEligibleUrl("about:blank") &&
                              !safarium::readerEligibleUrl(""),
                              "Reader eligibility accepts http/https documents and rejects internal URLs");
                        check(safarium::readerDocumentUrlKey("https://example.org/post#section-2") == "https://example.org/post" &&
                              safarium::readerDocumentUrlKey("https://example.org/post") == "https://example.org/post",
                              "Reader document key strips in-page hash fragments");
                        const auto availJs = safarium::readerAvailabilityScript();
                        const auto enterJs = safarium::readerEnterScript("", false, false, "sepia", "georgia");
                        const auto exitJs = safarium::readerExitScript(false);
                        const auto themeJs = safarium::readerSetThemeScript("sepia");
                        const auto fontJs = safarium::readerSetFontScript("georgia");
                        const auto darkJs = safarium::readerDarkModeSyncScript(true);
                        check(availJs.find("findReaderCandidate") != std::string::npos &&
                              enterJs.find("translate3d(0,calc(100vh + 48px),0)") != std::string::npos &&
                              enterJs.find("sr-open") != std::string::npos &&
                              enterJs.find("safarium-reader-controls") == std::string::npos &&
                              enterJs.find("sr-exiting") != std::string::npos &&
                              enterJs.find("transitionend") != std::string::npos &&
                              exitJs.find("__safariumReader?.hide(false)") != std::string::npos &&
                              themeJs.find("__safariumReaderSetTheme('sepia')") != std::string::npos &&
                              fontJs.find("__safariumReaderSetFont('georgia')") != std::string::npos &&
                              darkJs.find("__safariumReaderSetDark(true)") != std::string::npos,
                              "Reader mode scripts include availability finder, slide transitions, no floating HTML bar, and popover theme/font setters");

                        BrowserToolbar readerBar;
                        readerBar.tabs = {{"Father", "https://en.wikipedia.org/wiki/Father"}};
                        readerBar.selected = 0;
                        readerBar.layout(1000, 700);
                        readerBar.showReaderAvailableHint(0);
                        readerBar.tick(0.35f);
                        check(readerBar.readerAvailableHintAlpha(0) > 0.99f,
                              "Reader Available hint reaches full opacity after fade-in");
                        ElementContext readerCtx{};
                        readerCtx.vpW = 1000; readerCtx.vpH = 700; readerCtx.windowActive = true;
                        DrawList hintDL;
                        readerBar.draw(readerCtx, hintDL, dummy);
                        bool sawReaderHintText = false;
                        for (const auto& tc : hintDL.texts) {
                            if (tc.text == "Reader Available") sawReaderHintText = true;
                        }
                        check(sawReaderHintText, "Address bar draws 'Reader Available' announcement when Reader becomes available");
                        readerBar.tick(2.2f);
                        check(readerBar.readerAvailableHintAlpha(0) == 0.f,
                              "Reader Available announcement fades back out after ~2.35s");

                        readerBar.tabs[0].readerActive = true;
                        DrawList readerDL;
                        readerBar.draw(readerCtx, readerDL, dummy);
                        bool sawRightCap = false;
                        for (const auto& rc : readerDL.uiMainRects) {
                            if (rc.clipRect.w > 20.f && rc.clipRect.w <= 40.f && rc.fillColor.w > 0.8f) sawRightCap = true;
                        }
                        check(sawRightCap, "Active Reader mode draws the right-end gray Reader cap in the address pill");

                        // 11) Page Menu Show/Hide Reader button press, drag-off, cancel, margin, and keyboard activation.
                        {
                            auto cmdRect = [](const UIRectCmdGPU& cmd) -> Rect {
                                return {cmd.x, cmd.y, cmd.w, cmd.h};
                            };
                            auto colorNear = [](Vec4 a, Vec4 b) {
                                return std::abs(a.x - b.x) < 1e-4f && std::abs(a.y - b.y) < 1e-4f &&
                                       std::abs(a.z - b.z) < 1e-4f && std::abs(a.w - b.w) < 1e-4f;
                            };
                            auto makePtr = [](InputEvent::Type type, Vec2 pt) {
                                InputEvent ev = InputEvent::signal(type);
                                ev.x = pt.x;
                                ev.y = pt.y;
                                return ev;
                            };
                            auto drawReaderMenu = [&](ContextMenu& menu, bool dark) {
                                ElementContext ctx{};
                                ctx.vpW = 1000.f;
                                ctx.vpH = 700.f;
                                ctx.darkMode = dark;
                                DrawList dl;
                                menu.draw(ctx, dl, &dummy);
                                return dl;
                            };
                            auto openReaderPopover = [&](bool dark, bool readerActive, int& activations,
                                                         std::shared_ptr<safarium::ReaderMenuButtonState> state) {
                                ContextMenu menu;
                                menu.style.animates = false;
                                ContextMenu::Item item;
                                item.id = 14;
                                safarium::configureReaderMenuItem(item, readerActive, true, true, state,
                                                                  [&]() { ++activations; });
                                menu.openPopover({400.f, 41.f}, {item}, 1000.f, 700.f, 264.f);
                                return std::pair<ContextMenu, ContextMenu::Item>{std::move(menu), std::move(item)};
                            };

                            for (bool dark : {false, true}) {
                                for (bool readerActive : {false, true}) {
                                    int activations = 0;
                                    auto state = std::make_shared<safarium::ReaderMenuButtonState>();
                                    auto [menu, item] = openReaderPopover(dark, readerActive, activations, state);

                                    check(item.label == (readerActive ? "Hide Reader" : "Show Reader") &&
                                          item.picker && item.height.value_or(0.f) == 42.f,
                                          "Reader menu item configures label, picker flag, and 42pt row height");

                                    DrawList idleDL = drawReaderMenu(menu, dark);
                                    const size_t minRects = readerActive ? 23u : 5u;
                                    check(idleDL.uiOverlayRects.size() >= minRects,
                                          "Reader menu button emits background, document icon, and cutout rects");
                                    if (idleDL.uiOverlayRects.size() < minRects) continue;

                                    const Rect btnRect = cmdRect(idleDL.uiOverlayRects[0]);
                                    const Vec4 expectedIdleFill = safarium::readerMenuButtonFill(dark, false);
                                    const Vec4 expectedPressedFill = safarium::readerMenuButtonFill(dark, true);
                                    const Vec4 expectedIdleInk = safarium::readerMenuButtonInk(false);
                                    const Vec4 expectedPressedInk = safarium::readerMenuButtonInk(true);

                                    auto verifyIconCutouts = [&](const DrawList& dl, Vec4 fill, Vec4 ink) {
                                        bool ok = colorNear(dl.uiOverlayRects[0].fillColor, fill) &&
                                                  colorNear(dl.uiOverlayRects[1].fillColor, ink) &&
                                                  colorNear(dl.uiOverlayRects[2].fillColor, fill) &&
                                                  colorNear(dl.uiOverlayRects[3].fillColor, fill) &&
                                                  colorNear(dl.uiOverlayRects[4].fillColor, fill);
                                        if (readerActive) {
                                            for (size_t idx = 5; idx + 1 < dl.uiOverlayRects.size(); idx += 2) {
                                                ok = ok && colorNear(dl.uiOverlayRects[idx].fillColor, fill) &&
                                                     colorNear(dl.uiOverlayRects[idx + 1].fillColor, ink);
                                            }
                                        }
                                        return ok;
                                    };

                                    check(verifyIconCutouts(idleDL, expectedIdleFill, expectedIdleInk),
                                          "Idle Reader menu button uses theme base fill and opaque white icon ink");

                                    // 1) MouseDown inside btn darkens fill, lowers ink alpha, and matches icon cutouts.
                                    menu.input(makePtr(InputEvent::MouseDown, btnRect.center()));
                                    DrawList pressedDL = drawReaderMenu(menu, dark);
                                    check(pressedDL.uiOverlayRects.size() == idleDL.uiOverlayRects.size() &&
                                          expectedPressedFill.x < expectedIdleFill.x &&
                                          expectedPressedFill.y < expectedIdleFill.y &&
                                          expectedPressedFill.z < expectedIdleFill.z &&
                                          std::abs(expectedPressedFill.w - 1.0f) < 1e-4f &&
                                          verifyIconCutouts(pressedDL, expectedPressedFill, expectedPressedInk),
                                          "MouseDown inside Reader button darkens fill, dims ink, and matches icon cutouts");

                                    // 2) Dragging outside btn disarms pressed look; dragging back inside re-arms it.
                                    const Vec2 outsidePt{btnRect.right() + 24.f, btnRect.center().y};
                                    menu.input(makePtr(InputEvent::MouseMove, outsidePt));
                                    DrawList dragOffDL = drawReaderMenu(menu, dark);
                                    check(dragOffDL.uiOverlayRects.size() == idleDL.uiOverlayRects.size() &&
                                          verifyIconCutouts(dragOffDL, expectedIdleFill, expectedIdleInk),
                                          "Dragging outside Reader button disarms pressed visual state");

                                    menu.input(makePtr(InputEvent::MouseMove, btnRect.center()));
                                    DrawList dragBackDL = drawReaderMenu(menu, dark);
                                    check(dragBackDL.uiOverlayRects.size() == idleDL.uiOverlayRects.size() &&
                                          verifyIconCutouts(dragBackDL, expectedPressedFill, expectedPressedInk),
                                          "Dragging back inside Reader button re-arms pressed visual state");

                                    // 3) MouseUp outside btn cancels without activating.
                                    menu.input(makePtr(InputEvent::MouseUp, outsidePt));
                                    DrawList cancelUpDL = drawReaderMenu(menu, dark);
                                    check(activations == 0 && !state->pressed &&
                                          verifyIconCutouts(cancelUpDL, expectedIdleFill, expectedIdleInk),
                                          "MouseUp outside Reader button cancels without activating");

                                    // 4) MouseUp inside btn resets pressed state and invokes onActivate.
                                    menu.input(makePtr(InputEvent::MouseDown, btnRect.center()));
                                    menu.input(makePtr(InputEvent::MouseUp, btnRect.center()));
                                    DrawList postClickDL = drawReaderMenu(menu, dark);
                                    check(activations == 1 && !state->pressed &&
                                          verifyIconCutouts(postClickDL, expectedIdleFill, expectedIdleInk),
                                          "MouseUp inside Reader button resets pressed state and activates");
                                }
                            }

                            // 5) Margin MouseDown inside row r outside btn consumes input without pressing or activating.
                            {
                                int activations = 0;
                                auto state = std::make_shared<safarium::ReaderMenuButtonState>();
                                auto [menu, item] = openReaderPopover(false, false, activations, state);
                                DrawList initDL = drawReaderMenu(menu, false);
                                const Rect btnRect = cmdRect(initDL.uiOverlayRects[0]);
                                const Rect rowRect = btnRect.inset(-2.f, -4.f);
                                const Vec2 marginPt{btnRect.x - 1.f, btnRect.center().y};
                                menu.input(makePtr(InputEvent::MouseDown, marginPt));
                                DrawList marginDownDL = drawReaderMenu(menu, false);
                                check(menu.isOpen() && !state->pressed && !marginDownDL.uiOverlayRects.empty() &&
                                      colorNear(marginDownDL.uiOverlayRects[0].fillColor, safarium::readerMenuButtonFill(false, false)),
                                      "Margin MouseDown inside row consumes event without arming pressed state");
                                menu.input(makePtr(InputEvent::MouseUp, btnRect.center()));
                                check(activations == 0 && !state->pressed,
                                      "MouseUp after margin MouseDown does not activate Reader button");

                                check(item.onInput(makePtr(InputEvent::MouseDown, marginPt), rowRect) && !state->pressed,
                                      "Direct item.onInput margin MouseDown returns true without pressing");
                            }

                            // 6) Cancel and FocusLost reset pressed state cleanly.
                            {
                                int activations = 0;
                                auto state = std::make_shared<safarium::ReaderMenuButtonState>();
                                auto [menu, item] = openReaderPopover(true, true, activations, state);
                                DrawList initDL = drawReaderMenu(menu, true);
                                const Rect btnRect = cmdRect(initDL.uiOverlayRects[0]);
                                const Rect rowRect = btnRect.inset(-2.f, -4.f);

                                check(item.onInput(makePtr(InputEvent::MouseDown, btnRect.center()), rowRect) && state->pressed,
                                      "Direct MouseDown inside btn sets pressed state");
                                check(item.onInput(InputEvent::signal(InputEvent::Cancel), rowRect) && !state->pressed,
                                      "Direct Cancel resets Reader button pressed state");

                                check(item.onInput(makePtr(InputEvent::MouseDown, btnRect.center()), rowRect) && state->pressed,
                                      "Direct MouseDown re-arms pressed state before FocusLost");
                                check(item.onInput(InputEvent::signal(InputEvent::FocusLost), rowRect) && !state->pressed,
                                      "Direct FocusLost resets Reader button pressed state");

                                menu.input(makePtr(InputEvent::MouseDown, btnRect.center()));
                                menu.input(InputEvent::signal(InputEvent::FocusLost));
                                check(!state->pressed && activations == 0,
                                      "ContextMenu FocusLost clears Reader button pressed state without activating");
                            }

                            // 7) Hovering onto Show Reader clears any highlight on neighboring rows.
                            for (bool readerAvail : {true, false}) {
                                int activations = 0;
                                auto state = std::make_shared<safarium::ReaderMenuButtonState>();
                                ContextMenu::Item readerItem;
                                readerItem.id = 14;
                                safarium::configureReaderMenuItem(readerItem, false, readerAvail, true, state, [&]() { ++activations; });
                                ContextMenu::Item hideItem;
                                hideItem.id = 20;
                                hideItem.label = "Hide Distracting Items...";
                                hideItem.height = 30.f;

                                ContextMenu menu;
                                menu.style.animates = false;
                                menu.openPopover({400.f, 41.f}, {readerItem, hideItem}, 1000.f, 700.f, 264.f);

                                DrawList initDL = drawReaderMenu(menu, true);
                                const Rect btnRect = cmdRect(initDL.uiOverlayRects[0]);
                                const Vec2 hidePt{btnRect.center().x, btnRect.bottom() + 18.f};
                                menu.input(makePtr(InputEvent::MouseMove, hidePt));
                                DrawList hoveredHideDL = drawReaderMenu(menu, true);
                                auto hasRowHighlight = [&](const DrawList& dl) {
                                    for (const auto& r : dl.uiOverlayRects) {
                                        if (r.y > btnRect.bottom() && r.w > 100.f && r.h >= 20.f && r.fillColor.w > 0.5f)
                                            return true;
                                    }
                                    return false;
                                };
                                check(hasRowHighlight(hoveredHideDL),
                                      "Hovering Hide Distracting Items highlights that row");
                                menu.input(makePtr(InputEvent::MouseMove, btnRect.center()));
                                DrawList hoveredReaderDL = drawReaderMenu(menu, true);
                                check(!hasRowHighlight(hoveredReaderDL),
                                      "Moving pointer onto Show Reader clears the previous row highlight");
                            }

                            // 7) KeyDown returns false so keyboard navigation + Return activation still works.
                            {
                                int activations = 0;
                                auto state = std::make_shared<safarium::ReaderMenuButtonState>();
                                ContextMenu::Item readerItem;
                                readerItem.id = 14;
                                safarium::configureReaderMenuItem(readerItem, false, true, true, state,
                                                                  [&]() { ++activations; });
                                const Rect rowRect{0.f, 0.f, 252.f, 42.f};
                                InputEvent down = InputEvent::signal(InputEvent::KeyDown);
                                down.keyCode = KeyCode::DownArrow;
                                check(!readerItem.onInput(down, rowRect),
                                      "Reader menu item returns false for KeyDown so ContextMenu keeps keyboard navigation");

                                ContextMenu navMenu;
                                navMenu.style.animates = false;
                                ContextMenu::Item reloadItem;
                                reloadItem.label = "Reload Page";
                                reloadItem.id = 1;
                                navMenu.openPopover({400.f, 41.f}, {reloadItem, readerItem}, 1000.f, 700.f, 264.f);
                                navMenu.input(down);
                                navMenu.input(down);
                                InputEvent ret = InputEvent::signal(InputEvent::KeyDown);
                                ret.keyCode = KeyCode::Return;
                                const int activatedId = navMenu.input(ret);
                                check(activatedId == 14 && !navMenu.isOpen() && activations == 0,
                                      "Keyboard DownArrow + Return activates Reader item id 14 via ContextMenu");

                                // Cross-window external tab drop renders a real Liquid Glass pill on target toolbar.
                                BrowserToolbar targetBar;
                                targetBar.tabs = {
                                    BrowserTab{"Alpha", "https://alpha.example"},
                                    BrowserTab{"Beta", "https://beta.example"},
                                };
                                targetBar.selected = 0;
                                targetBar.layout(1000.f, 52.f);
                                BrowserTab ghost{"Dragged Tab", "https://dragged.example"};
                                targetBar.setExternalDrop(1, false, &ghost, {500.f, 26.f});
                                check(targetBar.hasActiveAnimation(), "Target toolbar animates external drop ghost morph");
                                for (int step = 0; step < 12; ++step) targetBar.tick(0.016f);
                                DrawList dropOut;
                                ElementContext dropCtx{};
                                dropCtx.windowActive = true;
                                dropCtx.optRefract = 1.f;
                                dropCtx.optBevel = 1.f;
                                dropCtx.optBlur = 1.f;
                                Renderer dummyRenderer;
                                targetBar.draw(dropCtx, dropOut, dummyRenderer);
                                check(!dropOut.glassOverlay.empty(),
                                      "Cross-window external drop emits real Liquid Glass pill in target glassOverlay");
                                bool foundGhostTitle = false;
                                for (const auto& t : dropOut.texts) {
                                    if (t.text.find("Dragged") != std::string::npos) foundGhostTitle = true;
                                }
                                check(foundGhostTitle, "Cross-window external drop draws dragged tab title on target pill");
                                targetBar.clearExternalDrop(true);
                                check(targetBar.externalDropIndex() < 0, "Clearing external drop resets target drop index");
                            }
                            {
                                // Smooth Hide Distracting Items enter/exit/interrupt + Reduced Motion
                                BrowserToolbar distBar;
                                distBar.tabs = {
                                    {"One", "https://one.example"},
                                    {"Two", "https://two.example"},
                                    {"Three", "https://three.example"}
                                };
                                distBar.selected = 0;
                                distBar.layout(1100.f, 52.f);
                                ElementContext dctx{};
                                dctx.vpW = 1100.f; dctx.vpH = 52.f; dctx.windowActive = true;
                                Renderer dummy;
                                auto activePillWidth = [&](DrawList& dl) {
                                    float best = 0.f;
                                    for (const auto& g : dl.glassMain)
                                        if (g.shapeCount && g.tabContact > 0.f) best = g.shapes[0].hx * 2.f;
                                    return best;
                                };
                                DrawList beforeDL;
                                distBar.draw(dctx, beforeDL, dummy);
                                const float startPillW = activePillWidth(beforeDL);
                                distBar.setDistractionControlMode(true, 0);
                                check(distBar.hasActiveAnimation(), "Entering Hide Distracting Items starts smooth morph animation");
                                for (int i = 0; i < 4; ++i) distBar.tick(0.016f);
                                DrawList midDL;
                                distBar.draw(dctx, midDL, dummy);
                                const float midPillW = activePillWidth(midDL);
                                check(midPillW > startPillW + 4.f && midPillW < 420.f,
                                      "Hide Distracting Items pill morphs smoothly through intermediate width instead of snapping");
                                // Interrupt mid-entry back to normal mode: must animate smoothly without teleporting.
                                distBar.setDistractionControlMode(false, 0);
                                check(distBar.hasActiveAnimation(), "Cancelling Hide Distracting Items mid-entry animates back smoothly");
                                for (int i = 0; i < 40; ++i) distBar.tick(0.016f);
                                check(!distBar.hasActiveAnimation(), "Distraction morph settles cleanly");
                                // Reduced motion snaps immediately.
                                distBar.setReducedMotion(true);
                                distBar.setDistractionControlMode(true, 0);
                                check(!distBar.hasActiveAnimation(), "Reduced motion snaps Hide Distracting Items transition");
                            }
                            {
                                // Smooth interrupted tab switch in Compact, Separate, and Vertical layouts.
                                BrowserToolbar swBar;
                                swBar.tabs = {
                                    {"Alpha", "https://alpha.example"},
                                    {"Beta", "https://beta.example"},
                                    {"Gamma", "https://gamma.example"}
                                };
                                swBar.selected = 0;
                                swBar.layout(1100.f, 52.f);
                                ElementContext sctx{};
                                sctx.vpW = 1100.f; sctx.vpH = 52.f; sctx.windowActive = true;
                                Renderer dummy;
                                auto pillCenterX = [&](DrawList& dl) {
                                    for (const auto& g : dl.glassMain)
                                        if (g.shapeCount && g.tabContact > 0.f) return g.shapes[0].cx;
                                    return -1.f;
                                };
                                swBar.select(2);
                                for (int i = 0; i < 4; ++i) swBar.tick(0.016f);
                                DrawList mid1; swBar.draw(sctx, mid1, dummy);
                                const float xBeforeInterrupt = pillCenterX(mid1);
                                // Interrupt mid-flight to tab 1: pill center must stay continuous at frame 0.
                                swBar.select(1);
                                DrawList mid2; swBar.draw(sctx, mid2, dummy);
                                const float xAfterInterrupt = pillCenterX(mid2);
                                check(std::fabs(xAfterInterrupt - xBeforeInterrupt) < 2.f,
                                      "Interrupted Compact tab switch preserves pill position without teleporting");

                                // SeparateStrip smooth selection slide
                                safarium::SeparateStrip sep;
                                swBar.tabLayout = "separate";
                                swBar.selected = 0;
                                swBar.layout(1100.f, 52.f);
                                sep.layout({0.f, 52.f, 1100.f, safarium::SeparateStrip::kHeight}, swBar);
                                const float sepStartX = sep.tabRect(0).center().x;
                                const float sepEndX = sep.tabRect(2).center().x;
                                swBar.select(2);
                                sep.layout({0.f, 52.f, 1100.f, safarium::SeparateStrip::kHeight}, swBar);
                                check(sep.isSettling(), "SeparateStrip starts smooth pill slide on tab switch");
                                for (int i = 0; i < 4; ++i) sep.tick(0.016f);
                                DrawList sepMid; sep.draw(sctx, sepMid, dummy, swBar);
                                const float sepMidX = pillCenterX(sepMid);
                                check(sepMidX > sepStartX + 10.f && sepMidX < sepEndX - 10.f,
                                      "SeparateStrip active pill slides through intermediate position on tab switch");

                                // VerticalRail smooth selection slide
                                safarium::VerticalRail rail;
                                swBar.tabLayout = "vertical";
                                swBar.selected = 0;
                                swBar.layout(1100.f, 600.f);
                                rail.layout({0.f, 52.f, safarium::VerticalRail::width, 548.f}, swBar);
                                const float railStartY = rail.tabRect(0).center().y;
                                const float railEndY = rail.tabRect(2).center().y;
                                swBar.select(2);
                                rail.layout({0.f, 52.f, safarium::VerticalRail::width, 548.f}, swBar);
                                check(rail.isAnimatingRows(), "VerticalRail starts smooth pill slide on tab switch");
                                for (int i = 0; i < 4; ++i) rail.tick(0.016f);
                                DrawList railMid; rail.draw(sctx, railMid, dummy, swBar);
                                float railMidY = -1.f;
                                for (const auto& g : railMid.glassMain)
                                    if (g.shapeCount && g.tabContact > 0.f) railMidY = g.shapes[0].cy;
                                check(railMidY > railStartY + 4.f && railMidY < railEndY - 4.f,
                                      "VerticalRail active pill slides smoothly vertically on tab switch");
                            }
                            {
                                // Downloads popover single-file and multi-file drag-out
                                safarium::DownloadPopover dlPop;
                                dlPop.entries.push_back({"first.pdf", "1.2 MB", 1.0f});
                                dlPop.entries.back().path = "/tmp/first.pdf";
                                dlPop.entries.push_back({"second.zip", "4.8 MB", 1.0f});
                                dlPop.entries.back().path = "/tmp/second.zip";
                                dlPop.entries.push_back({"partial.bin", "500 KB", 0.4f});
                                dlPop.entries.back().path = "/tmp/partial.bin";
                                dlPop.layout({820.f, 41.f}, 1100.f, 760.f);
                                dlPop.toggle();
                                dlPop.tick(0.5f);
                                std::vector<std::string> dragged;
                                dlPop.onDragFiles = [&](const std::vector<std::string>& paths, const Image&) {
                                    dragged = paths;
                                    return true;
                                };
                                auto rowCenter = [&](int idx) -> Vec2 {
                                    const Rect f = dlPop.bounds();
                                    return {f.x + 110.f, f.y + 46.f + idx * 52.f + 26.f};
                                };
                                auto send = [&](InputEvent::Type t, Vec2 pt, bool shift = false) {
                                    auto ev = InputEvent::signal(t);
                                    ev.x = pt.x; ev.y = pt.y; ev.shift = shift;
                                    dlPop.input(ev);
                                };
                                // 1) Select two completed rows (0 and 1), then drag row 1 with interleaved trackpad
                                //    GestureContacts and PointerLeave -> must preserve drag and drag both files!
                                send(InputEvent::MouseDown, rowCenter(0));
                                send(InputEvent::MouseUp, rowCenter(0));
                                send(InputEvent::MouseDown, rowCenter(1), true);
                                send(InputEvent::MouseUp, rowCenter(1), true);
                                send(InputEvent::MouseDown, rowCenter(1));
                                auto contacts = InputEvent::signal(InputEvent::GestureContacts);
                                contacts.contactCount = 1;
                                dlPop.input(contacts);
                                send(InputEvent::PointerLeave, rowCenter(1) + Vec2{2.f, 0.f});
                                send(InputEvent::MouseMove, rowCenter(1) + Vec2{18.f, 4.f});
                                check(dragged.empty() && dlPop.isOpen(), "Inside drag retains the row until the pointer exits");
                                send(InputEvent::MouseMove, {dlPop.bounds().x - 2.f, rowCenter(1).y});
                                check(dragged.size() == 2 && dragged[0] == "/tmp/first.pdf" && dragged[1] == "/tmp/second.zip",
                                      "Downloads popover drags all selected completed files even across trackpad GestureContacts");
                                check(!dlPop.isOpen(), "Downloads popover closes after starting native file drag");
                                // Replacing any selected row during pickup must not export a different file.
                                dlPop.toggle();
                                send(InputEvent::MouseDown, rowCenter(0));
                                send(InputEvent::MouseUp, rowCenter(0));
                                send(InputEvent::MouseDown, rowCenter(1), true);
                                send(InputEvent::MouseUp, rowCenter(1), true);
                                send(InputEvent::MouseDown, rowCenter(1));
                                dlPop.entries[0].path = "/tmp/replacement.pdf";
                                dragged.clear();
                                send(InputEvent::MouseMove, rowCenter(1) + Vec2{20.f, 0.f});
                                send(InputEvent::MouseMove, {dlPop.bounds().x - 2.f, rowCenter(1).y});
                                send(InputEvent::MouseUp, rowCenter(1));
                                check(dlPop.isOpen() && dragged.empty(), "Replaced selection cancels the whole drag");
                                send(InputEvent::MouseDown, rowCenter(1));
                                send(InputEvent::MouseUp, rowCenter(1));
                                send(InputEvent::MouseDown, rowCenter(1));
                                send(InputEvent::MouseMove, rowCenter(1) + Vec2{5.f, 0.f});
                                send(InputEvent::MouseMove, {dlPop.bounds().x - 2.f, rowCenter(1).y});
                                check(dragged == std::vector<std::string>{"/tmp/second.zip"}, "Click collapses multi-selection before next drag");
                                dlPop.toggle();
                                dragged.clear();
                                send(InputEvent::MouseDown, rowCenter(0));
                                send(InputEvent::Cancel, rowCenter(0));
                                send(InputEvent::MouseMove, rowCenter(1));
                                check(!dlPop.isOpen() && dragged.empty(), "Cancelled download press cannot start a drag");
                                // 2) In-progress row cannot be dragged.
                                dragged.clear();
                                dlPop.toggle();
                                dlPop.tick(0.5f);
                                send(InputEvent::MouseDown, rowCenter(2));
                                send(InputEvent::MouseMove, rowCenter(2) + Vec2{20.f, 0.f});
                                send(InputEvent::MouseMove, {dlPop.bounds().x - 2.f, rowCenter(2).y});
                                check(dragged.empty() && dlPop.isOpen(),
                                      "In-progress download cannot start a file drag");
                            }
                        }
                    }
                }
            }
        }
    }
    return failures != 0;
}
