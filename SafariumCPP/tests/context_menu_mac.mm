#include "safarium_app.hpp"
#include "system_wheel.hpp"
#include "store_json.hpp"
#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <cstdio>
#include <mutex>
#include <vector>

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

// Hold foreground activation without covering either browser or involving
// any of the user's applications. Exit on handoff or if the host fails.
int runMacActivationPeer() {
    @autoreleasepool {
        [NSApplication.sharedApplication setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidResignActiveNotification
            object:NSApp queue:nil usingBlock:^(NSNotification*) { [NSApp terminate:nil]; }];
        dispatch_async(dispatch_get_main_queue(), ^{ [NSApp activateIgnoringOtherApps:YES]; });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            [NSApp terminate:nil];
        });
        [NSApp run];
        return 0;
    }
}

// Drive the same native window and renderer as a normal click. A focus event
// alone cannot tell us whether AppKit has already delivered the mouse press.
int exerciseMacActivationClicks(safarium::SafariumApp& app, const std::string& url) {
    @autoreleasepool {
        app.setReducedMotion(true);
        app.settingsStore().data().tabLayout = "compact";
        __block NSWindow* browser = nil;
        __block NSWindow* peer = nil;
        auto lifecycle = app.configureNativeApplication();
        auto second = std::make_shared<safarium::SafariumApp>(false, app.browserProfile());
        second->setReducedMotion(true);
        const bool systemInput = std::getenv("SAFARIUM_TEST_SYSTEM_CLICKS") != nullptr;
        if (systemInput && !CGPreflightPostEventAccess()) {
            std::fprintf(stderr, "Activation click failure: system event posting is unavailable\n");
            return 1;
        }
        auto leaveApp = ^bool {
            NSTask* task = [NSTask new];
            task.executableURL = NSBundle.mainBundle.executableURL;
            task.arguments = @[@"--activation-peer"];
            return [task launchAndReturnError:nil];
        };
        enum Phase { setup, load, openPeer, clickExposed, checkExposed, clickOverlap, checkOverlap,
                     clickPage, checkPage, clickCurrent, checkCurrent, checkTab, checkAddress };
        __block Phase phase = setup;
        __block int result = 1;
        __block double clickTime = 0;
        const auto deadline = NSProcessInfo.processInfo.systemUptime + 20;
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
                return browser.isKeyWindow && app.toolbar().active() && !second->toolbar().active();
            };
            if (NSProcessInfo.processInfo.systemUptime > deadline) return finish("timeout");
            if (clickTime && NSProcessInfo.processInfo.systemUptime - clickTime > 2)
                return finish("the browser did not activate while the other app was running");
            if (phase == clickExposed || phase == clickOverlap || phase == clickPage || phase == clickCurrent) {
                if (NSApp.active) return;
                // NSApp.sendEvent bypasses WindowServer's activation path. Let
                // the system pick the receiver, with no window ID on the click.
                const NSPoint screen = [browser convertPointToScreen:NSMakePoint(
                    phase == clickOverlap ? 360 : 100, NSHeight(browser.contentView.bounds) - 180)];
                NSWindow* expected = phase == clickOverlap ? peer : browser;
                if ([NSWindow windowNumberAtPoint:screen belowWindowWithWindowNumber:0] != expected.windowNumber)
                    return finish("test window is covered");
                clickTime = NSProcessInfo.processInfo.systemUptime;
                const CGPoint location = CGPointMake(screen.x, CGDisplayBounds(CGMainDisplayID()).size.height - screen.y);
                for (auto type : {kCGEventLeftMouseDown, kCGEventLeftMouseUp}) {
                    auto event = CGEventCreateMouseEvent(nullptr, type, location, kCGMouseButtonLeft);
                    CGEventPost(kCGSessionEventTap, event);
                    CFRelease(event);
                }
                if (phase == clickExposed) phase = checkExposed;
                else if (phase == clickOverlap) phase = checkOverlap;
                else if (phase == clickPage) phase = checkPage;
                else phase = checkCurrent;
                return;
            }
            if (!NSApp.active || (clickTime && !NSApp.keyWindow)) return;
            clickTime = 0;
            const auto& bar = app.toolbar();
            if (phase == setup) {
                browser = NSApp.keyWindow;
                if (!browser) return;
                app.setNativeWindowHandleForTesting(browser.windowNumber);
                app.navigateActiveTab(url);
                app.openBackgroundTab(url + "#other");
                phase = load;
                return;
            }
            const auto& title = bar.tabs[bar.selected].title;
            const lg::Vec2 page{210, 180};
            if (phase == load && title == "Loaded" && app.activeTabHasNativeChildView()) {
                app.executeActiveTabJs(R"JS(
                    for (const type of ["mousedown", "mouseup", "click"])
                        document.addEventListener(type, () => document.title += " " + type, true);
                    document.title = "Ready";
                )JS");
                phase = openPeer;
            } else if (phase == openPeer && title == "Ready") {
                if (!app.openWindow(second)) return finish("could not open second browser");
                peer = NSApp.keyWindow;
                if (!peer || peer == browser) return finish("second browser did not become key");
                const NSRect work = browser.screen.visibleFrame;
                NSRect frame = NSMakeRect(NSMinX(work) + 20, NSMinY(work) + 20, 850, 540);
                [browser setFrame:frame display:YES];
                [peer setFrame:NSOffsetRect(frame, 240, 0) display:YES];
                if (systemInput) {
                    if (!leaveApp()) return finish("could not launch foreground app");
                    phase = clickExposed;
                } else {
                    if (!activate(page)) return finish("page click did not focus the window");
                    phase = checkTab;
                }
            } else if (phase == checkExposed) {
                if (!browser.isKeyWindow || !bar.active() || second->toolbar().active())
                    return finish("external click missed the exposed browser");
                if (title != "Ready") return finish("activation reached the page");
                [peer orderFront:nil];
                if (!leaveApp()) return finish("could not launch foreground app");
                phase = clickOverlap;
            } else if (phase == checkOverlap) {
                if (!peer.isKeyWindow || bar.active() || !second->toolbar().active())
                    return finish("external click missed the front browser in the overlap");
                // Place the windows side by side, allowing a narrow overlap
                // when the available screen is smaller than two minimum widths.
                const NSRect work = browser.screen.visibleFrame;
                const CGFloat width = std::max(browser.minSize.width, std::floor(NSWidth(work) / 2));
                const NSRect left = NSMakeRect(NSMinX(work), NSMinY(work), width, NSHeight(work));
                [browser setFrame:left display:YES];
                [peer setFrame:NSOffsetRect(left, NSWidth(work) - width, 0) display:YES];
                if (!leaveApp()) return finish("could not launch foreground app");
                phase = clickPage;
            } else if (phase == checkPage) {
                if (!browser.isKeyWindow || !bar.active() || second->toolbar().active())
                    return finish("direct activation missed the browser");
                if (title != "Ready") return finish("external activation reached the page");
                if (!leaveApp()) return finish("could not launch foreground app");
                phase = clickCurrent;
            } else if (phase == checkCurrent) {
                if (!browser.isKeyWindow || !bar.active() || second->toolbar().active())
                    return finish("clicking the last key window did not restore focus");
                if (title != "Ready") return finish("activation clicked through the last key window");
                if (!activate(page)) return finish("page click did not focus the window");
                phase = checkTab;
            } else if (phase == checkTab && title == "Ready mousedown mouseup click") {
                if (bar.selected != 0 || bar.tabs.size() != 2) return finish("unexpected tabs");
                const auto tab = bar.tabRect(1).center();
                if (!activate(tab) || bar.selected != 1) return finish("first click did not switch tabs");
                phase = checkAddress;
            } else if (phase == checkAddress && title == "Loaded") {
                const auto address = bar.tabRect(bar.selected).center();
                if (!activate(address) || !bar.editing()) return finish("first click did not edit the address");
                return finish(nullptr);
            }
        }];
        lg::runPlatformApp(app, std::move(lifecycle));
        lg::clearApplicationMenuBar();
        lg::setNotificationActivationCallback({});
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

