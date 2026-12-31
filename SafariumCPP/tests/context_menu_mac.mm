#include "safarium_app.hpp"
#include "system_wheel.hpp"
#include "store_json.hpp"
#import <AppKit/AppKit.h>
#include <cstdio>

// The offscreen test window has no system drag loop. Supply the AppKit
// destination with a private pasteboard and the actual source fragment.
@interface SafariumTestTextDrag : NSObject
@property(nonatomic, strong) NSPasteboard* draggingPasteboard;
@property(nonatomic, weak) NSWindow* draggingDestinationWindow;
@property(nonatomic) NSPoint draggingLocation;
@property(nonatomic) NSInteger numberOfValidItemsForDrop;
@property(nonatomic) BOOL animatesToDestination;
@property(nonatomic) NSDraggingFormation draggingFormation;
@end
@implementation SafariumTestTextDrag
- (NSDragOperation)draggingSourceOperationMask { return NSDragOperationCopy; }
- (NSInteger)draggingSequenceNumber { return 1; }
- (id)draggingSource { return nil; }
- (NSPoint)draggedImageLocation { return self.draggingLocation; }
- (NSImage*)draggedImage { return nil; }
@end

bool dropTextInMacWebView(uintptr_t handle, const std::string& text, int x, int y) {
    NSView* container = (__bridge NSView*)reinterpret_cast<void*>(handle);
    if (!container.window) return false;
    NSMutableArray<NSView*>* stack = [container.subviews mutableCopy];
    NSView* target = nil;
    while (stack.count) {
        NSView* view = stack.lastObject;
        [stack removeLastObject];
        if (view.hidden) continue;
        if ([view.registeredDraggedTypes containsObject:NSPasteboardTypeString] &&
            [view respondsToSelector:@selector(performDragOperation:)]) {
            target = view;
            break;
        }
        [stack addObjectsFromArray:view.subviews];
    }
    if (!target) return false;
    auto* payload = [SafariumTestTextDrag new];
    payload.draggingDestinationWindow = container.window;
    payload.draggingLocation = [container convertPoint:NSMakePoint(x, y) toView:nil];
    payload.numberOfValidItemsForDrop = 1;
    payload.draggingPasteboard = [NSPasteboard pasteboardWithUniqueName];
    @try {
        [payload.draggingPasteboard setString:[NSString stringWithUTF8String:text.c_str()] forType:NSPasteboardTypeString];
        id<NSDraggingInfo> info = (id)payload;
        [target draggingEntered:info];
        for (int i = 0; i < 50; ++i) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, .01, false);
            if ([target draggingUpdated:info] & NSDragOperationCopy) {
                if (![target prepareForDragOperation:info]) break;
                return [target performDragOperation:info];
            }
        }
        [target draggingExited:info];
        return false;
    } @finally {
        [payload.draggingPasteboard releaseGlobally];
    }
}

// Exercise the real titlebar tracking loop without actually closing,
// minimizing or zooming the test host.
@interface SafariumTestButtonActions : NSObject
@property(nonatomic) int count;
@property(nonatomic, weak) NSButton* sender;
@end
@implementation SafariumTestButtonActions
- (void)record:(NSButton*)button {
    self.sender = button;
    ++self.count;
}
@end

