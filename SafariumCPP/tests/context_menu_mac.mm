#include "safarium_app.hpp"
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