@interface SafariumSidebarSyncRecorder : NSObject <SCStreamOutput> {
@public
    std::mutex mu;
    std::vector<std::pair<std::string, CGImageRef>> frames;
    std::string phase;
    CIContext* ciCtx;
}
@end

@implementation SafariumSidebarSyncRecorder
- (instancetype)init {
    self = [super init];
    if (self) {
        ciCtx = [CIContext context];
        phase = "idle";
    }
    return self;
}
- (void)dealloc {
    std::lock_guard<std::mutex> lock(mu);
    for (auto& kv : frames) {
        if (kv.second) CGImageRelease(kv.second);
    }
    frames.clear();
}
- (void)setPhase:(const char*)name {
    std::lock_guard<std::mutex> lock(mu);
    phase = name ? name : "idle";
}
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen) return;
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return;
    CFArrayRef attArr = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (attArr && CFArrayGetCount(attArr) > 0) {
        NSDictionary* att = (__bridge NSDictionary*)CFArrayGetValueAtIndex(attArr, 0);
        NSNumber* status = att[SCStreamFrameInfoStatus];
        if (status && status.integerValue != SCFrameStatusComplete) return;
    }
    CIImage* ci = [CIImage imageWithCVPixelBuffer:pb];
    CGImageRef cg = [ciCtx createCGImage:ci fromRect:ci.extent];
    if (!cg) return;
    std::lock_guard<std::mutex> lock(mu);
    frames.emplace_back(phase, cg);
}
@end

