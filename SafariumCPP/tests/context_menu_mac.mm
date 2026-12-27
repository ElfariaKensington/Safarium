#include "safarium_app.hpp"
#include "system_wheel.hpp"
#include "store_json.hpp"
#import <AppKit/AppKit.h>
#include <cstdio>

namespace {
void postMouse(NSWindow* window, NSEventType type, NSPoint point, NSEventModifierFlags flags = 0) {
    NSPoint local = NSMakePoint(point.x, NSHeight(window.contentView.bounds) - point.y);
    NSEvent* event = [NSEvent mouseEventWithType:type location:local modifierFlags:flags
        timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:window.windowNumber
        context:nil eventNumber:0 clickCount:1 pressure:0];
    [NSApp postEvent:event atStart:NO];
}
}

void sendFavoriteOptionFlags(bool held) {
    NSEvent* event = [NSEvent keyEventWithType:NSEventTypeFlagsChanged location:NSZeroPoint
        modifierFlags:(held ? NSEventModifierFlagOption : 0)
        timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:0 context:nil
        characters:@"" charactersIgnoringModifiers:@"" isARepeat:NO keyCode:58];
    [NSApp sendEvent:event];
}

// The test host owns two invisible AppKit windows and a temporary browser profile.
bool exerciseMacWindowPlacement(uintptr_t first, uintptr_t second) {
    using namespace safarium;
    auto* a = [NSApp windowWithWindowNumber:NSInteger(first)];
    auto* b = [NSApp windowWithWindowNumber:NSInteger(second)];
    if (!a || !b || !a.screen) return false;
    const NSRect work = a.screen.visibleFrame;
    const auto path = BrowserSettingsStore::appSupportDir() + "/window-frame-cpp.json";
    const auto saved = [&] {
        Json value;
        if (!Json::loadFile(path, value)) return NSZeroRect;
        return NSRectFromString([NSString stringWithUTF8String:value.asString().c_str()]);
    };
    auto profile = std::make_shared<BrowserProfile>();
    profile->nativeLifecycle = true;
    NSRect expected;
    {
        SafariumApp owner(false, profile);
        owner.openInitialTabs(true);
        owner.setNativeWindowHandleForTesting(first);
        owner.tick(.016f);
        NSRect moved = NSInsetRect(work, 62, 78);
        [a setFrame:moved display:NO];
        [a setFrameOrigin:NSMakePoint(NSMinX(work) + 23, NSMinY(work) + 39)];
        expected = a.frame;
        if (!NSEqualRects(saved(), expected)) return false;
        SafariumApp other(false, profile);
        other.setNativeWindowHandleForTesting(second);
        other.tick(.016f);
        [b setFrame:NSInsetRect(work, 48, 48) display:NO];
        owner.saveSession();
        Json windows;
        if (!NSEqualRects(saved(), expected) ||
            !Json::loadFile(BrowserSettingsStore::appSupportDir() + "/session-windows-cpp.json", windows) ||
            windows.aval.size() != 1 || windows.aval[0].get("frame").asString() != NSStringFromRect(b.frame).UTF8String)
            return false;
        other.onWindowClosed();
        owner.onWindowClosed();
    }
    [a setFrame:NSInsetRect(work, 90, 90) display:NO];
    if (!NSEqualRects(saved(), expected)) return false;
    {
        SafariumApp reopened(false, profile);
        reopened.openInitialTabs(true);
        reopened.setNativeWindowHandleForTesting(second);
        reopened.tick(.016f);
        if (!NSEqualRects(b.frame, expected)) return false;
        reopened.onWindowClosed();
    }
    saveStoreJson(path, Json(std::string("{{999999, 999999}, {900, 600}}")));
    SafariumApp fallback(false, profile);
    fallback.openInitialTabs(true);
    fallback.setNativeWindowHandleForTesting(first);
    fallback.tick(.016f);
    const bool visible = NSContainsRect(a.screen.visibleFrame, a.frame) && NSEqualRects(saved(), a.frame);
    fallback.onWindowClosed();
    return visible;
}

