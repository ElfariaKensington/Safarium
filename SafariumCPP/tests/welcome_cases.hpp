#pragma once
#include "welcome.hpp"
#include "toolbar_menu_style.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>

inline void runWelcomeTests(const std::filesystem::path& assets) {
    using namespace lg;
    using namespace safarium;
    using Action = WelcomeScreen::Action;
    using E = InputEvent;
    auto check = [](bool ok, const char* why) { if (!ok) throw std::runtime_error(why); };
    const std::array<uint8_t,4> pixel{80,100,200,255};
    auto art = Image::fromPixels(1,1,pixel);
    WelcomeScreen::Wallpapers papers{{{}, {5,art}, {3,art}, {1,art}}};
    ElementContext c{};
    c.vpW = 1200;
    c.vpH = 800;
    c.windowActive = true;
    DrawList dl;
    auto key = [](uint32_t code) {
        InputEvent e{E::KeyDown};
        e.keyCode = code;
        return e;
    };
    auto render = [&](WelcomeScreen& screen) {
        dl.clear();
        if (screen.drawFilm(c,dl)) return true;
        screen.draw(c,dl,nullptr);
        return false;
    };
    {
        WelcomeScreen missing(true,assets / "missing",papers,loadImage);
        check(!render(missing) && missing.ready(), "Missing welcome assets must not block setup");
        WelcomeScreen reduced(true,assets,papers,loadImage);
        c.reducedMotion = true;
        check(!render(reduced) && reduced.ready() && !reduced.animating(), "Reduced motion skips the film and handoff");
        reduced.close(true);
        check(reduced.tick(0,true), "Reduced motion skips the exit transition");
        c.reducedMotion = false;
    }
#if defined(__APPLE__) || defined(_WIN32)
    // Linux's JPEG decoder lives in the browser process and needs live CEF.
    if (std::filesystem::exists(assets / "welcome/intro.mjpg")) {
        WelcomeScreen intro(true,assets,papers,loadImage);
        check(render(intro) && dl.images.size() == 1 && dl.images.front().image.width() == 1440,
              "First launch should display the actual silent film");
        check(intro.input(key(KeyCode::Escape),c) == Action::None && !render(intro) && intro.ready(),
              "A single Escape skips just the film");
        WelcomeScreen handoff(true,assets,papers,loadImage);
        check(render(handoff), "Intro asset can be reopened");
        handoff.tick(4.6f,false);
        check(!render(handoff) && !handoff.ready() && !dl.glassOverlay.empty(), "Wordmark moves into glass");
        handoff.tick(1.2f,false);
        check(!render(handoff) && handoff.ready(), "The live controls replace the end hold");
    }
#endif
    WelcomeScreen screen(false,assets,papers,loadImage);
    int discoveryCount = 0;
    screen.discoverBrowsers = [&] {
        ++discoveryCount;
        return std::vector<std::string>{"Sample Browser"};
    };
    auto send = [&](InputEvent e) {
        if (e.type == E::MouseDown) c.pointerDown = true;
        if (e.type == E::MouseUp || e.type == E::Cancel || e.type == E::FocusLost) c.pointerDown = false;
        return screen.input(e,c);
    };
    auto click = [&](float x, float y) {
        send({E::MouseDown,x,y});
        return send({E::MouseUp,x,y});
    };
    auto prefs = [&] {
        BrowserSettingsData p;
        screen.apply(p);
        return p;
    };
    check(!render(screen) && screen.ready() && !discoveryCount, "Resume without scanning other profiles");
    check(prefs().tabLayout == "compact" && prefs().startPageWallpaperIndex == 3 &&
          prefs().showBackgroundImage && prefs().searchEngine == SearchEngineId::Google,
          "Welcome uses the pink wallpaper's manifest index");
    send({E::MouseDown,742,340});
    send({E::MouseUp,570,340});
    check(prefs().tabLayout == "compact", "Releasing on a different card cancels the layout press");
    click(742,340);
    click(680,508);
    check(prefs().tabLayout == "vertical" && prefs().startPageWallpaperIndex == 5,
          "Layout and Start Page changes are reflected in the pending choices");
    click(622,508);
    check(!prefs().showBackgroundImage, "Plain Start Page turns off the background");
    send(key(KeyCode::Tab));
    send(key(KeyCode::LeftArrow));
    check(prefs().tabLayout == "separate", "Keyboard layout selection");
    send(key(KeyCode::Tab));
    send(key(KeyCode::Return));
    auto verifyPicker = [&](float y) {
        for (bool dark : {false, true, false}) {
            c.darkMode = dark;
            render(screen);
            auto ctx = c;
            GlassStyleOverride style;
            applyToolbarMenuStyle(ctx,style,OverlayMaterial::Menu);
            const auto panel = std::find_if(dl.glassOverlay.begin(), dl.glassOverlay.end(),
                                            [](const auto& surface) { return surface.menuSurface; });
            check(panel != dl.glassOverlay.end() && style.fillColor && panel->fillColor.x == style.fillColor->x &&
                  panel->fillColor.w == style.fillColor->w, "Welcome picker follows toolbar menu colors");
            check(std::abs(panel->shapes[0].cy-y) < panel->shapes[0].hy,
                  "Welcome picker opens over its control like Settings");
        }
    };
    verifyPicker(444);
    send(key(KeyCode::DownArrow));
    send(key(KeyCode::Return));
    check(prefs().searchEngine == SearchEngineId::DuckDuckGo && discoveryCount == 0,
          "Search choices use the Settings providers without discovering imports");
    click(720,570);
    verifyPicker(570);
    check(discoveryCount == 1 && send(key(KeyCode::Escape)) == Action::None, "Escape closes the import menu first");
    check(prefs().searchEngine == SearchEngineId::DuckDuckGo && prefs().tabLayout == "separate",
          "Canceling import keeps pending choices");
    click(720,570);
    render(screen);
    check(send(key(KeyCode::Return)) == Action::ImportBrowser && screen.importSource == "Sample Browser",
          "Selected browser opens the profile importer");
    screen.importFinished(true);
    screen.discoverBrowsers = [] { return std::vector<std::string>{}; };
    click(720,570);
    render(screen);
    check(send(key(KeyCode::Return)) == Action::ImportFile, "File import works when no browsers are detected");
    send({E::MouseDown,600,630});
    send({E::FocusLost});
    check(send({E::MouseUp,600,630}) == Action::None, "Focus loss cancels Start Browsing");
    send({E::MouseDown,600,630});
    check(send({E::MouseUp,890,630}) == Action::None, "Drag out cancels Start Browsing");
    check(click(600,630) == Action::Start && send({E::MouseUp,600,630}) == Action::None,
          "Start Browsing fires exactly once");
    check(send(key(KeyCode::Escape)) == Action::Skip, "Escape skips the setup");
    c.darkMode = true;
    c.vpW = 834;
    c.vpH = 460;
    render(screen);
    check(click(417,409) == Action::Start, "Start Browsing fits the minimum window size");
    screen.close(false);
    check(!screen.tick(.1f,false) && send(key(KeyCode::Return)) == Action::None && screen.tick(.2f,false),
          "Closing consumes input until the Start Page is visible");
}