static NSView* findMetalSurfaceView(NSWindow* win) {
    if (!win || !win.contentView) return nil;
    for (NSView* sub in win.contentView.subviews) {
        if ([NSStringFromClass([sub class]) containsString:@"MetalSurface"]) return sub;
    }
    return nil;
}

static bool saveCGImagePNG(CGImageRef cg, const std::string& path) {
    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
                                                                (__bridge CFStringRef)UTTypePNG.identifier, 1, nullptr);
    if (!dst) return false;
    CGImageDestinationAddImage(dst, cg, nullptr);
    bool ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    return ok;
}

// Verify that opening/closing/reversing the sidebar and top overshoot produce
// zero white vertical/horizontal seam frames on a dark page in Light Mode.
int exerciseMacSidebarSync(safarium::SafariumApp& app, const std::string& darkPageUrl, const std::string& dumpDir) {
    @autoreleasepool {
        app.setReducedMotion(false);
        app.setDarkMode(false, true);
        __block int result = 1;
        __block int phase = 0;
        __block double phaseStart = 0;
        __block NSWindow* window = nil;
        __block SCStream* stream = nil;
        __block BOOL streamReady = NO;
        __block BOOL streamStopped = NO;
        __block BOOL sawSyncLayerVisible = NO;
        __block BOOL sawHandbackAfterOpen = NO;
        __block BOOL sawHandbackAfterClose = NO;
        __block int overshootStep = 0;
        SafariumSidebarSyncRecorder* recorder = [[SafariumSidebarSyncRecorder alloc] init];
        dispatch_queue_t capQ = dispatch_queue_create("safarium.sidebar.sync.cap", DISPATCH_QUEUE_SERIAL);

        const double deadline = NSProcessInfo.processInfo.systemUptime + 22.0;
        NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:0.016 repeats:YES block:^(NSTimer* timer) {
            const double now = NSProcessInfo.processInfo.systemUptime;
            if (now > deadline) {
                std::fprintf(stderr, "[SidebarSync] timeout in phase %d\n", phase);
                if (stream && !streamStopped) {
                    streamStopped = YES;
                    [stream stopCaptureWithCompletionHandler:^(NSError*) {}];
                }
                [timer invalidate];
                lg::requestApplicationQuit();
                return;
            }
            if (phase == 0) {
                window = NSApp.keyWindow;
                if (!window || !NSApp.active) return;
                app.setNativeWindowHandleForTesting(window.windowNumber);
                app.setDarkMode(false, true);
                app.setSidebarOpen(false, true);
                app.navigateActiveTab(darkPageUrl);
                phase = 1;
                phaseStart = now;
                return;
            }
            if (phase == 1) {
                const auto& bar = app.toolbar();
                const auto& title = bar.tabs[bar.selected].title;
                if (app.isActiveWebLoading() || !app.activeTabHasNativeChildView() || title != "DarkSidebarTest") return;
                if (now - phaseStart < 0.35) return;
                const CGWindowID wid = (CGWindowID)window.windowNumber;
                const int capW = std::max(400, (int)std::lround(window.frame.size.width));
                const int capH = std::max(300, (int)std::lround(window.frame.size.height));
                phase = 2;
                [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                           onScreenWindowsOnly:NO
                                                             completionHandler:^(SCShareableContent* content, NSError* err) {
                    if (err || !content) {
                        std::fprintf(stderr, "[SidebarSync] ScreenCaptureKit unavailable: %s\n",
                                     err ? err.localizedDescription.UTF8String : "null");
                        dispatch_async(dispatch_get_main_queue(), ^{
                            result = 77; // skip when Screen Recording permission is unavailable
                            [timer invalidate];
                            lg::requestApplicationQuit();
                        });
                        return;
                    }
                    SCWindow* target = nil;
                    for (SCWindow* w in content.windows) {
                        if (w.windowID == wid) { target = w; break; }
                    }
                    if (!target) {
                        std::fprintf(stderr, "[SidebarSync] target window not found\n");
                        dispatch_async(dispatch_get_main_queue(), ^{
                            [timer invalidate];
                            lg::requestApplicationQuit();
                        });
                        return;
                    }
                    SCContentFilter* filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:target];
                    SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
                    cfg.width = capW;
                    cfg.height = capH;
                    cfg.minimumFrameInterval = CMTimeMake(1, 120);
                    cfg.queueDepth = 8;
                    cfg.showsCursor = NO;
                    SCStream* s = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:nil];
                    NSError* addErr = nil;
                    if (![s addStreamOutput:recorder type:SCStreamOutputTypeScreen sampleHandlerQueue:capQ error:&addErr]) {
                        std::fprintf(stderr, "[SidebarSync] addStreamOutput failed\n");
                        dispatch_async(dispatch_get_main_queue(), ^{
                            [timer invalidate];
                            lg::requestApplicationQuit();
                        });
                        return;
                    }
                    [s startCaptureWithCompletionHandler:^(NSError* startErr) {
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (startErr) {
                                std::fprintf(stderr, "[SidebarSync] startCapture failed: %s\n",
                                             startErr.localizedDescription.UTF8String);
                                result = 77;
                                [timer invalidate];
                                lg::requestApplicationQuit();
                                return;
                            }
                            stream = s;
                            streamReady = YES;
                        });
                    }];
                }];
                return;
            }
            if (phase == 2) {
                if (!streamReady) return;
                [recorder setPhase:"open"];
                app.setSidebarOpen(true);
                phase = 3;
                phaseStart = now;
                return;
            }
            auto inspectLayers = [](NSWindow* w, BOOL* syncVis, float* mlOpacity) {
                *syncVis = NO;
                *mlOpacity = 1.0f;
                NSView* surf = findMetalSurfaceView(w);
                if (!surf || !surf.layer) return;
                for (CALayer* sub in surf.layer.sublayers) {
                    if ([sub isKindOfClass:[CAMetalLayer class]]) *mlOpacity = sub.opacity;
                    else if (!sub.isHidden) *syncVis = YES;
                }
            };
            if (phase == 3) {
                BOOL sv = NO; float op = 1.0f;
                inspectLayers(window, &sv, &op);
                if (sv) sawSyncLayerVisible = YES;
                if (now - phaseStart < 0.60) return;
                inspectLayers(window, &sv, &op);
                if (!sv && op > 0.99f) sawHandbackAfterOpen = YES;
                [recorder setPhase:"close"];
                app.setSidebarOpen(false);
                phase = 4;
                phaseStart = now;
                return;
            }
            if (phase == 4) {
                BOOL sv = NO; float op = 1.0f;
                inspectLayers(window, &sv, &op);
                if (sv) sawSyncLayerVisible = YES;
                if (now - phaseStart < 0.60) return;
                inspectLayers(window, &sv, &op);
                if (!sv && op > 0.99f) sawHandbackAfterClose = YES;
                [recorder setPhase:"reverse_open"];
                app.setSidebarOpen(true);
                phase = 5;
                phaseStart = now;
                return;
            }
            if (phase == 5) {
                if (now - phaseStart < 0.14) return;
                [recorder setPhase:"reverse_close"];
                app.setSidebarOpen(false);
                phase = 6;
                phaseStart = now;
                return;
            }
            if (phase == 6) {
                if (now - phaseStart < 0.50) return;
                [recorder setPhase:"overshoot"];
                overshootStep = 0;
                phase = 7;
                phaseStart = now;
                return;
            }
            if (phase == 7) {
                auto sendScroll = [&](lg::ScrollPhase sp, float dy) {
                    auto ev = lg::InputEvent::signal(lg::InputEvent::Scroll);
                    ev.x = 500; ev.y = 400; ev.dy = dy; ev.precise = true; ev.phase = sp;
                    ev.contactCount = (sp == lg::ScrollPhase::Ended) ? 0 : 2;
                    ev.contactSource = lg::GestureContactSource::PhysicalIndirect;
                    app.onInput(ev);
                };
                if (overshootStep == 0) sendScroll(lg::ScrollPhase::Began, 22.f);
                else if (overshootStep < 8) sendScroll(lg::ScrollPhase::Changed, 26.f);
                else if (overshootStep == 8) sendScroll(lg::ScrollPhase::Ended, 0.f);
                ++overshootStep;
                if (now - phaseStart < 0.70) return;
                phase = 8;
                streamStopped = YES;
                [stream stopCaptureWithCompletionHandler:^(NSError*) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        phase = 9;
                    });
                }];
                return;
            }
            if (phase == 9) {
                std::lock_guard<std::mutex> lock(recorder->mu);
                int total = (int)recorder->frames.size();
                int verticalWhiteSeamFrames = 0;
                int bodyWhiteSeamFrames = 0;
                int overshootWhiteFrames = 0;
                int missingToolbarUiFrames = 0;
                std::string firstIssue;
                int saved = 0;
                for (int fi = 0; fi < total; ++fi) {
                    const auto& [ph, cg] = recorder->frames[fi];
                    const size_t w = CGImageGetWidth(cg);
                    const size_t h = CGImageGetHeight(cg);
                    if (w < 320 || h < 420) continue;
                    std::vector<uint8_t> px(w * h * 4);
                    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                                             uint32_t(kCGImageAlphaPremultipliedLast) | uint32_t(kCGBitmapByteOrder32Big));
                    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), cg);
                    CGContextRelease(ctx);
                    CGColorSpaceRelease(cs);

                    // 0) Verify toolbar icons/text rendered (right toolbar pill glyphs must have bright pixels)
                    int rightGlyphPixels = 0;
                    for (size_t y = 16; y < 38 && y < h; ++y) {
                        for (size_t x = w > 180 ? w - 160 : 0; x + 8 < w; ++x) {
                            const size_t idx = (y * w + x) * 4;
                            if (px[idx] > 140 && px[idx + 1] > 140 && px[idx + 2] > 140) ++rightGlyphPixels;
                        }
                    }
                    const bool missingUi = rightGlyphPixels < 25;
                    if (missingUi) ++missingToolbarUiFrames;

                    // 1) Scan lower dark band y=[360..h-30], x=[12..280] where both sidebar and dark page have zero white text
                    int maxWhiteColInBody = 0;
                    int worstX = -1;
                    const size_t yBody0 = std::min<size_t>(360, h / 2);
                    const size_t yBody1 = h - 30;
                    const size_t xMax = std::min<size_t>(280, w - 12);
                    for (size_t x = 12; x < xMax; ++x) {
                        int colBright = 0;
                        for (size_t y = yBody0; y < yBody1; ++y) {
                            const size_t idx = (y * w + x) * 4;
                            if (px[idx] > 175 && px[idx + 1] > 175 && px[idx + 2] > 175) ++colBright;
                        }
                        if (colBright > maxWhiteColInBody) {
                            maxWhiteColInBody = colBright;
                            worstX = (int)x;
                        }
                    }
                    // 2) Full-height vertical seam check y=[60..h-30], x=[12..280]
                    int maxVertBright = 0;
                    for (size_t x = 12; x < xMax; ++x) {
                        int colBright = 0;
                        for (size_t y = 60; y < yBody1; ++y) {
                            const size_t idx = (y * w + x) * 4;
                            if (px[idx] > 175 && px[idx + 1] > 175 && px[idx + 2] > 175) ++colBright;
                        }
                        if (colBright > maxVertBright) maxVertBright = colBright;
                    }
                    // 3) Overshoot horizontal white bar check across page center x=[300..w-40], y=[55..140]
                    int maxHorizBright = 0;
                    if (ph == "overshoot" && w > 380) {
                        for (size_t y = 55; y < std::min<size_t>(140, h - 30); ++y) {
                            int rowBright = 0;
                            for (size_t x = 300; x < w - 40; ++x) {
                                const size_t idx = (y * w + x) * 4;
                                if (px[idx] > 175 && px[idx + 1] > 175 && px[idx + 2] > 175) ++rowBright;
                            }
                            if (rowBright > maxHorizBright) maxHorizBright = rowBright;
                        }
                    }

                    const bool bodySeam = maxWhiteColInBody > 20;
                    const bool vertSeam = maxVertBright > (int)((yBody1 - 60) * 0.35);
                    const bool overSeam = maxHorizBright > (int)((w - 340) * 0.35);
                    if (bodySeam) ++bodyWhiteSeamFrames;
                    if (vertSeam) ++verticalWhiteSeamFrames;
                    if (overSeam) ++overshootWhiteFrames;
                    if (bodySeam || vertSeam || overSeam || missingUi) {
                        std::fprintf(stderr, "[SEAM] f%d(%s) bodyBright=%d@x=%d vertBright=%d overBright=%d uiPx=%d\n",
                                     fi, ph.c_str(), maxWhiteColInBody, worstX, maxVertBright, maxHorizBright, rightGlyphPixels);
                    }
                    if ((bodySeam || vertSeam || overSeam || missingUi) && firstIssue.empty()) {
                        char buf[256];
                        std::snprintf(buf, sizeof(buf), "f%d(%s) bodyBright=%d@x=%d vertBright=%d overBright=%d uiPx=%d",
                                      fi, ph.c_str(), maxWhiteColInBody, worstX, maxVertBright, maxHorizBright, rightGlyphPixels);
                        firstIssue = buf;
                    }
                    if (!dumpDir.empty() && ((bodySeam || vertSeam || overSeam || missingUi) ||
                        (saved < 18 && (fi % std::max(1, total / 16) == 0)))) {
                        saveCGImagePNG(cg, dumpDir + "/frame_" + std::to_string(fi) + "_" + ph + ".png");
                        ++saved;
                    }
                }
                std::fprintf(stderr,
                             "[SidebarSync] frames=%d syncVisible=%d handbackOpen=%d handbackClose=%d "
                             "bodySeam=%d vertSeam=%d overSeam=%d missingUi=%d %s\n",
                             total, sawSyncLayerVisible ? 1 : 0, sawHandbackAfterOpen ? 1 : 0,
                             sawHandbackAfterClose ? 1 : 0, bodyWhiteSeamFrames, verticalWhiteSeamFrames,
                             overshootWhiteFrames, missingToolbarUiFrames, firstIssue.c_str());
                if (total >= 20 && sawSyncLayerVisible && sawHandbackAfterOpen && sawHandbackAfterClose &&
                    bodyWhiteSeamFrames == 0 && verticalWhiteSeamFrames == 0 && overshootWhiteFrames == 0 &&
                    missingToolbarUiFrames == 0) {
                    result = 0;
                }
                [timer invalidate];
                lg::requestApplicationQuit();
            }
        }];
        lg::runPlatformApp(app);
        [timer invalidate];
        app.closeWebTabs();
        return result;
    }
}