namespace {
NSEvent* mouseEvent(NSWindow* window, NSEventType type, NSPoint point, NSEventModifierFlags flags = 0) {
    NSPoint local = NSMakePoint(point.x, NSHeight(window.contentView.bounds) - point.y);
    return [NSEvent mouseEventWithType:type location:local modifierFlags:flags
        timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:window.windowNumber
        context:nil eventNumber:0 clickCount:1 pressure:0];
}
void postMouse(NSWindow* window, NSEventType type, NSPoint point, NSEventModifierFlags flags = 0) {
    [NSApp postEvent:mouseEvent(window, type, point, flags) atStart:NO];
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

// Exercise a real unified titlebar. A Metal-only screenshot cannot detect
// AppKit painting an opaque button above a correctly shaded disc.
int exerciseMacWindowButtons(safarium::SafariumApp& app) {
    @autoreleasepool {
        lg::Renderer scratch;
        lg::Renderer& renderer = scratch;
        __block BOOL initialMouseMoves = NO;
        __block NSWindow* browser = nil;
        __block NSWindow* peer = nil;
        SafariumTestButtonActions* actions = [SafariumTestButtonActions new];
        __block int phase = 0, result = 1;
        const double deadline = NSProcessInfo.processInfo.systemUptime + 12;
        NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:.12 repeats:YES block:^(NSTimer* timer) {
            auto finish = ^(const char* error) {
                if (error) std::fprintf(stderr, "Window buttons failure in phase %d: %s\n", phase, error);
                else {
                    std::fprintf(stderr, "Window button checks completed\n");
                    result = 0;
                }
                [timer invalidate];
                [peer close];
                lg::requestApplicationQuit();
            };
            if (NSProcessInfo.processInfo.systemUptime > deadline) return finish("timeout");
            if (!browser) {
                browser = NSApp.keyWindow;
                if (!browser || !NSApp.active) { browser = nil; return; }
                app.setNativeWindowHandleForTesting(browser.windowNumber);
                initialMouseMoves = browser.acceptsMouseMovedEvents;
                peer = [[NSWindow alloc] initWithContentRect:NSMakeRect(50, 50, 150, 90)
                    styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
                peer.releasedWhenClosed = NO;
                peer.alphaValue = 0;
                [peer makeKeyAndOrderFront:nil];
                ++phase;
                return;
            }
            if (!NSApp.active) return;
            const bool background = !browser.isKeyWindow;
            if (background != app.toolbar().lights.visible || !app.windowConfig().macOSNativeWindowButtons)
                return finish("incorrect paint or input owner");
            const auto& lights = app.toolbar().lights;
            int index = 0;
            for (auto type : {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton}) {
                NSButton* button = [browser standardWindowButton:type];
                if (!button || button.hidden || !button.enabled || button.alphaValue != 1.0)
                    return finish("native button hidden, disabled or drawing above Metal");
                NSPoint center = NSMakePoint(NSMidX(button.frame), NSMidY(button.frame));
                NSView* parent = button.superview;
                NSPoint actual = [parent convertPoint:center toView:browser.contentView];
                const CGFloat x = lights.offsetX + lights.spacing * index++ + lights.diameter * .5;
                const CGFloat y = lights.offsetY + lights.diameter * .5;
                if (std::abs(actual.x - x) > 1 || std::abs(actual.y - y) > 1) {
                    std::fprintf(stderr, "actual %.1f %.1f expected %.1f %.1f\n", actual.x, actual.y, x, y);
                    return finish("glass and hit targets are misaligned");
                }
                // Render the parent so hosted children and their layer masks
                // are included. A black disc would be opaque at its center.
                uint8_t rgba[4] = {};
                auto colors = CGColorSpaceCreateDeviceRGB();
                CGContextRef pixel = CGBitmapContextCreate(rgba, 1, 1, 8, 4, colors, kCGImageAlphaPremultipliedLast);
                CGColorSpaceRelease(colors);
                if (!pixel) return finish("could not sample titlebar");
                CGContextTranslateCTM(pixel, .5 - center.x, .5 - center.y);
                [parent.layer renderInContext:pixel];
                CGContextRelease(pixel);
                if (background ? rgba[3] != 0 : rgba[3] == 0)
                    return finish("unexpected native paint at button center");
                NSView* hit = [parent hitTest:[parent convertPoint:center toView:parent.superview]];
                if (![hit isDescendantOf:button]) return finish("button lost its native hit target");
            }
            struct Sample { CGFloat x, y; bool hovered; };
            constexpr Sample sweep[] = {
                {63, 50, false}, {63, 32, true}, {72, 26, true}, {63, 26, true},
                {49, 26, true}, {36, 26, true}, {26, 26, true}, {150, 26, false},
                {82, 26, true}, {88, 26, true}, {94, 26, false}, {49, 26, true}
            };
            if (phase == 1) {
                if (!background) return finish("pointer movement activated the browser");
                if (!browser.acceptsMouseMovedEvents) return finish("missing titlebar tracking");
                // Check each event synchronously before the next hardware event.
                for (const auto& [x, y, hovered] : sweep) {
                    [NSApp sendEvent:mouseEvent(browser, NSEventTypeMouseMoved, NSMakePoint(x, y))];
                    lg::ElementContext context{};
                    context.vpW = NSWidth(browser.contentView.bounds);
                    context.vpH = NSHeight(browser.contentView.bounds);
                    context.windowActive = false;
                    lg::DrawList frame;
                    app.toolbar().draw(context, frame, renderer);
                    int count = 0;
                    for (const auto& cmd : frame.uiMainRects) {
                        const auto mode = cmd.isCircleOrSoft;
                        if (mode != 10 && (mode < 4 || mode > 7)) continue;
                        if (mode != (hovered ? 5 + count : 10)) return finish("incorrect glass appearance");
                        ++count;
                    }
                    if (count != 3) return finish("missing or duplicate discs");
                }
            } else if (phase == 2) {
                app.onWindowFullscreenChanged(true);
                if (lights.visible || [browser standardWindowButton:NSWindowCloseButton].layer.mask)
                    return finish("fullscreen did not restore native painting");
                app.onWindowFullscreenChanged(false);
                if (!lights.visible || ![browser standardWindowButton:NSWindowCloseButton].layer.mask)
                    return finish("leaving fullscreen did not restore glass");
                [browser makeKeyAndOrderFront:nil];
            } else {
                if (background) return finish("browser did not regain focus");
                if (browser.acceptsMouseMovedEvents != initialMouseMoves)
                    return finish("mouse tracking policy was not restored");
                NSButton* close = [browser standardWindowButton:NSWindowCloseButton];
                for (int i = 0; i < 12; ++i) {
                    [peer makeKeyAndOrderFront:nil];
                    if (!peer.isKeyWindow || !lights.visible || !close.layer.mask)
                        return finish("lost inactive paint during focus change");
                    [browser makeKeyAndOrderFront:nil];
                    if (!browser.isKeyWindow || lights.visible || close.layer.mask ||
                        browser.acceptsMouseMovedEvents != initialMouseMoves)
                        return finish("failed to restore active controls");
                }
                constexpr NSWindowButton buttons[] = {
                    NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton
                };
                for (int i = 0; i < 6; ++i) {
                    const bool inactive = i >= 3;
                    if (inactive) [peer makeKeyAndOrderFront:nil];
                    else [browser makeKeyAndOrderFront:nil];
                    if (lights.visible != inactive) return finish("incorrect pre-click appearance");
                    NSButton* button = [browser standardWindowButton:buttons[i % 3]];
                    id target = button.target;
                    SEL action = button.action;
                    button.target = actions;
                    button.action = @selector(record:);
                    const NSPoint point = NSMakePoint(lights.offsetX + lights.spacing * (i % 3) + lights.diameter * .5,
                                                      lights.offsetY + lights.diameter * .5);
                    // Some AppKit versions track the release inside mouseDown,
                    // others leave it queued for the next event-loop iteration.
                    [NSApp sendEvent:mouseEvent(browser, NSEventTypeMouseMoved, point)];
                    NSEvent* press = mouseEvent(browser, NSEventTypeLeftMouseDown, point);
                    [NSApp postEvent:mouseEvent(browser, NSEventTypeLeftMouseUp, point) atStart:YES];
                    [NSApp sendEvent:press];
                    NSEvent* release = [NSApp nextEventMatchingMask:NSEventMaskLeftMouseUp
                        untilDate:NSDate.distantPast inMode:NSDefaultRunLoopMode dequeue:YES];
                    if (release) [NSApp sendEvent:release];
                    button.target = target;
                    button.action = action;
                    if (actions.count != i + 1 || actions.sender != button) {
                        std::fprintf(stderr, "button=%d background=%d actions=%d appActive=%d key=%d\n",
                                     i % 3, inactive, actions.count, NSApp.active, browser.keyWindow);
                        return finish("missing, incorrect or duplicate button action");
                    }
                }
                return finish(nullptr);
            }
            ++phase;
        }];
        lg::runPlatformApp(app);
        [timer invalidate];
        app.closeWebTabs();
        return result;
    }
}

// Drive the same native window and renderer as a normal click. A focus event
// alone cannot tell us whether AppKit has already delivered the mouse press.
int exerciseMacActivationClicks(safarium::SafariumApp& app, const std::string& url) {
    @autoreleasepool {
        app.setReducedMotion(true);
        app.settingsStore().data().tabLayout = "compact";
        __block NSWindow* browser = nil;
        NSWindow* peer = [[NSWindow alloc] initWithContentRect:NSMakeRect(50, 50, 150, 90)
            styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        peer.releasedWhenClosed = NO;
        peer.alphaValue = 0;
        __block int phase = 0, result = 1;
        const auto deadline = NSProcessInfo.processInfo.systemUptime + 14;
        NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:.1 repeats:YES block:^(NSTimer* timer) {
            auto finish = ^(const char* error) {
                if (error) std::fprintf(stderr, "Activation click failure in phase %d: %s\n", phase, error);
                else {
                    std::fprintf(stderr, "Activation click checks completed\n");
                    result = 0;
                }
                [timer invalidate];
                [peer close];
                lg::requestApplicationQuit();
            };
            auto click = ^(lg::Vec2 p) {
                const NSPoint point = NSMakePoint(p.x, p.y);
                [NSApp sendEvent:mouseEvent(browser, NSEventTypeLeftMouseDown, point)];
                [NSApp sendEvent:mouseEvent(browser, NSEventTypeLeftMouseUp, point)];
            };
            auto activate = ^bool(lg::Vec2 p) {
                [peer makeKeyAndOrderFront:nil];
                if (browser.isKeyWindow || !peer.isKeyWindow) return false;
                click(p);
                return browser.isKeyWindow;
            };
            if (NSProcessInfo.processInfo.systemUptime > deadline) return finish("timeout");
            if (!NSApp.active) return;
            const auto& bar = app.toolbar();
            if (!phase) {
                browser = NSApp.keyWindow;
                if (!browser || browser == peer) return;
                app.setNativeWindowHandleForTesting(browser.windowNumber);
                app.navigateActiveTab(url);
                app.openBackgroundTab(url + "#other");
                ++phase;
                return;
            }
            const auto& title = bar.tabs[bar.selected].title;
            const lg::Vec2 page{210, 180};
            if (phase == 1 && title == "Loaded" && app.activeTabHasNativeChildView()) {
                app.executeActiveTabJs(R"JS(
                    for (const type of ["mousedown", "mouseup", "click"])
                        document.addEventListener(type, () => document.title += " " + type, true);
                    document.title = "Ready";
                )JS");
                ++phase;
            } else if (phase == 2 && title == "Ready") {
                if (!activate(page)) return finish("page click did not focus the window");
                ++phase;
            } else if (phase == 3) {
                if (title != "Ready") return finish(title.c_str());
                click(page);
                ++phase;
            } else if (phase == 4 && title == "Ready mousedown mouseup click") {
                if (bar.selected != 0 || bar.tabs.size() != 2) return finish("unexpected tabs");
                const auto tab = bar.tabRect(1).center();
                if (!activate(tab) || bar.selected != 0) return finish("first click switched tabs");
                click(tab);
                if (bar.selected != 1) return finish("second click did not switch tabs");
                ++phase;
            } else if (phase == 5 && title == "Loaded") {
                const auto address = bar.tabRect(bar.selected).center();
                if (!activate(address) || bar.editing()) return finish("first click edited the address");
                click(address);
                if (!bar.editing()) return finish("second click did not edit the address");
                return finish(nullptr);
            }
        }];
        lg::runPlatformApp(app);
        [timer invalidate];
        app.closeWebTabs();
        return result;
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

lg::Rect nativeTabWindowRect(uintptr_t handle) {
    NSView* view = (__bridge NSView*)reinterpret_cast<void*>(handle);
    const NSRect rect = [view convertRect:view.bounds toView:nil];
    return {float(rect.origin.x), float(rect.origin.y), float(rect.size.width), float(rect.size.height)};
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