// Run through the actual AppKit window. Calling SafariumApp::onInput directly
// skips the host's mouse tracking, which is the part a native menu can interrupt.
int exerciseMacContextMenu(safarium::SafariumApp& app, const std::string& url) {
    const bool google = std::getenv("SAFARIUM_TEST_GOOGLE_SEARCH") != nullptr;
    @autoreleasepool {
        __block int result = 1, phase = 0, menus = 0;
        __block NSWindow* window = nil;
        __block NSMenu* tracking = nil;
        NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
        id observer = [center addObserverForName:NSMenuDidBeginTrackingNotification object:nil queue:nil
            usingBlock:^(NSNotification* note) {
                NSMenu* menu = note.object;
                if (![menu isKindOfClass:NSMenu.class] || menu == NSApp.mainMenu) return;
                tracking = menu;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
                               dispatch_get_main_queue(), ^{ [menu cancelTracking]; });
            }];
        id ended = [center addObserverForName:NSMenuDidEndTrackingNotification object:nil queue:nil
            usingBlock:^(NSNotification* note) {
                if (note.object == tracking) {
                    tracking = nil;
                    ++menus;
                }
            }];
        const auto deadline = NSProcessInfo.processInfo.systemUptime + 14;
        NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:.08 repeats:YES block:^(NSTimer* timer) {
            if (NSProcessInfo.processInfo.systemUptime > deadline) {
                std::fprintf(stderr,"Native menu timeout in phase %d, menus=%d, title=%s\n",
                             phase, menus, app.toolbar().tabs[app.toolbar().selected].title.c_str());
                [timer invalidate];
                lg::requestApplicationQuit();
                return;
            }
            if (!phase) {
                window = NSApp.keyWindow;
                if (!window || !NSApp.active) return;
                app.setNativeWindowHandleForTesting(window.windowNumber);
                app.navigateActiveTab(google ? "https://www.google.com/search?q=time" : url);
                ++phase;
                return;
            }
            const auto& bar = app.toolbar();
            const auto& title = bar.tabs[bar.selected].title;
            if (phase == 1 && !app.isActiveWebLoading() && app.activeTabHasNativeChildView()) {
                if (google ? (title.find("Google") == std::string::npos || title.find("time") == std::string::npos)
                           : title != "Loaded") return;
                // Observe clicks in an isolated profile. Keep the local fixture as the offline default.
                app.executeActiveTabJs(R"JS(
                    document.title = "Ready";
                    document.addEventListener("click", () => { document.title = "Clicked"; },
                                              {capture:true, once:true});
                )JS");
                ++phase;
            } else if (phase == 2 && title == "Ready") {
                // AppKit may take the right-up while tracking the menu. Only the down
                // reaches the original view, followed by a normal left click.
                postMouse(window, NSEventTypeRightMouseDown, NSMakePoint(180, 265));
                ++phase;
            } else if (phase == 3 && menus == 1 && window.isKeyWindow) {
                postMouse(window, NSEventTypeLeftMouseDown, NSMakePoint(210, 104));
                postMouse(window, NSEventTypeLeftMouseUp, NSMakePoint(210, 104));
                ++phase;
            } else if (phase == 4 && title == "Clicked") {
                postMouse(window, NSEventTypeLeftMouseDown, NSMakePoint(210, 104), NSEventModifierFlagControl);
                ++phase;
            } else if (phase == 5 && menus == 2 && window.isKeyWindow) {
                // The Control-click release was also taken by the menu. A quick
                // secondary click with its own physical up must work exactly once.
                postMouse(window, NSEventTypeRightMouseDown, NSMakePoint(180, 265));
                postMouse(window, NSEventTypeRightMouseUp, NSMakePoint(180, 265));
                ++phase;
            } else if (phase == 6 && menus == 3 && window.isKeyWindow) {
                auto button = bar.downloadButton().center();
                postMouse(window, NSEventTypeLeftMouseDown, NSMakePoint(button.x, button.y));
                postMouse(window, NSEventTypeLeftMouseUp, NSMakePoint(button.x, button.y));
                ++phase;
            } else if (phase == 7 && menus == 3 && bar.downloads.isOpen()) {
                app.toolbar().downloads.close();
                std::fprintf(stderr, "Native context menu: %d dismissals, page and toolbar clicks received.\n", menus);
                result = 0;
                [timer invalidate];
                lg::requestApplicationQuit();
            }
        }];
        lg::runPlatformApp(app);
        [timer invalidate];
        [center removeObserver:observer];
        [center removeObserver:ended];
        // Match main.cpp. A live window can recreate a tab on its next frame.
        app.closeWebTabs();
        return result;
    }
}

// Populate NSApp.currentEvent in the test application just as AppKit does
// before forwarding a key to the browser. No system-wide events are posted.
void sendScrollKey(safarium::SafariumApp& app, const lg::InputEvent& key, bool repeat) {
    const unichar ch = key.ch == ' ' ? ' ' :
        (key.keyCode == lg::KeyCode::UpArrow ? NSUpArrowFunctionKey : NSDownArrowFunctionKey);
    NSString* text = [NSString stringWithCharacters:&ch length:1];
    NSEvent* event = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint
        modifierFlags:(key.shift ? NSEventModifierFlagShift : 0)
        timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:0 context:nil
        characters:text charactersIgnoringModifiers:text isARepeat:repeat keyCode:key.keyCode];
    [NSApp postEvent:event atStart:YES];
    [NSApp nextEventMatchingMask:NSEventMaskKeyDown untilDate:NSDate.distantPast
                          inMode:NSDefaultRunLoopMode dequeue:YES];
    app.onInput(key);
}

bool checkMacWheelDistances() {
    for (int pixels : {12, -12, 97, -97}) {
        const int direction = pixels > 0 ? 1 : -1;
        auto cg = CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitLine, 1, direction);
        if (!cg) return false;
        CGEventSetIntegerValueField(cg, kCGScrollWheelEventPointDeltaAxis1, pixels);
        auto event = [NSEvent eventWithCGEvent:cg];
        CFRelease(cg);
        if (!event || event.hasPreciseScrollingDeltas) return false;
        [NSApp postEvent:event atStart:YES];
        [NSApp nextEventMatchingMask:NSEventMaskScrollWheel untilDate:NSDate.distantPast
                              inMode:NSDefaultRunLoopMode dequeue:YES];
        const auto points = safarium::systemWheelPoints(0, direction * 12.f, 748);
        if (points.x || points.y != direction * std::max(40, std::abs(pixels))) return false;
    }
    return true;
}