static bool captureWindowShot(CGWindowID wid, int w, int h, const std::string& outPath) {
    if (outPath.empty()) return true;
    __block CGImageRef captured = nullptr;
    __block BOOL done = NO;
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                               onScreenWindowsOnly:NO
                                                 completionHandler:^(SCShareableContent* content, NSError* err) {
        SCWindow* target = nil;
        if (!err && content) {
            for (SCWindow* win in content.windows) {
                if (win.windowID == wid) { target = win; break; }
            }
        }
        if (!target) { done = YES; return; }
        SCContentFilter* filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:target];
        SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = (size_t)std::max(1, w * 2);
        cfg.height = (size_t)std::max(1, h * 2);
        cfg.scalesToFit = YES;
        cfg.showsCursor = NO;
        [SCScreenshotManager captureImageWithFilter:filter
                                      configuration:cfg
                                  completionHandler:^(CGImageRef img, NSError*) {
            if (img) captured = CGImageRetain(img);
            done = YES;
        }];
    }];
    const double deadline = NSProcessInfo.processInfo.systemUptime + 4.0;
    while (!done && NSProcessInfo.processInfo.systemUptime < deadline) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    }
    if (!captured) return false;
    const bool ok = saveCGImagePNG(captured, outPath);
    CGImageRelease(captured);
    return ok;
}

int exerciseMacWindowOpacity(safarium::SafariumApp& app, const std::string& lightPageUrl, const std::string& darkPageUrl, const std::string& dumpDir) {
    @autoreleasepool {
        NSApplication* nsApp = [NSApplication sharedApplication];
        [nsApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        app.setReducedMotion(false);
        app.setDarkMode(false, true);
        app.settingsStore().data().showBackgroundImage = false;
        app.settingsStore().data().refractiveGlassToolbar = false;

        constexpr CGFloat W = 1028.0, H = 800.0;
        NSWindowStyleMask mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                 NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable |
                                 NSWindowStyleMaskFullSizeContentView;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(120, 120, W, H)
                                                       styleMask:mask
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        window.releasedWhenClosed = NO;
        window.hasShadow = YES;
        window.titlebarAppearsTransparent = YES;
        window.titleVisibility = NSWindowTitleHidden;

        Class metalViewCls = NSClassFromString(@"GlassMetalView");
        if (!metalViewCls) {
            std::fprintf(stderr, "[WindowOpacity] GlassMetalView class missing\n");
            [window close];
            return 1;
        }
        NSView* metalView = [[metalViewCls alloc] initWithFrame:NSMakeRect(0, 0, W, H)];
        window.contentView = metalView;
        [window orderBack:nil];

        CAMetalLayer* metalLayer = [metalView valueForKey:@"metalLayer"];
        NSView* blurView = [metalView valueForKey:@"backdropBlurView"];
        if (!metalLayer || !blurView) {
            std::fprintf(stderr, "[WindowOpacity] metalLayer or backdropBlurView missing\n");
            [window close];
            return 1;
        }

        const CGFloat scale = window.backingScaleFactor > 0 ? window.backingScaleFactor : 2.0;
        lg::MetalRenderer renderer;
        if (!renderer.init((__bridge void*)metalLayer, (float)scale)) {
            std::fprintf(stderr, "[WindowOpacity] MetalRenderer init failed\n");
            [window close];
            return 1;
        }
        renderer.resize((int)std::lround(W * scale), (int)std::lround(H * scale), (float)scale);
        app.setViewport((float)W, (float)H);
        app.setNativeWindowHandleForTesting((uintptr_t)window.windowNumber);

        SEL syncSel = NSSelectorFromString(@"syncBehindWindowBlur:darkMode:hasUnderlay:");
        using SyncFn = void (*)(id, SEL, BOOL, BOOL, BOOL);
        SyncFn syncFn = reinterpret_cast<SyncFn>([metalView methodForSelector:syncSel]);
        if (!syncFn) {
            std::fprintf(stderr, "[WindowOpacity] syncBehindWindowBlur selector missing\n");
            [window close];
            return 1;
        }

        auto pumpFrame = [&](float dt = 0.016f) -> lg::DrawList {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
            app.tick(dt);
            lg::DrawList dl;
            app.buildDrawList(dl, renderer);
            const BOOL rawBehind = (dl.backdrop.style == (uint32_t)lg::BackdropStyle::BehindWindowBlur);
            const BOOL dark = (dl.backdrop.darkMode != 0u);
            const BOOL hasUnderlay = (dl.underlayPunchoutRect.w > 0.f && dl.underlayPunchoutRect.h > 0.f);
            // Pass raw BehindWindowBlur directly so syncBehindWindowBlur itself
            // enforces desktopBlur = enabled && !hasUnderlay.
            syncFn(metalView, syncSel, rawBehind, dark, hasUnderlay);
            renderer.renderImmediate(dl, true);
            [CATransaction flush];
            return dl;
        };

        auto fail = [&](const char* msg) -> int {
            std::fprintf(stderr, "[WindowOpacity FAIL] %s (opaque=%d blurHidden=%d metalOpaque=%d)\n",
                         msg, window.opaque ? 1 : 0, blurView.isHidden ? 1 : 0, metalLayer.opaque ? 1 : 0);
            app.closeWebTabs();
            [window close];
            return 1;
        };

        auto findToolbarBackdrop = ^NSView*() {
            for (NSView* sub in window.contentView.subviews) {
                if ([NSStringFromClass([sub class]) isEqualToString:@"SXNativeToolbarBackdropView"] && !sub.isHidden) {
                    return sub;
                }
            }
            return (NSView*)nil;
        };

        // 1) Plain Start Page without wallpaper keeps behind-window desktop blur.
        lg::DrawList dl;
        for (int i = 0; i < 6; ++i) dl = pumpFrame();
        if (dl.backdrop.style != (uint32_t)lg::BackdropStyle::BehindWindowBlur ||
            dl.underlayPunchoutRect.w > 0.f || window.opaque || blurView.isHidden || metalLayer.opaque) {
            return fail("Start Page did not keep behind-window desktop blur");
        }
        if (!dumpDir.empty()) captureWindowShot((CGWindowID)window.windowNumber, (int)W, (int)H, dumpDir + "/01_start_page.png");

        // 2) Live Web Page (non-refractive) must keep window opaque and hide backdropBlurView.
        app.navigateActiveTab(lightPageUrl);
        const double loadDeadline = NSProcessInfo.processInfo.systemUptime + 12.0;
        while (NSProcessInfo.processInfo.systemUptime < loadDeadline) {
            dl = pumpFrame();
            const auto& bar = app.toolbar();
            if (!app.isActiveWebLoading() && app.activeTabHasNativeChildView() &&
                bar.selected >= 0 && bar.selected < (int)bar.tabs.size() &&
                bar.tabs[bar.selected].title == "OpacityTest" &&
                dl.underlayPunchoutRect.w > 0.f && dl.underlayPunchoutRect.h > 0.f) {
                break;
            }
        }
        for (int i = 0; i < 12; ++i) dl = pumpFrame();
        if (dl.underlayPunchoutRect.w <= 0.f || !app.toolbar().nativeToolbarBackdrop) {
            return fail("Live web page did not activate native live toolbar underlay");
        }
        if (!window.opaque || !blurView.isHidden || metalLayer.opaque) {
            return fail("Live web page (non-refractive) enabled behind-window blur or broke window opacity");
        }
        if (!dumpDir.empty()) captureWindowShot((CGWindowID)window.windowNumber, (int)W, (int)H, dumpDir + "/02_web_nonrefractive.png");

        // 3) Live Web Page (refractive light) stays opaque and hides the inactive dark NSGlassEffectView.
        app.settingsStore().data().refractiveGlassToolbar = true;
        app.settingsStore().data().refractiveGlassFrost = 12.f;
        for (int i = 0; i < 8; ++i) dl = pumpFrame();
        if (!window.opaque || !blurView.isHidden || metalLayer.opaque) {
            return fail("Live web page (refractive light) enabled behind-window blur or broke window opacity");
        }
        NSView* tb = findToolbarBackdrop();
        if (!tb) return fail("SXNativeToolbarBackdropView missing in refractive mode");
        NSView* glassHost = [tb valueForKey:@"liquidGlassHost"];
        NSView* lightGV = [tb valueForKey:@"liquidGlassLightView"];
        NSView* darkGV = [tb valueForKey:@"liquidGlassDarkView"];
        if (glassHost && (glassHost.isHidden || lightGV.isHidden || !darkGV.isHidden)) {
            std::fprintf(stderr, "[WindowOpacity] refractive light glass state hostH=%d lightH=%d darkH=%d\n",
                         glassHost.isHidden ? 1 : 0, lightGV.isHidden ? 1 : 0, darkGV.isHidden ? 1 : 0);
            return fail("Inactive dark NSGlassEffectView was not hidden in light refractive mode");
        }
        if (!dumpDir.empty()) captureWindowShot((CGWindowID)window.windowNumber, (int)W, (int)H, dumpDir + "/03_web_refractive_light.png");

        // 4) Animated switch to dark page/mode hides the inactive light NSGlassEffectView after settle.
        app.setDarkMode(true, false);
        app.navigateActiveTab(darkPageUrl);
        const double darkLoadDeadline = NSProcessInfo.processInfo.systemUptime + 10.0;
        while (NSProcessInfo.processInfo.systemUptime < darkLoadDeadline) {
            dl = pumpFrame();
            const auto& bar = app.toolbar();
            if (!app.isActiveWebLoading() && app.activeTabHasNativeChildView() &&
                bar.selected >= 0 && bar.selected < (int)bar.tabs.size() &&
                bar.tabs[bar.selected].title == "OpacityDark" &&
                dl.underlayPunchoutRect.w > 0.f && dl.underlayPunchoutRect.h > 0.f) {
                break;
            }
        }
        const double fadeDeadline = NSProcessInfo.processInfo.systemUptime + 0.55;
        while (NSProcessInfo.processInfo.systemUptime < fadeDeadline) {
            dl = pumpFrame();
        }
        if (!window.opaque || !blurView.isHidden || metalLayer.opaque) {
            return fail("Live web page (refractive dark) enabled behind-window blur or broke window opacity");
        }
        tb = findToolbarBackdrop();
        if (!tb) return fail("SXNativeToolbarBackdropView missing in dark refractive mode");
        glassHost = [tb valueForKey:@"liquidGlassHost"];
        lightGV = [tb valueForKey:@"liquidGlassLightView"];
        darkGV = [tb valueForKey:@"liquidGlassDarkView"];
        if (glassHost && (glassHost.isHidden || !lightGV.isHidden || darkGV.isHidden)) {
            std::fprintf(stderr, "[WindowOpacity] refractive dark glass state hostH=%d lightH=%d darkH=%d\n",
                         glassHost.isHidden ? 1 : 0, lightGV.isHidden ? 1 : 0, darkGV.isHidden ? 1 : 0);
            return fail("Inactive light NSGlassEffectView was not hidden after dark transition");
        }
        if (!dumpDir.empty()) captureWindowShot((CGWindowID)window.windowNumber, (int)W, (int)H, dumpDir + "/04_web_refractive_dark.png");

        // 5) Tab Overview restores behind-window desktop blur cleanly.
        app.setTabOverviewOpen(true, true);
        for (int i = 0; i < 6; ++i) dl = pumpFrame();
        if (window.opaque || blurView.isHidden || metalLayer.opaque) {
            return fail("Tab Overview did not restore behind-window desktop blur");
        }
        if (!dumpDir.empty()) captureWindowShot((CGWindowID)window.windowNumber, (int)W, (int)H, dumpDir + "/05_tab_overview.png");

        std::fprintf(stderr, "Window opacity and glass checks completed\n");
        app.closeWebTabs();
        [window close];
        return 0;
    }
}
