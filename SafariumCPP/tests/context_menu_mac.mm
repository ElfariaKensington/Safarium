#include "safarium_app.hpp"
#include "system_wheel.hpp"
#include "store_json.hpp"
#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <cstdio>
#include <fstream>
#include <iostream>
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
@property(nonatomic) NSInteger draggingSequenceNumber;
@end
@implementation SafariumTestTextDrag
- (instancetype)init {
    self = [super init];
    if (self) _draggingSequenceNumber = 1;
    return self;
}
- (NSDragOperation)draggingSourceOperationMask { return NSDragOperationCopy; }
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
        __block std::string expectedTitle = "Ready";
        const std::string clickEvents = " mousedown mouseup click";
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
                if (expected == browser) expectedTitle += clickEvents;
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
            // The first press must reach the page once, including when returning
            // from another app. Allow CEF to deliver the DOM events asynchronously.
            if (phase == checkExposed || phase == checkPage || phase == checkCurrent) {
                if (!expectedTitle.starts_with(title)) return finish("unexpected activation click sequence");
                if (title != expectedTitle) return;
            }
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
                [peer orderFront:nil];
                if (!leaveApp()) return finish("could not launch foreground app");
                phase = clickOverlap;
            } else if (phase == checkOverlap) {
                if (!peer.isKeyWindow || bar.active() || !second->toolbar().active())
                    return finish("external click missed the front browser in the overlap");
                if (title != expectedTitle) return finish("overlap click reached the back window");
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
                if (!leaveApp()) return finish("could not launch foreground app");
                phase = clickCurrent;
            } else if (phase == checkCurrent) {
                if (!browser.isKeyWindow || !bar.active() || second->toolbar().active())
                    return finish("clicking the last key window did not restore focus");
                if (!activate(page)) return finish("page click did not focus the window");
                phase = checkTab;
            } else if (phase == checkTab && title == expectedTitle + clickEvents) {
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

#import <sys/socket.h>
#import <netinet/in.h>
#import <arpa/inet.h>
#import <unistd.h>
#import <thread>

namespace {
struct LocalHttpServer {
    int fd = -1;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::thread th;
    std::string body;

    bool start(const char* ip, std::string html) {
        body = std::move(html);
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return false;
        int yes = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        ::inet_pton(AF_INET, ip, &addr.sin_addr);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 8) != 0) {
            ::close(fd); fd = -1; return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::close(fd); fd = -1; return false;
        }
        port = ntohs(addr.sin_port);
        th = std::thread([this]() {
            while (!stop.load(std::memory_order_acquire)) {
                fd_set rfds; FD_ZERO(&rfds); FD_SET(fd, &rfds);
                timeval tv{0, 100000};
                if (::select(fd + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
                int c = ::accept(fd, nullptr, nullptr);
                if (c < 0) continue;
                timeval rtv{0, 250000};
                ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
                char req[2048];
                (void)::read(c, req, sizeof(req));
                std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
                                   std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                (void)::write(c, resp.data(), resp.size());
                ::close(c);
            }
        });
        return true;
    }
    ~LocalHttpServer() {
        stop.store(true, std::memory_order_release);
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
            fd = -1;
        }
        if (th.joinable()) th.join();
    }
};

NSWindow* findFullscreenVideoWindow() {
    Class cls = NSClassFromString(@"SXHTMLVideoFullscreenWindow");
    if (!cls) return nil;
    for (NSWindow* w in [NSApp windows]) {
        if ([w isKindOfClass:cls] && w.isVisible) return w;
    }
    return nil;
}

NSEvent* fsMouse(NSWindow* win, NSView* targetView, NSEventType type, CGFloat topX, CGFloat topY,
                 NSEventModifierFlags flags = 0, NSInteger clickCount = 1, NSInteger button = 0) {
    NSView* v = targetView ?: win.contentView;
    NSPoint localInView = NSMakePoint(topX, NSHeight(v.bounds) - topY);
    NSPoint localInWin = [v convertPoint:localInView toView:nil];
    return [NSEvent mouseEventWithType:type location:localInWin modifierFlags:flags
        timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:win.windowNumber
        context:nil eventNumber:1 clickCount:clickCount pressure:(type == NSEventTypeLeftMouseDown || type == NSEventTypeLeftMouseDragged ? 1.0f : 0.0f)];
    (void)button;
}

NSView* findLiveWebView(NSWindow* fw) {
    Class cls = NSClassFromString(@"SXFullscreenLiveWebView");
    if (!fw || !fw.contentView || !cls) return nil;
    NSMutableArray<NSView*>* stack = [NSMutableArray arrayWithObject:fw.contentView];
    while (stack.count > 0) {
        NSView* cur = stack.lastObject;
        [stack removeLastObject];
        if ([cur isKindOfClass:cls]) return cur;
        if (cur.subviews.count > 0) [stack addObjectsFromArray:cur.subviews];
    }
    return nil;
}

NSEvent* fsKey(NSWindow* win, NSEventType type, uint16_t keyCode, NSString* chars, NSString* charsNoMod,
               NSEventModifierFlags flags = 0) {
    return [NSEvent keyEventWithType:type location:NSZeroPoint modifierFlags:flags
        timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:win.windowNumber
        context:nil characters:chars charactersIgnoringModifiers:charsNoMod isARepeat:NO keyCode:keyCode];
}
} // namespace

int exerciseMacFullscreenInteraction(safarium::SafariumApp& app) {
    using namespace safarium;
    @autoreleasepool {
        // Unbundled CLI test binaries cannot enter native macOS Spaces without an app bundle;
        // same-space mode exercises the exact SXHTMLVideoFullscreenWindow/SXFullscreenLiveWebView/CEF path.
        setenv("SAFARIUM_FS_SAME_SPACE", "1", 0);
        std::string iframeHtml = R"HTML(<!doctype html><html><head><style>
            html,body{margin:0;height:100%;background:#1e293b;color:#fff;}
            #wrap{position:relative;width:100%;height:100%;}
            video{width:100%;height:100%;display:block;}
            #hit{display:none;position:absolute;right:16px;bottom:16px;width:120px;height:40px;background:#16a34a;border:0;color:#fff;}
            #wrap:fullscreen #hit{display:block;}
        </style></head><body><div id="wrap"><video id="v" muted autoplay playsinline></video><button id="hit">Hit</button></div>
        <script>
            const c=document.createElement('canvas');c.width=160;c.height=90;c.getContext('2d').fillRect(0,0,160,90);
            document.getElementById('v').srcObject=c.captureStream(10);
            const r={loaded:true,clicked:false,fs:false,hit:false,down:null,keys:[],err:''};
            const send=()=>{r.fs=!!document.fullscreenElement;parent.postMessage({__oo:1,...r},'*');};
            document.addEventListener('fullscreenchange',send);
            addEventListener('mousedown',e=>{r.down={x:e.clientX,y:e.clientY};send();},true);
            addEventListener('keydown',e=>{r.keys.push({k:e.key,c:e.keyCode});send();},true);
            document.getElementById('hit').onclick=()=>{r.hit=true;send();};
            document.getElementById('wrap').onclick=()=>{r.clicked=true;send();if(!document.fullscreenElement)document.getElementById('wrap').requestFullscreen().catch(e=>{r.err=(e&&e.name?e.name+':':'')+(e&&e.message?e.message:String(e));send();});};
            send();
        </script></body></html>)HTML";

        LocalHttpServer crossSrv;
        if (!crossSrv.start("127.0.0.1", iframeHtml)) {
            std::fprintf(stderr, "FS interaction: failed to start cross-origin server\n");
            return 1;
        }
        std::string crossUrl = "http://localhost:" + std::to_string(crossSrv.port) + "/";
        std::string mainHtml = R"HTML(<!doctype html><html><head><title>FSMATRIX</title><style>
            html,body{margin:0;padding:0;background:#0f172a;color:#fff;font:14px -apple-system,sans-serif;}
            #custom{position:relative;width:320px;height:180px;background:#000;}
            #custom video{width:100%;height:100%;display:block;}
            #fs-bar{display:none;position:fixed;left:0;right:0;bottom:0;height:48px;background:rgba(0,0,0,.8);align-items:center;justify-content:space-between;padding:0 12px;}
            #custom:fullscreen #fs-bar{display:flex;}
            #fs-scrub{flex:1;height:28px;margin:0 12px;background:#444;}
            #fs-exit{width:100px;height:36px;background:#2563eb;color:#fff;border:0;cursor:pointer;}
            #fs-hide-cur{position:fixed;left:16px;top:16px;width:80px;height:40px;cursor:none;background:#111;}
            #nonvideo{width:240px;height:140px;background:#334155;}
            #nonvideo:fullscreen{width:100vw;height:100vh;display:flex;align-items:flex-end;}
            #nv-exit{width:100px;height:36px;}
            #win-probe{position:fixed;left:40px;top:40px;width:120px;height:36px;}
            #oopif{width:320px;height:180px;border:0;}
        </style></head><body>
            <button id="win-probe">WinProbe</button>
            <div style="height:90px"></div>
            <div id="custom"><video id="cv" muted autoplay playsinline></video>
                <div id="fs-hide-cur"></div>
                <div id="fs-bar"><span>L</span><div id="fs-scrub"></div><button id="fs-exit">Exit</button></div>
            </div>
            <video id="bare" muted autoplay playsinline style="width:240px;height:135px;display:block;"></video>
            <video id="ctrl" controls muted autoplay playsinline style="width:240px;height:135px;display:block;"></video>
            <div id="sh-open"></div><div id="sh-closed"></div>
            <div id="nonvideo"><button id="nv-exit">NVExit</button></div>
            <iframe id="oopif" allow="fullscreen" src=")HTML" + crossUrl + R"HTML("></iframe>
            <div style="height:2600px"></div>
            <video id="feed" muted autoplay playsinline style="width:240px;height:135px;display:block;"></video>
            <div style="height:800px"></div>
            <script>
                const c=document.createElement('canvas');c.width=160;c.height=90;const x=c.getContext('2d');
                setInterval(()=>{x.fillStyle='#1d4ed8';x.fillRect(0,0,160,90);},50);
                const stream=c.captureStream(15);
                for (const v of document.querySelectorAll('video')) { v.srcObject=stream; v.play().catch(()=>{}); }
                const osr=document.getElementById('sh-open').attachShadow({mode:'open'});
                const ov=document.createElement('video');ov.muted=true;ov.autoplay=true;ov.playsInline=true;ov.controls=true;ov.srcObject=stream;osr.appendChild(ov);
                const csr=document.getElementById('sh-closed').attachShadow({mode:'closed'});
                const cv2=document.createElement('video');cv2.muted=true;cv2.autoplay=true;cv2.playsInline=true;cv2.srcObject=stream;csr.appendChild(cv2);
                window.__ov=ov; window.__cv2=cv2;
                window.__ev={move:null,down:null,up:null,ctx:null,drag:0,keys:[],clicked:[],oo:null};
                addEventListener('mousemove',e=>{window.__ev.move={x:e.clientX,y:e.clientY,b:e.buttons};if(e.buttons&1)window.__ev.drag++;},true);
                addEventListener('mousedown',e=>{window.__ev.down={x:e.clientX,y:e.clientY,s:e.shiftKey,btn:e.button};},true);
                addEventListener('mouseup',e=>{window.__ev.up={x:e.clientX,y:e.clientY,btn:e.button};},true);
                addEventListener('contextmenu',e=>{e.preventDefault();window.__ev.ctx={x:e.clientX,y:e.clientY};},true);
                addEventListener('keydown',e=>{window.__ev.keys.push({k:e.key,c:e.keyCode});},true);
                document.getElementById('fs-exit').onclick=()=>{window.__ev.clicked.push('fs-exit');document.exitFullscreen().catch(()=>{});};
                document.getElementById('nv-exit').onclick=()=>{window.__ev.clicked.push('nv-exit');document.exitFullscreen().catch(()=>{});};
                addEventListener('message',e=>{if(e.data&&e.data.__oo)window.__ev.oo=e.data;});
                document.addEventListener('fullscreenchange',()=>{
                    const el=document.fullscreenElement||document.webkitFullscreenElement;
                    document.title='FS:'+(el?(el.id||el.tagName):'OFF')+':'+innerWidth+'x'+innerHeight+':'+Math.round(scrollY);
                });
                window.__report=()=>{
                    const r=document.getElementById('fs-scrub').getBoundingClientRect();
                    const ex=document.getElementById('fs-exit').getBoundingClientRect();
                    const e=window.__ev;
                    document.title='RPT:'+JSON.stringify({
                        m:e.move,d:e.down,u:e.up,ctx:e.ctx,dr:e.drag,
                        k:e.keys.map(q=>q.k+':'+q.c),
                        cl:e.clicked,
                        w:innerWidth,h:innerHeight,
                        sr:[Math.round(r.left+20),Math.round(r.top+r.height/2),Math.round(r.right-20)],
                        ex:[Math.round(ex.left+ex.width/2),Math.round(ex.top+ex.height/2)],
                        shO:!!(osr.getElementById&&osr.getElementById('__sx_vp_shadow_host_style__')),
                        shC:!!(csr.getElementById&&csr.getElementById('__sx_vp_shadow_host_style__')),
                        fs:!!document.fullscreenElement,
                        oo:e.oo,
                        sy:Math.round(scrollY)
                    });
                };
            </script></body></html>)HTML";

        LocalHttpServer mainSrv;
        if (!mainSrv.start("127.0.0.1", mainHtml)) {
            std::fprintf(stderr, "FS interaction: failed to start main server\n");
            return 1;
        }
        std::string mainUrl = "http://127.0.0.1:" + std::to_string(mainSrv.port) + "/";

        app.setReducedMotion(true);
        app.settingsStore().data().tabLayout = "compact";
        const CGFloat W = 1200.0, H = 800.0;
        Class winCls = NSClassFromString(@"SXInlineTestWindow") ?: NSWindow.class;
        NSWindow* browser = [[winCls alloc] initWithContentRect:NSMakeRect(80, 80, W, H)
            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView)
            backing:NSBackingStoreBuffered defer:NO];
        browser.titleVisibility = NSWindowTitleHidden;
        browser.titlebarAppearsTransparent = YES;
        browser.releasedWhenClosed = NO;
        Class metalViewCls = NSClassFromString(@"GlassMetalView");
        if (!metalViewCls) { [browser close]; std::fprintf(stderr, "FS interaction: GlassMetalView missing\n"); return 1; }
        NSView* metalView = [[metalViewCls alloc] initWithFrame:NSMakeRect(0, 0, W, H)];
        browser.contentView = metalView;
        [browser orderBack:nil];
        CAMetalLayer* metalLayer = [metalView valueForKey:@"metalLayer"];
        const CGFloat scale = browser.backingScaleFactor > 0 ? browser.backingScaleFactor : 2.0;
        lg::MetalRenderer renderer;
        if (!metalLayer || !renderer.init((__bridge void*)metalLayer, (float)scale)) {
            [browser close]; std::fprintf(stderr, "FS interaction: MetalRenderer init failed\n"); return 1;
        }
        renderer.resize((int)std::lround(W * scale), (int)std::lround(H * scale), (float)scale);
        app.setViewport(float(W), float(H));
        app.setNativeWindowHandleForTesting(static_cast<uintptr_t>(browser.windowNumber));
        app.navigateActiveTab(mainUrl);

        auto pump = [&](double sec) {
            double end = NSProcessInfo.processInfo.systemUptime + sec;
            do {
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.012, false);
                app.tick(0.016f);
                lg::DrawList dl;
                app.buildDrawList(dl, renderer);
                renderer.renderImmediate(dl, true);
                [CATransaction flush];
            } while (NSProcessInfo.processInfo.systemUptime < end);
        };
        auto curTitle = [&]() -> std::string {
            const auto& bar = app.toolbar();
            if (bar.selected >= 0 && bar.selected < (int)bar.tabs.size()) return bar.tabs[bar.selected].title;
            return {};
        };
        auto waitTitlePrefix = [&](const std::string& pfx, double timeoutSec) -> std::string {
            double end = NSProcessInfo.processInfo.systemUptime + timeoutSec;
            while (NSProcessInfo.processInfo.systemUptime < end) {
                pump(0.02);
                std::string t = curTitle();
                if (t.rfind(pfx, 0) == 0) return t;
            }
            return curTitle();
        };
        auto waitFsWindow = [&](bool wantOpen, double timeoutSec) -> NSWindow* {
            double end = NSProcessInfo.processInfo.systemUptime + timeoutSec;
            while (NSProcessInfo.processInfo.systemUptime < end) {
                pump(0.02);
                NSWindow* fw = findFullscreenVideoWindow();
                if (wantOpen && fw && app.hasActiveFullscreenVideoSession()) return fw;
                if (!wantOpen && !fw && !app.hasActiveFullscreenVideoSession()) return nil;
            }
            return findFullscreenVideoWindow();
        };
        auto getReport = [&]() -> Json {
            static int seq = 0;
            const std::string tag = "RPT" + std::to_string(++seq) + ":";
            app.executeActiveTabJs("document.title='" + tag + "'+JSON.stringify((()=>{const r=document.getElementById('fs-scrub').getBoundingClientRect();const ex=document.getElementById('fs-exit').getBoundingClientRect();const e=window.__ev;return {m:e.move,d:e.down,u:e.up,ctx:e.ctx,dr:e.drag,k:e.keys.map(q=>q.k+':'+q.c),cl:e.clicked,w:innerWidth,h:innerHeight,sr:[Math.round(r.left+20),Math.round(r.top+r.height/2),Math.round(r.right-20)],ex:[Math.round(ex.left+ex.width/2),Math.round(ex.top+ex.height/2)],shO:!!(osr.getElementById&&osr.getElementById('__sx_vp_shadow_host_style__')),shC:!!(csr.getElementById&&csr.getElementById('__sx_vp_shadow_host_style__')),fs:!!document.fullscreenElement,oo:e.oo,sy:Math.round(scrollY)};})())");
            std::string t = waitTitlePrefix(tag, 2.0);
            Json j;
            if (t.rfind(tag, 0) == 0) Json::parse(t.substr(tag.size()), j);
            return j;
        };
        auto cleanup = [&]() {
            app.closeWebTabs();
            double end = NSProcessInfo.processInfo.systemUptime + 0.3;
            while (NSProcessInfo.processInfo.systemUptime < end) {
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
            }
            app.setNativeWindowHandleForTesting(0);
            [browser close];
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        };
        auto fail = [&](const char* msg) -> int {
            std::fprintf(stderr, "FS interaction FAIL: %s (title=%s)\n", msg, curTitle().c_str());
            cleanup();
            return 1;
        };

        const bool okTitle = waitTitlePrefix("FSMATRIX", 8.0) == "FSMATRIX";
        if (!okTitle) return fail("Fixture page did not load");
        pump(0.5);

        const int windowedInsetBefore = app.activeWebSlotForTesting().tab
            ? app.activeWebSlotForTesting().tab->nativeTopContentInset() : -1;
        std::fprintf(stderr, "[FSTest] windowedInsetBefore=%d\n", windowedInsetBefore);

        auto winClick = [&](float x, float y) {
            lg::InputEvent mv{};
            mv.type = lg::InputEvent::MouseMove;
            mv.x = x; mv.y = y;
            app.onInput(mv);
            lg::InputEvent md{};
            md.type = lg::InputEvent::MouseDown;
            md.x = x; md.y = y; md.clickCount = 1;
            app.onInput(md);
            lg::InputEvent mu = md;
            mu.type = lg::InputEvent::MouseUp;
            app.onInput(mu);
        };
        auto winKey = [&](uint32_t kc, char ch) {
            lg::InputEvent kev{};
            kev.type = lg::InputEvent::KeyDown;
            kev.keyCode = kc;
            kev.ch = ch;
            kev.text = std::string(1, ch);
            app.onInput(kev);
        };
        auto waitFsReady = [&](double timeoutSec) -> NSWindow* {
            double end = NSProcessInfo.processInfo.systemUptime + timeoutSec;
            while (NSProcessInfo.processInfo.systemUptime < end) {
                pump(0.02);
                NSWindow* fw = findFullscreenVideoWindow();
                NSView* lv = findLiveWebView(fw);
                const bool nativeFs = fw && (fw.styleMask & NSWindowStyleMaskFullScreen) != 0;
                const bool sameSpaceReady = fw && fw.isVisible && fw.alphaValue >= 0.95 &&
                                            curTitle().rfind("FS:", 0) == 0 && lv && NSWidth(lv.bounds) > 400.0;
                if (fw && app.hasActiveFullscreenVideoSession() &&
                    (nativeFs || sameSpaceReady) &&
                    app.activeWebSlotForTesting().tab &&
                    app.activeWebSlotForTesting().tab->nativeTopContentInset() == 0) {
                    pump(0.2);
                    return fw;
                }
            }
            return nil;
        };

        // 1) Custom YouTube-like wrapper: exact mouse coords, shift-click, rclick, drag, wheel, cursor:none, OEM keys, click Exit
        lg::InputEvent fg{};
        fg.type = lg::InputEvent::FocusGained;
        app.onInput(fg);
        const CGFloat webTop = float(app.webBoundsForTesting().y > 0.f ? app.webBoundsForTesting().y : (windowedInsetBefore > 0 ? windowedInsetBefore : 52));
        app.executeActiveTabJs("document.getElementById('custom').onclick=()=>{document.title='CLICKED_CUSTOM';document.getElementById('custom').requestFullscreen().catch(e=>{document.title='FSERR:'+e.name+':'+e.message;});};");
        pump(0.08);
        winClick(160.f, float(webTop + 180.0));
        pump(0.25);
        std::fprintf(stderr, "[FSTest] after winClick webTop=%.1f title=%s session=%d fw=%p\n",
                     webTop, curTitle().c_str(), app.hasActiveFullscreenVideoSession() ? 1 : 0, findFullscreenVideoWindow());
        NSWindow* fw = waitFsReady(8.0);
        if (!fw) return fail("Custom wrapper did not open fullscreen window");
        NSView* lv = findLiveWebView(fw);
        if (!lv) return fail("SXFullscreenLiveWebView not found in fullscreen window");
        const int fsInset = app.activeWebSlotForTesting().tab->nativeTopContentInset();
        if (fsInset != 0) {
            std::fprintf(stderr, "[FSTest] fsInset=%d (expected 0)\n", fsInset);
            return fail("nativeTopContentInset was non-zero in fullscreen");
        }
        const CGFloat fwW = NSWidth(lv.bounds);
        const CGFloat fwH = NSHeight(lv.bounds);
        const CGPoint probes[] = { {120, 80}, {fwW * 0.5, fwH * 0.5}, {fwW * 0.5, fwH - 24}, {fwW * 0.5, fwH - 6} };
        for (const auto& pt : probes) {
            app.executeActiveTabJs("window.__ev.move=null");
            pump(0.05);
            [fw sendEvent:fsMouse(fw, lv, NSEventTypeMouseMoved, pt.x, pt.y)];
            pump(0.06);
            Json r = getReport();
            double mx = r.get("m").get("x").asDouble(-9999);
            double my = r.get("m").get("y").asDouble(-9999);
            if (std::abs(mx - pt.x) > 3.0 || std::abs(my - pt.y) > 3.0) {
                std::fprintf(stderr, "[FSTest] move mismatch exp=(%.1f,%.1f) got=(%.1f,%.1f)\n", pt.x, pt.y, mx, my);
                return fail("Fullscreen mouseMove coordinate mismatch");
            }
        }
        // Cursor none (CT_NONE) check
        [fw sendEvent:fsMouse(fw, lv, NSEventTypeMouseMoved, 40, 32)];
        pump(0.12);
        {
            NSCursor* cur = [lv valueForKey:@"_currentCursor"];
            if (!cur || cur == NSCursor.arrowCursor) {
                std::fprintf(stderr, "[FSTest] cursor:none did not apply hidden cursor (cur=%p)\n", cur);
                return fail("Fullscreen cursor:none did not hide cursor");
            }
        }
        // Moving from the hidden player surface onto a clickable control
        // should reveal the arrow without changing its shape.
        {
            Json r = getReport();
            const auto& exit = r.get("ex").aval;
            if (exit.size() != 2) return fail("Fullscreen exit button missing");
            [fw sendEvent:fsMouse(fw, lv, NSEventTypeMouseMoved, exit[0].asDouble(0), exit[1].asDouble(0))];
            pump(0.12);
            if ([lv valueForKey:@"_currentCursor"] != NSCursor.arrowCursor ||
                app.activeWebSlotForTesting().cursorShape != lg::CursorShape::Arrow)
                return fail("Fullscreen video controls changed the arrow cursor");
        }
        // Shift+click at center
        app.executeActiveTabJs("window.__ev.down=null");
        pump(0.04);
        [fw sendEvent:fsMouse(fw, lv, NSEventTypeLeftMouseDown, fwW * 0.5, fwH * 0.5, NSEventModifierFlagShift)];
        [fw sendEvent:fsMouse(fw, lv, NSEventTypeLeftMouseUp, fwW * 0.5, fwH * 0.5, NSEventModifierFlagShift)];
        pump(0.06);
        {
            Json r = getReport();
            double dx = r.get("d").get("x").asDouble(-9999), dy = r.get("d").get("y").asDouble(-9999);
            bool sh = r.get("d").get("s").asBool(false);
            if (std::abs(dx - fwW * 0.5) > 3.0 || std::abs(dy - fwH * 0.5) > 3.0 || !sh) {
                std::fprintf(stderr, "[FSTest] shift-click exp=(%.1f,%.1f,shift=1) got=(%.1f,%.1f,shift=%d)\n",
                             fwW * 0.5, fwH * 0.5, dx, dy, sh ? 1 : 0);
                return fail("Fullscreen shift-click mismatch");
            }
        }
        // Right click
        app.executeActiveTabJs("window.__ev.ctx=null");
        pump(0.04);
        const CGFloat rx = fwW * 0.5 + 80, ry = fwH * 0.5 - 40;
        [fw sendEvent:fsMouse(fw, lv, NSEventTypeRightMouseDown, rx, ry)];
        [fw sendEvent:fsMouse(fw, lv, NSEventTypeRightMouseUp, rx, ry)];
        pump(0.06);
        {
            Json r = getReport();
            double cx = r.get("ctx").get("x").asDouble(-9999), cy = r.get("ctx").get("y").asDouble(-9999);
            if (std::abs(cx - rx) > 3.0 || std::abs(cy - ry) > 3.0) {
                std::fprintf(stderr, "[FSTest] rclick exp=(%.1f,%.1f) got=(%.1f,%.1f)\n", rx, ry, cx, cy);
                return fail("Fullscreen right-click coordinate mismatch");
            }
        }
        // Drag scrub bar
        {
            Json sr = getReport();
            const auto& srArr = sr.get("sr").aval;
            double x1 = srArr.size() > 0 ? srArr[0].asDouble(0) : 0;
            double sy = srArr.size() > 1 ? srArr[1].asDouble(0) : 0;
            double x2 = srArr.size() > 2 ? srArr[2].asDouble(0) : 0;
            app.executeActiveTabJs("window.__ev.drag=0;window.__ev.down=null;window.__ev.up=null;");
            pump(0.04);
            [fw sendEvent:fsMouse(fw, lv, NSEventTypeLeftMouseDown, x1, sy)];
            for (int i = 1; i <= 5; ++i) {
                double xi = x1 + (x2 - x1) * (i / 5.0);
                [fw sendEvent:fsMouse(fw, lv, NSEventTypeLeftMouseDragged, xi, sy)];
            }
            [fw sendEvent:fsMouse(fw, lv, NSEventTypeLeftMouseUp, x2, sy)];
            pump(0.08);
            Json r = getReport();
            if (std::abs(r.get("d").get("y").asDouble(-9999) - sy) > 3.0 ||
                std::abs(r.get("u").get("x").asDouble(-9999) - x2) > 4.0 ||
                r.get("dr").asInt(0) < 1) {
                return fail("Fullscreen drag scrub bar failed");
            }
        }
        // Wheel scroll dispatch in fullscreen
        {
            CGEventRef cgWheel = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitPixel, 2, -24, 0);
            if (cgWheel) {
                NSEvent* wheelEv = [NSEvent eventWithCGEvent:cgWheel];
                CFRelease(cgWheel);
                if (wheelEv) [lv scrollWheel:wheelEv];
                pump(0.04);
            }
        }
        // OEM keys: . , - = Space
        app.executeActiveTabJs("window.__ev.keys=[]");
        pump(0.04);
        const struct { uint16_t kc; NSString* ch; const char* expect; } keyCases[] = {
            {47, @".", ".:190"}, {43, @",", ",:188"}, {27, @"-", "-:189"},
            {24, @"=", "=:187"}, {49, @" ", " :32"},
        };
        for (const auto& k : keyCases) {
            [fw sendEvent:fsKey(fw, NSEventTypeKeyDown, k.kc, k.ch, k.ch)];
            [fw sendEvent:fsKey(fw, NSEventTypeKeyUp, k.kc, k.ch, k.ch)];
        }
        pump(0.08);
        {
            Json r = getReport();
            std::string all;
            const auto& arr = r.get("k").aval;
            for (size_t i = 0; i < arr.size(); ++i) all += arr[i].asString() + " ";
            for (const auto& k : keyCases) {
                if (all.find(k.expect) == std::string::npos) {
                    std::fprintf(stderr, "[FSTest] missing key %s in [%s]\n", k.expect, all.c_str());
                    return fail("Fullscreen OEM key mapping mismatch");
                }
            }
        }
        // Click #fs-exit button at bottom right
        {
            Json r0 = getReport();
            const auto& exArr = r0.get("ex").aval;
            double ex = exArr.size() > 0 ? exArr[0].asDouble(0) : 0;
            double ey = exArr.size() > 1 ? exArr[1].asDouble(0) : 0;
            [fw sendEvent:fsMouse(fw, lv, NSEventTypeLeftMouseDown, ex, ey)];
            [fw sendEvent:fsMouse(fw, lv, NSEventTypeLeftMouseUp, ex, ey)];
            waitFsWindow(false, 6.0);
            pump(0.3);
            Json r = getReport();
            bool clickedExit = false;
            const auto& clArr = r.get("cl").aval;
            for (size_t i = 0; i < clArr.size(); ++i)
                if (clArr[i].asString() == "fs-exit") clickedExit = true;
            if (!clickedExit || r.get("fs").asBool(true)) {
                std::fprintf(stderr, "[FSTest] clickedExit=%d fs=%d\n", clickedExit ? 1 : 0, r.get("fs").asBool(true) ? 1 : 0);
                return fail("Bottom-right exit button click did not exit fullscreen");
            }
        }
        const int windowedInsetAfter = app.activeWebSlotForTesting().tab->nativeTopContentInset();
        if (windowedInsetAfter != windowedInsetBefore) {
            std::fprintf(stderr, "[FSTest] inset before=%d after=%d\n", windowedInsetBefore, windowedInsetAfter);
            return fail("nativeTopContentInset not restored after fullscreen exit");
        }
        // Post-exit windowed click accuracy check on #win-probe (top-left 40..160, 40..76)
        {
            app.executeActiveTabJs("window.__ev.down=null;");
            pump(0.06);
            winClick(100.f, float(webTop + 58.0));
            pump(0.08);
            Json r = getReport();
            double wx = r.get("d").get("x").asDouble(-9999);
            double wy = r.get("d").get("y").asDouble(-9999);
            if (std::abs(wx - 100.0) > 3.0 || std::abs(wy - 58.0) > 3.0) {
                std::fprintf(stderr, "[FSTest] post-exit windowed click exp=(100,58) got=(%.1f,%.1f)\n", wx, wy);
                return fail("Post-exit windowed click coordinate mismatch");
            }
        }
        std::fprintf(stderr, "[FSTest PASS] custom wrapper mouse/cursor/shift/rclick/drag/wheel/keys/exit/post-exit (fw=%.0fx%.0f, inset=%d->0->%d)\n",
                     fwW, fwH, windowedInsetBefore, windowedInsetAfter);

        // 2) Verify in-window fullscreen cancels address-bar editing, passes keys/clicks, and exits cleanly
        {
            app.toolbar().focusAddress();
            app.setWebFullscreen(true);
            pump(0.15);
            if (app.toolbar().editing()) return fail("Address bar stayed editing after entering in-window fullscreen");
            app.executeActiveTabJs("window.__ev.down=null;window.__ev.keys=[];");
            pump(0.05);
            winKey(32, ' ');
            winClick(100.f, 58.f);
            pump(0.1);
            Json r = getReport();
            double ix = r.get("d").get("x").asDouble(-9999);
            double iy = r.get("d").get("y").asDouble(-9999);
            if (std::abs(ix - 100.0) > 4.0 || std::abs(iy - 58.0) > 4.0) {
                std::fprintf(stderr, "[FSTest] in-window fs click exp=(100,58) got=(%.1f,%.1f)\n", ix, iy);
                return fail("In-window fullscreen click coordinate mismatch");
            }
            app.onWindowFullscreenChanged(false);
            app.setWebFullscreen(false);
            pump(0.2);
            if (app.activeWebSlotForTesting().tab->nativeTopContentInset() != windowedInsetBefore) {
                return fail("nativeTopContentInset not restored after in-window fullscreen exit");
            }
            std::fprintf(stderr, "[FSTest PASS] in-window fullscreen blur/click/exit\n");
        }

        // 3) Plain <video controls> Liquid Glass HUD: enter and click HUD .btn-fs via NSEvent to exit
        // Note: .sx-vp-host uses a closed ShadowRoot by design, so verify the host class and click .btn-fs
        // inside .tl-pill (left:16, top:16, padding-left:11, height:44 -> first 32px icon button center ~(43, 38)).
        app.executeActiveTabJs("window.__fsKeyHooked=1;addEventListener('keydown',e=>{if(e.key==='f'&&window.__nextFs){const fn=window.__nextFs;window.__nextFs=null;fn().catch(err=>document.title='FSERR:'+err.message);}},true);");
        pump(0.05);
        {
            app.executeActiveTabJs("window.__nextFs=()=>document.getElementById('ctrl').requestFullscreen();");
            pump(0.05);
            winKey(3, 'f');
            NSWindow* fwCtrl = waitFsReady(8.0);
            if (!fwCtrl) return fail("Controls video HUD failed to enter fullscreen");
            NSView* lvCtrl = findLiveWebView(fwCtrl);
            if (!lvCtrl) return fail("Controls video HUD live view missing");
            app.executeActiveTabJs("(()=>{const f=document.fullscreenElement;document.title=(f&&f.classList&&f.classList.contains('sx-vp-host'))?'HUD:HOST':'HUD:NOHOST';})()");
            std::string hudTitle = waitTitlePrefix("HUD:", 2.0);
            if (hudTitle != "HUD:HOST") {
                std::fprintf(stderr, "[FSTest] HUD host missing (%s)\n", hudTitle.c_str());
                [fwCtrl sendEvent:fsKey(fwCtrl, NSEventTypeKeyDown, 53, @"\x1b", @"\x1b")];
                waitFsWindow(false, 6.0);
                return fail("Controls video did not wrap in .sx-vp-host");
            }
            const CGFloat hx = 43.0, hy = 38.0;
            [fwCtrl sendEvent:fsMouse(fwCtrl, lvCtrl, NSEventTypeMouseMoved, hx, hy)];
            pump(0.08);
            [fwCtrl sendEvent:fsMouse(fwCtrl, lvCtrl, NSEventTypeLeftMouseDown, hx, hy)];
            [fwCtrl sendEvent:fsMouse(fwCtrl, lvCtrl, NSEventTypeLeftMouseUp, hx, hy)];
            if (waitFsWindow(false, 6.0) != nil) return fail("HUD .btn-fs click failed to exit fullscreen");
            std::fprintf(stderr, "[FSTest PASS] controls video Liquid Glass HUD exit click (%.0f,%.0f)\n", hx, hy);
            pump(0.25);
        }

        // 4) Bare video, shadow open/closed, non-video, docElement
        const char* jsEnters[] = {
            "document.getElementById('bare').requestFullscreen()",
            "window.__ov.requestFullscreen()",
            "window.__cv2.requestFullscreen()",
            "document.getElementById('nonvideo').requestFullscreen()",
            "document.documentElement.requestFullscreen()",
        };
        for (const char* expr : jsEnters) {
            app.executeActiveTabJs(std::string("window.__nextFs=()=>") + expr + ";");
            pump(0.05);
            winKey(3, 'f');
            NSWindow* w2 = waitFsReady(8.0);
            if (!w2) {
                std::fprintf(stderr, "[FSTest] enter failed for: %s\n", expr);
                return fail("Player/element failed to enter fullscreen");
            }
            pump(0.25);
            [w2 sendEvent:fsKey(w2, NSEventTypeKeyDown, 53, @"\x1b", @"\x1b")];
            if (waitFsWindow(false, 8.0) != nil) {
                std::fprintf(stderr, "[FSTest] exit failed for: %s\n", expr);
                return fail("Escape failed to exit fullscreen");
            }
            pump(0.2);
        }
        {
            Json r = getReport();
            if (!r.get("shO").asBool(false) || !r.get("shC").asBool(false)) {
                std::fprintf(stderr, "[FSTest] shadow styles open=%d closed=%d\n",
                             r.get("shO").asBool(false) ? 1 : 0, r.get("shC").asBool(false) ? 1 : 0);
                return fail("Shadow DOM host fullscreen styles missing");
            }
        }
        std::fprintf(stderr, "[FSTest PASS] bare/shadow-open/shadow-closed/nonvideo/documentElement\n");

        // 5) Scrolled feed player preserves scrollY
        app.executeActiveTabJs("document.getElementById('feed').scrollIntoView({behavior:'instant',block:'center'})");
        pump(0.2);
        const int preY = getReport().get("sy").asInt(0);
        app.executeActiveTabJs("window.__nextFs=()=>document.getElementById('feed').requestFullscreen();");
        pump(0.05);
        winKey(3, 'f');
        NSWindow* fwFeed = waitFsReady(8.0);
        if (!fwFeed) return fail("Feed video failed to enter fullscreen");
        pump(0.25);
        [fwFeed sendEvent:fsKey(fwFeed, NSEventTypeKeyDown, 53, @"\x1b", @"\x1b")];
        if (waitFsWindow(false, 8.0) != nil) return fail("Feed video failed to exit");
        pump(0.35);
        const int postY = getReport().get("sy").asInt(0);
        if (std::abs(postY - preY) > 15) {
            std::fprintf(stderr, "[FSTest] scroll drift pre=%d post=%d\n", preY, postY);
            return fail("Scrolled feed video lost scroll position");
        }
        std::fprintf(stderr, "[FSTest PASS] feed scroll preserved (%d -> %d)\n", preY, postY);

        // 6) Rejected request leaves no active session
        app.executeActiveTabJs("document.createElement('div').requestFullscreen().catch(()=>{})");
        pump(0.25);
        if (app.hasActiveFullscreenVideoSession() || findFullscreenVideoWindow() != nil)
            return fail("Rejected fullscreen request left active session");
        std::fprintf(stderr, "[FSTest PASS] rejected request clean\n");

        // 7) Rapid Escape during enter + rapid exit & re-enter
        app.executeActiveTabJs("window.__nextFs=()=>document.getElementById('custom').requestFullscreen();");
        pump(0.04);
        winKey(3, 'f');
        pump(0.12);
        if (NSWindow* fwEarly = findFullscreenVideoWindow()) {
            [fwEarly sendEvent:fsKey(fwEarly, NSEventTypeKeyDown, 53, @"\x1b", @"\x1b")];
        } else {
            lg::InputEvent esc{}; esc.type = lg::InputEvent::KeyDown; esc.keyCode = lg::KeyCode::Escape;
            app.onInput(esc);
        }
        if (waitFsWindow(false, 8.0) != nil) return fail("Rapid Escape during enter left active session");
        pump(0.15);
        // Immediate re-enter after exit
        app.executeActiveTabJs("window.__nextFs=()=>document.getElementById('custom').requestFullscreen();");
        pump(0.04);
        winKey(3, 'f');
        NSWindow* fwRe = waitFsReady(8.0);
        if (!fwRe) return fail("Rapid re-enter after exit failed");
        [fwRe sendEvent:fsKey(fwRe, NSEventTypeKeyDown, 53, @"\x1b", @"\x1b")];
        if (waitFsWindow(false, 8.0) != nil) return fail("Rapid re-enter exit failed");
        pump(0.2);
        std::fprintf(stderr, "[FSTest PASS] rapid Escape during enter + rapid exit/re-enter clean\n");

        // 8) Page zoom 125%: verify NSEvent exit click accuracy & post-exit windowed geometry/zoom reset
        app.applyZoomToActiveTab(125);
        pump(0.2);
        app.executeActiveTabJs("window.__nextFs=()=>document.getElementById('custom').requestFullscreen();");
        pump(0.05);
        winKey(3, 'f');
        NSWindow* fwZoom = waitFsReady(8.0);
        if (!fwZoom) return fail("Zoom 125% failed to enter fullscreen");
        NSView* lvZoom = findLiveWebView(fwZoom);
        {
            Json r0 = getReport();
            const double zoom = 1.25;
            const auto& exArr = r0.get("ex").aval;
            double ex = (exArr.size() > 0 ? exArr[0].asDouble(0) : 0) * zoom;
            double ey = (exArr.size() > 1 ? exArr[1].asDouble(0) : 0) * zoom;
            app.executeActiveTabJs("window.__ev.clicked=[];");
            pump(0.04);
            [fwZoom sendEvent:fsMouse(fwZoom, lvZoom, NSEventTypeLeftMouseDown, ex, ey)];
            [fwZoom sendEvent:fsMouse(fwZoom, lvZoom, NSEventTypeLeftMouseUp, ex, ey)];
            if (waitFsWindow(false, 8.0) != nil) return fail("Zoom 125% exit click failed");
        }
        if (app.activeWebSlotForTesting().tab->nativeTopContentInset() != windowedInsetBefore) {
            return fail("nativeTopContentInset not restored after zoom 125% fullscreen exit");
        }
        {
            double zoomExitDeadline = NSProcessInfo.processInfo.systemUptime + 1.5;
            bool shrunkOk = false;
            while (NSProcessInfo.processInfo.systemUptime < zoomExitDeadline) {
                Json rz = getReport();
                if (std::abs(rz.get("w").asInt(0) - 960) <= 4 && std::abs(rz.get("h").asInt(0) - 598) <= 4) {
                    shrunkOk = true;
                    break;
                }
                pump(0.05);
            }
            if (!shrunkOk) return fail("Windowed DOM size did not restore to 960x598 at 125% zoom after exit");
        }
        app.applyZoomToActiveTab(100);
        {
            double resetDeadline = NSProcessInfo.processInfo.systemUptime + 1.5;
            bool resetOk = false;
            while (NSProcessInfo.processInfo.systemUptime < resetDeadline) {
                Json rz = getReport();
                if (std::abs(rz.get("w").asInt(0) - 1200) <= 4 && std::abs(rz.get("h").asInt(0) - 748) <= 4) {
                    resetOk = true;
                    break;
                }
                pump(0.05);
            }
            if (!resetOk) {
                Json rz = getReport();
                std::fprintf(stderr, "[FSTest] zoom reset dom=%dx%d (expected 1200x748)\n",
                             rz.get("w").asInt(-1), rz.get("h").asInt(-1));
                return fail("DOM size did not return to 1200x748 after zoom reset");
            }
        }
        std::fprintf(stderr, "[FSTest PASS] page zoom 125%% fullscreen click/exit\n");

        // 9) Cross-origin OOPIF iframe fullscreen + click + key focus
        app.executeActiveTabJs("document.getElementById('oopif').scrollIntoView({behavior:'instant',block:'center'});");
        pump(0.35);
        {
            double ooDeadline = NSProcessInfo.processInfo.systemUptime + 2.0;
            bool ooLoaded = false;
            while (NSProcessInfo.processInfo.systemUptime < ooDeadline) {
                Json rPre = getReport();
                if (rPre.get("oo").get("loaded").asBool(false)) { ooLoaded = true; break; }
                pump(0.1);
            }
            if (!ooLoaded) {
                app.executeActiveTabJs("window.__report()");
                std::string t = waitTitlePrefix("RPT:", 1.0);
                std::fprintf(stderr, "[FSTest] OOPIF never loaded: %s\n", t.c_str());
                return fail("Cross-origin OOPIF did not load");
            }
        }
        app.executeActiveTabJs("(() => { const r = document.getElementById('oopif').getBoundingClientRect(); document.title = 'IFR:' + Math.round(r.left + r.width/2) + ':' + Math.round(r.top + r.height/2); })()");
        std::string ifrTitle = waitTitlePrefix("IFR:", 2.0);
        if (ifrTitle.rfind("IFR:", 0) != 0) return fail("OOPIF rect probe failed");
        int ix = 0, iy = 0;
        if (std::sscanf(ifrTitle.c_str(), "IFR:%d:%d", &ix, &iy) != 2) return fail("OOPIF rect parse failed");
        winClick(float(ix), float(webTop + iy));
        NSWindow* fwOo = waitFsReady(8.0);
        if (!fwOo) {
            app.executeActiveTabJs("window.__report()");
            std::string t = waitTitlePrefix("RPT:", 2.0);
            std::fprintf(stderr, "[FSTest] OOPIF enter failed after click(%d,%.0f): %s\n", ix, webTop + iy, t.c_str());
            return fail("Cross-origin OOPIF did not enter fullscreen");
        }
        NSView* lvOo = findLiveWebView(fwOo);
        const CGFloat ow = NSWidth(lvOo.bounds);
        const CGFloat oh = NSHeight(lvOo.bounds);
        [fwOo sendEvent:fsKey(fwOo, NSEventTypeKeyDown, 47, @".", @".")];
        [fwOo sendEvent:fsKey(fwOo, NSEventTypeKeyUp, 47, @".", @".")];
        pump(0.1);
        const CGFloat hx = ow - 76, hy = oh - 36;
        [fwOo sendEvent:fsMouse(fwOo, lvOo, NSEventTypeLeftMouseDown, hx, hy)];
        [fwOo sendEvent:fsMouse(fwOo, lvOo, NSEventTypeLeftMouseUp, hx, hy)];
        pump(0.15);
        Json r = getReport();
        const auto& oo = r.get("oo");
        bool ooHit = oo.get("hit").asBool(false);
        bool ooKey = false;
        for (const auto& k : oo.get("keys").aval) {
            if (k.get("k").asString() == "." && k.get("c").asInt(0) == 190) ooKey = true;
        }
        double odx = oo.get("down").get("x").asDouble(-9999);
        double ody = oo.get("down").get("y").asDouble(-9999);
        [fwOo sendEvent:fsKey(fwOo, NSEventTypeKeyDown, 53, @"\x1b", @"\x1b")];
        if (waitFsWindow(false, 8.0) != nil) return fail("OOPIF failed to exit fullscreen");
        if (!ooHit || !ooKey || std::abs(odx - hx) > 4.0 || std::abs(ody - hy) > 4.0) {
            std::fprintf(stderr, "[FSTest] OOPIF hit=%d key=%d exp=(%.0f,%.0f) got=(%.1f,%.1f)\n",
                         ooHit ? 1 : 0, ooKey ? 1 : 0, hx, hy, odx, ody);
            return fail("OOPIF fullscreen click/key verification failed");
        }
        std::fprintf(stderr, "[FSTest PASS] cross-origin OOPIF click/key/exit\n");

        std::fprintf(stderr, "Fullscreen interaction checks completed\n");
        cleanup();
        return 0;
    }
}

namespace {
struct DragCaptureState {
    bool called = false;
    bool validEvent = false;
    bool hostCancelled = false;
    NSInteger eventType = -1;
    std::string url;
    NSArray<NSPasteboardItem*>* capturedItems = nil;
    IMP origIMP = nullptr;
};

static DragCaptureState& dragCaptureState() {
    static DragCaptureState s;
    return s;
}

static bool isValidTestDragEvent(NSEvent* event) {
    if (!event) return false;
    switch (event.type) {
        case NSEventTypeLeftMouseDown:
        case NSEventTypeRightMouseDown:
        case NSEventTypeOtherMouseDown:
        case NSEventTypeLeftMouseDragged:
        case NSEventTypeRightMouseDragged:
        case NSEventTypeOtherMouseDragged:
            return true;
        default:
            return false;
    }
}

static id testWebContentsBeginDrag(NSView* self, SEL _cmd,
                                   NSArray<NSDraggingItem*>* items,
                                   NSEvent* event,
                                   id<NSDraggingSource> source) {
    (void)_cmd; (void)source;
    auto& st = dragCaptureState();
    st.called = true;
    st.eventType = event ? static_cast<NSInteger>(event.type) : -1;
    st.validEvent = isValidTestDragEvent(event);
    NSMutableArray<NSPasteboardItem*>* pbItems = [NSMutableArray array];
    NSPasteboard* probe = [NSPasteboard pasteboardWithUniqueName];
    for (NSDraggingItem* item in items) {
        id writer = item.item;
        if ([writer conformsToProtocol:@protocol(NSPasteboardWriting)]) {
            [probe clearContents];
            if ([probe writeObjects:@[writer]]) {
                NSURL* u = [NSURL URLFromPasteboard:probe];
                if (u.absoluteString.UTF8String && st.url.empty()) {
                    st.url = u.absoluteString.UTF8String;
                }
                if (st.url.empty()) {
                    NSString* s = [probe stringForType:NSPasteboardTypeURL];
                    if (s.UTF8String) st.url = s.UTF8String;
                }
                for (NSPasteboardItem* pi in probe.pasteboardItems) {
                    NSPasteboardItem* copy = [NSPasteboardItem new];
                    for (NSPasteboardType t in pi.types) {
                        NSData* d = [pi dataForType:t];
                        if (d) [copy setData:d forType:t];
                    }
                    [pbItems addObject:copy];
                }
            }
        }
    }
    [probe releaseGlobally];
    st.capturedItems = pbItems;
    // Simulate a non-nil session returning to the caller without blocking on
    // AppKit's modal drag tracking loop.
    NSView* root = self.window.contentView;
    SEL cancelSel = NSSelectorFromString(@"cancelNativeDragTracking");
    if (root && [root respondsToSelector:cancelSel]) {
        ((void (*)(id, SEL))objc_msgSend)(root, cancelSel);
        st.hostCancelled = true;
    }
    return nil;
}
} // namespace

@interface SafariumTestDragHostView : NSView <NSDraggingDestination>
@property(nonatomic, assign) safarium::SafariumApp* app;
@property(nonatomic, assign) NSInteger trackedButton;
@property(nonatomic, strong) NSEvent* lastPointerEvent;
@property(nonatomic, assign) BOOL cancelCalled;
@property(nonatomic, assign) NSInteger lastDragSequence;
@end

@implementation SafariumTestDragHostView
- (BOOL)isFlipped { return YES; }

- (void)cancelNativeDragTracking {
    self.trackedButton = 0;
    self.cancelCalled = YES;
    if (self.app) self.app->onInput(lg::InputEvent::signal(lg::InputEvent::Cancel));
}

- (lg::DragEvent)makeDragEvent:(id<NSDraggingInfo>)sender {
    NSPoint local = [self convertPoint:sender.draggingLocation fromView:nil];
    lg::DragEvent ev{};
    ev.x = static_cast<float>(local.x);
    ev.y = static_cast<float>(local.y);
    NSDragOperation mask = sender.draggingSourceOperationMask;
    if (mask == NSDragOperationEvery) {
        ev.allowedOps = lg::DragOperation::Every;
    } else {
        if (mask & NSDragOperationCopy) ev.allowedOps |= lg::DragOperation::Copy;
        if (mask & NSDragOperationLink) ev.allowedOps |= lg::DragOperation::Link;
        if (mask & NSDragOperationGeneric) ev.allowedOps |= lg::DragOperation::Generic;
        if (mask & NSDragOperationPrivate) ev.allowedOps |= lg::DragOperation::Private;
        if (mask & NSDragOperationMove) ev.allowedOps |= lg::DragOperation::Move;
        if (mask & NSDragOperationDelete) ev.allowedOps |= lg::DragOperation::Delete;
    }
    return ev;
}

- (lg::DragData)makeDragData:(NSPasteboard*)pb {
    lg::DragData data;
    if (!pb) return data;
    NSArray<NSURL*>* urls = [pb readObjectsForClasses:@[NSURL.class] options:nil];
    for (NSURL* u in urls) {
        if (u.absoluteString.length > 0 && u.absoluteString.UTF8String) {
            data.url = u.absoluteString.UTF8String;
            data.isLink = true;
            break;
        }
    }
    if (!data.isLink) {
        NSString* urlStr = [pb stringForType:NSPasteboardTypeURL];
        if (urlStr.length > 0 && urlStr.UTF8String) {
            data.url = urlStr.UTF8String;
            data.isLink = true;
        }
    }
    NSString* html = [pb stringForType:NSPasteboardTypeHTML];
    if (html.length > 0 && html.UTF8String) {
        data.html = html.UTF8String;
        data.isFragment = true;
    }
    NSString* text = [pb stringForType:NSPasteboardTypeString];
    if (text.length > 0 && text.UTF8String) {
        data.text = text.UTF8String;
        data.isFragment = true;
    }
    return data;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    if (!self.app) return NSDragOperationNone;
    uint32_t op = self.app->onDragEntered([self makeDragEvent:sender], [self makeDragData:sender.draggingPasteboard]);
    NSDragOperation out = NSDragOperationNone;
    if (op & lg::DragOperation::Copy) out |= NSDragOperationCopy;
    if (op & lg::DragOperation::Link) out |= NSDragOperationLink;
    if (op & lg::DragOperation::Move) out |= NSDragOperationMove;
    return out;
}

- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender {
    if (!self.app) return NSDragOperationNone;
    uint32_t op = self.app->onDragUpdated([self makeDragEvent:sender], [self makeDragData:sender.draggingPasteboard]);
    NSDragOperation out = NSDragOperationNone;
    if (op & lg::DragOperation::Copy) out |= NSDragOperationCopy;
    if (op & lg::DragOperation::Link) out |= NSDragOperationLink;
    if (op & lg::DragOperation::Move) out |= NSDragOperationMove;
    return out;
}

- (void)draggingExited:(id<NSDraggingInfo>)sender {
    (void)sender;
    if (self.app) self.app->onDragExited();
}

- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)sender {
    (void)sender;
    return self.app != nullptr;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    if (!self.app) return NO;
    return self.app->onDragPerformed([self makeDragEvent:sender], [self makeDragData:sender.draggingPasteboard]) ? YES : NO;
}
@end

int exerciseMacToolbarDrag(safarium::SafariumApp& app, lg::Renderer& renderer, const std::string& dirStr) {
    @autoreleasepool {
        using namespace safarium;
        using namespace lg;
        auto fail = [](const char* msg) {
            std::cerr << "[ToolbarDrag FAIL] " << msg << '\n';
            return 1;
        };
        const uintptr_t winNum = app.nativeWindowHandleForTesting();
        NSWindow* win = winNum ? [NSApp windowWithWindowNumber:static_cast<NSInteger>(winNum)] : nil;
        if (!win) return fail("Missing test NSWindow");

        // Install a flipped NSDraggingDestination host view mirroring GlassMetalView
        // before creating any native web tab views.
        SafariumTestDragHostView* host = [[SafariumTestDragHostView alloc]
            initWithFrame:NSMakeRect(0, 0, 1200, 800)];
        host.app = &app;
        [host registerForDraggedTypes:@[NSPasteboardTypeFileURL, NSPasteboardTypeURL, NSPasteboardTypeHTML,
                                        NSPasteboardTypeString, NSPasteboardTypePNG, NSPasteboardTypeTIFF]];
        win.contentView = host;

        auto draw = [&] {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, .005, false);
            app.tick(.01f);
            DrawList frame;
            app.buildDrawList(frame, renderer);
            return frame;
        };
        auto pump = [&](double seconds) {
            double end = NSProcessInfo.processInfo.systemUptime + seconds;
            while (NSProcessInfo.processInfo.systemUptime < end) draw();
        };
        auto title = [&] {
            auto& b = app.toolbar();
            return (b.selected >= 0 && b.selected < int(b.tabs.size())) ? b.tabs[b.selected].title : std::string{};
        };
        auto waitTitle = [&](const std::string& expected, double timeout = 6.0) {
            double end = NSProcessInfo.processInfo.systemUptime + timeout;
            while (NSProcessInfo.processInfo.systemUptime < end) {
                draw();
                if (!app.isActiveWebLoading() && title() == expected) return true;
            }
            std::cerr << "[ToolbarDrag] expected title='" << expected << "' saw='" << title() << "'\n";
            return false;
        };
        NSInteger nextSeq = 10;
        auto findDragTarget = [&](NSPoint contentPt, NSPasteboard* pb, NSDragOperation& outOp,
                                  BOOL perform, NSView** outView = nullptr) -> BOOL {
            SEL sel = NSSelectorFromString(@"_findDragTargetFrom:");
            auto* info = [SafariumTestTextDrag new];
            info.draggingSequenceNumber = nextSeq++;
            info.draggingDestinationWindow = win;
            info.draggingPasteboard = pb;
            info.numberOfValidItemsForDrop = 1;
            NSPoint winPt = [host convertPoint:contentPt toView:nil];
            info.draggingLocation = winPt;
            id target = ((id (*)(id, SEL, id))objc_msgSend)(win, sel, info);
            if (outView) *outView = [target isKindOfClass:NSView.class] ? (NSView*)target : nil;
            if (!target || ![target respondsToSelector:@selector(draggingEntered:)]) {
                outOp = NSDragOperationNone;
                return NO;
            }
            id<NSDraggingInfo> di = (id<NSDraggingInfo>)info;
            outOp = [(id<NSDraggingDestination>)target draggingEntered:di];
            if (![NSStringFromClass([target class]) isEqualToString:@"SXNativeChromeDropView"] &&
                target != host) {
                if (std::getenv("SAFARIUM_DRAG_DEBUG")) {
                    NSView* tv = (NSView*)target;
                    NSPoint local = [tv convertPoint:winPt fromView:nil];
                    NSLog(@"[ToolbarDrag] native %@ frame=%@ winPt=(%.1f,%.1f) local=(%.1f,%.1f) flipped=%d enterOp=0x%lx",
                          NSStringFromClass(tv.class), NSStringFromRect(tv.frame),
                          winPt.x, winPt.y, local.x, local.y, tv.isFlipped ? 1 : 0, (unsigned long)outOp);
                    NSLog(@"[ToolbarDrag] ancestor super=%@ frame=%@ super2=%@ frame2=%@ root=%@ flipped=%d",
                          NSStringFromClass(tv.superview.class), NSStringFromRect(tv.superview.frame),
                          NSStringFromClass(tv.superview.superview.class), NSStringFromRect(tv.superview.superview.frame),
                          NSStringFromClass(host.class), host.isFlipped ? 1 : 0);
                }
                // Allow Chromium native drops to complete async renderer hit testing
                // before prepare/perform (same protocol as dropTextInMacWebView).
                for (int i = 0; i < 40; ++i) {
                    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .01, false);
                    outOp = [(id<NSDraggingDestination>)target draggingUpdated:di];
                    if (outOp != NSDragOperationNone) break;
                }
            }
            if (outOp == NSDragOperationNone) {
                [(id<NSDraggingDestination>)target draggingExited:di];
                return NO;
            }
            if (!perform) {
                [(id<NSDraggingDestination>)target draggingExited:di];
                return YES;
            }
            if ([target respondsToSelector:@selector(prepareForDragOperation:)] &&
                ![(id<NSDraggingDestination>)target prepareForDragOperation:di]) {
                [(id<NSDraggingDestination>)target draggingExited:di];
                return NO;
            }
            return [(id<NSDraggingDestination>)target performDragOperation:di];
        };

        // Write drag fixture HTML with a link, selectable text, and textarea.
        const std::string pagePath = dirStr + "/toolbar-drag.html";
        {
            std::ofstream f(pagePath);
            f << R"HTML(<!doctype html>
<title>DragReady</title>
<body style="margin:0;padding:40px;font:20px/30px sans-serif">
  <a id="lnk" href="https://example.test/from-page"
     style="display:inline-block;width:240px;height:44px;line-height:44px;background:#eef;text-decoration:none">
    Drag link
  </a>
  <p id="sel" style="margin:24px 0 0 0;user-select:text">Hover text</p>
  <textarea id="ta" style="display:block;margin:24px 0 0 0;width:420px;height:90px"
            oninput="document.title='TA:'+this.value"></textarea>
  <script>
    document.getElementById('lnk').addEventListener('dragstart', () => {
      window.__dragStarted = (window.__dragStarted || 0) + 1;
    });
    window.__selectionCount = 0;
    document.addEventListener('selectionchange', () => {
      const s = String(getSelection() || '');
      if (s.length > 0) window.__selectionCount++;
    });
  </script>
</body>)HTML";
        }

        app.settingsStore().data().tabLayout = "compact";
        app.settingsStore().data().showFavoritesBar = false;
        app.setViewport(1200, 800);
        app.navigateActiveTab("file://" + pagePath);
        if (!waitTitle("DragReady")) return fail("Fixture page did not load");
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        pump(0.25);

        // 1) Verify real Chromium WebContentsViewCocoa link drag start & capture payload
        Class wcvCls = NSClassFromString(@"WebContentsViewCocoa");
        if (!wcvCls) return fail("WebContentsViewCocoa class missing");
        SEL beginSel = @selector(beginDraggingSessionWithItems:event:source:);
        ::Method beginM = class_getInstanceMethod(wcvCls, beginSel);
        if (!beginM) return fail("WebContentsViewCocoa missing beginDraggingSessionWithItems:event:source:");
        ::Method nsViewBeginM = class_getInstanceMethod([NSView class], beginSel);
        if (nsViewBeginM && method_getImplementation(beginM) == method_getImplementation(nsViewBeginM)) {
            return fail("Production WebContentsViewCocoa drag hook was not installed (still points to NSView IMP)");
        }
        auto& st = dragCaptureState();
        st = {};
        st.origIMP = method_setImplementation(beginM, reinterpret_cast<IMP>(testWebContentsBeginDrag));
        auto restoreHook = [&] {
            if (st.origIMP) {
                method_setImplementation(beginM, st.origIMP);
                st.origIMP = nullptr;
            }
        };

        const float webY = app.webBoundsForTesting().y;
        auto sendWinMouse = [&](InputEvent::Type t, float x, float y) {
            auto ev = InputEvent::signal(t);
            ev.x = x; ev.y = y; ev.clickCount = 1;
            host.lastPointerEvent = [NSEvent mouseEventWithType:(t == InputEvent::MouseDown ? NSEventTypeLeftMouseDown
                                                                : t == InputEvent::MouseUp ? NSEventTypeLeftMouseUp
                                                                : NSEventTypeLeftMouseDragged)
                                                      location:[host convertPoint:NSMakePoint(x, y) toView:nil]
                                                 modifierFlags:0
                                                     timestamp:NSProcessInfo.processInfo.systemUptime
                                                  windowNumber:win.windowNumber
                                                       context:nil
                                                   eventNumber:1
                                                    clickCount:1
                                                      pressure:t == InputEvent::MouseUp ? 0.0 : 1.0];
            if (t == InputEvent::MouseDown) host.trackedButton = 1;
            else if (t == InputEvent::MouseUp) host.trackedButton = 0;
            app.onInput(ev);
        };

        host.cancelCalled = NO;
        sendWinMouse(InputEvent::MouseDown, 120.f, webY + 60.f);
        for (int i = 1; i <= 12 && !st.called; ++i) {
            sendWinMouse(InputEvent::MouseMove, 120.f + float(i * 4), webY + 60.f + float(i * 4));
            draw();
        }
        double dragDeadline = NSProcessInfo.processInfo.systemUptime + 2.0;
        while (!st.called && NSProcessInfo.processInfo.systemUptime < dragDeadline) draw();
        restoreHook();

        if (!st.called) return fail("Chromium WebContentsViewCocoa did not call beginDraggingSessionWithItems");
        if (!st.validEvent) return fail("Chromium drag start event was invalid");
        if (!st.hostCancelled || host.trackedButton != 0)
            return fail("Drag start did not cancel stuck pointer tracking on host view");
        if (st.url != "https://example.test/from-page") {
            std::cerr << "[ToolbarDrag] captured URL='" << st.url << "'\n";
            return fail("Captured Chromium link drag URL mismatch");
        }
        std::fprintf(stderr, "[ToolbarDrag PASS] Chromium link drag started & captured (%s)\n", st.url.c_str());

        // Build pasteboard from Chromium's actual captured items.
        NSPasteboard* linkPB = [NSPasteboard pasteboardWithUniqueName];
        if (st.capturedItems.count > 0) {
            [linkPB writeObjects:st.capturedItems];
        } else {
            [linkPB setString:@"https://example.test/from-page" forType:NSPasteboardTypeURL];
            [linkPB setString:@"https://example.test/from-page" forType:NSPasteboardTypeString];
        }

        NSPasteboard* textPB = [NSPasteboard pasteboardWithUniqueName];
        [textPB setString:@"Dropped words" forType:NSPasteboardTypeString];

        auto& bar = app.toolbar();
        auto isChromeDrop = [](NSView* v) {
            return v && [NSStringFromClass([v class]) isEqualToString:@"SXNativeChromeDropView"];
        };

        // 11) Post-drag hover sanity: moving pointer with no button held must not select text.
        app.executeActiveTabJs("getSelection().removeAllRanges(); window.__selectionCount = 0;");
        pump(0.1);
        for (int i = 0; i < 6; ++i) {
            auto mv = InputEvent::signal(InputEvent::MouseMove);
            mv.x = 60.f + float(i * 15);
            mv.y = webY + 120.f;
            app.onInput(mv);
            draw();
        }
        app.executeActiveTabJs("document.title = 'SEL:' + window.__selectionCount");
        if (!waitTitle("SEL:0", 2.0)) return fail("Post-drag hover selected text due to stuck button state");
        std::fprintf(stderr, "[ToolbarDrag PASS] post-drag hover sanity\n");

        // Prepare second tab (inactive tab 0 = fixture, active tab 1 = empty).
        bar.newTab();
        pump(0.2);
        const auto tab0Center = bar.tabRect(0).center();
        const auto tab1Center = bar.tabRect(1).center();
        if (bar.selected != 1 || bar.tabs.size() != 2) return fail("Failed to prepare two tabs");

        NSView* hit = nil;
        NSDragOperation op = NSDragOperationNone;

        // Case 1: Compact toolbar inactive tab -> navigates tab 0 without stealing selection
        if (!findDragTarget(NSMakePoint(tab0Center.x, tab0Center.y), linkPB, op, YES, &hit) ||
            !isChromeDrop(hit) || bar.selected != 1 || bar.tabs[0].address != "https://example.test/from-page") {
            std::cerr << "[ToolbarDrag] case1 hit=" << (hit ? NSStringFromClass(hit.class).UTF8String : "nil")
                      << " op=" << op << " sel=" << bar.selected << " tab0=" << bar.tabs[0].address << '\n';
            return fail("Compact inactive tab drop failed");
        }
        std::fprintf(stderr, "[ToolbarDrag PASS] compact inactive tab drop\n");

        // Case 2: Compact toolbar active tab / address pill -> navigates active tab
        if (!findDragTarget(NSMakePoint(tab1Center.x, tab1Center.y), linkPB, op, YES, &hit) ||
            !isChromeDrop(hit) || bar.tabs[1].address != "https://example.test/from-page") {
            return fail("Compact active tab drop failed");
        }
        std::fprintf(stderr, "[ToolbarDrag PASS] compact active tab drop\n");

        // Case 3: Empty toolbar space (10, 26) -> opens new background tab
        const size_t beforeEmpty = bar.tabs.size();
        if (!findDragTarget(NSMakePoint(10, 26), linkPB, op, YES, &hit) ||
            !isChromeDrop(hit) || bar.tabs.size() != beforeEmpty + 1 || bar.selected != 1) {
            return fail("Empty toolbar space drop failed");
        }
        std::fprintf(stderr, "[ToolbarDrag PASS] empty toolbar space opens background tab\n");

        // Case 4: Plain selected text onto active address pill -> enters editing and inserts text
        app.selectTab(0);
        pump(0.15);
        const auto activePill = bar.tabRect(bar.selected).center();
        if (!findDragTarget(NSMakePoint(activePill.x, activePill.y), textPB, op, YES, &hit) ||
            !isChromeDrop(hit) || !bar.editing() || bar.addressEditorText() != "Dropped words") {
            return fail("Plain text drop onto active address pill failed");
        }
        bar.input(InputEvent::signal(InputEvent::Cancel));
        pump(0.1);
        std::fprintf(stderr, "[ToolbarDrag PASS] plain text drop onto address pill\n");

        // Case 5: Native web page textarea (y >= webR.y) -> AppKit selects WebContentsViewCocoa, NOT chrome drop view.
        // Run on a fresh tab whose WebContents never had beginDraggingSessionWithItems: stubbed to nil.
        bar.newTab();
        pump(0.15);
        app.navigateActiveTab("file://" + pagePath);
        if (!waitTitle("DragReady")) return fail("Failed to load fixture in fresh tab for textarea drop");
        pump(0.15);
        app.executeActiveTabJs("(() => { const r = document.getElementById('ta').getBoundingClientRect(); document.title = 'TAR:' + Math.round(r.left + r.width/2) + ':' + Math.round(r.top + r.height/2); })()");
        double taDeadline = NSProcessInfo.processInfo.systemUptime + 2.0;
        int taX = 150, taOffY = 185;
        while (NSProcessInfo.processInfo.systemUptime < taDeadline) {
            draw();
            if (title().rfind("TAR:", 0) == 0) {
                std::sscanf(title().c_str(), "TAR:%d:%d", &taX, &taOffY);
                break;
            }
        }
        const float taY = app.webBoundsForTesting().y + float(taOffY);
        if (!findDragTarget(NSMakePoint(taX, taY), textPB, op, YES, &hit) ||
            isChromeDrop(hit) || hit == host || !waitTitle("TA:Dropped words", 3.0)) {
            std::cerr << "[ToolbarDrag] case5 hit=" << (hit ? NSStringFromClass(hit.class).UTF8String : "nil")
                      << " op=" << op << " pt=(" << taX << "," << taY << ") title=" << title() << '\n';
            return fail("Native textarea drop did not route to Chromium WebContentsViewCocoa");
        }
        std::fprintf(stderr, "[ToolbarDrag PASS] native textarea drop routes to WebContentsViewCocoa\n");

        // Boundary-crossing check: web -> toolbar -> web -> toolbar drop.
        {
            const auto tab0Now = bar.tabRect(0).center();
            const bool web1 = findDragTarget(NSMakePoint(taX, taY), textPB, op, NO, &hit) &&
                              !isChromeDrop(hit) && hit != host && op != NSDragOperationNone;
            const bool bar1 = findDragTarget(NSMakePoint(tab0Now.x, tab0Now.y), linkPB, op, NO, &hit) &&
                              isChromeDrop(hit) && op != NSDragOperationNone;
            const bool web2 = findDragTarget(NSMakePoint(taX, taY), textPB, op, NO, &hit) &&
                              !isChromeDrop(hit) && hit != host && op != NSDragOperationNone;
            const bool bar2 = findDragTarget(NSMakePoint(tab0Now.x, tab0Now.y), linkPB, op, YES, &hit) &&
                              isChromeDrop(hit) && op != NSDragOperationNone;
            if (!web1 || !bar1 || !web2 || !bar2) {
                std::cerr << "[ToolbarDrag] boundary web1=" << web1 << " bar1=" << bar1
                          << " web2=" << web2 << " bar2=" << bar2 << '\n';
                return fail("Boundary crossing between web area and toolbar failed");
            }
            std::fprintf(stderr, "[ToolbarDrag PASS] boundary crossing web -> toolbar -> web -> toolbar\n");
        }

        // Case 6: Separate tab bar -> drop onto separate tab strip (y = 66) and standalone address pill
        app.settingsStore().data().tabLayout = "separate";
        app.setViewport(1200, 800);
        pump(0.2);
        const float sepY = app.webBoundsForTesting().y - 12.f;
        const auto sepTab0 = app.toolbar().separateTabRect(0).center();
        const float sepDropX = sepTab0.x > 1.f ? sepTab0.x : 180.f;
        const float sepDropY = sepTab0.y > 1.f ? sepTab0.y : sepY;
        const size_t beforeSep = bar.tabs.size();
        if (!findDragTarget(NSMakePoint(sepDropX, sepDropY), linkPB, op, YES, &hit) ||
            !isChromeDrop(hit)) {
            std::cerr << "[ToolbarDrag] case6 sep hit=" << (hit ? NSStringFromClass(hit.class).UTF8String : "nil")
                      << " pt=(" << sepDropX << "," << sepDropY << ") webY=" << app.webBoundsForTesting().y << '\n';
            return fail("Separate tab strip drop did not hit SXNativeChromeDropView");
        }
        const auto pillCenter = bar.tabRect(bar.selected).center();
        if (!findDragTarget(NSMakePoint(pillCenter.x, pillCenter.y), linkPB, op, YES, &hit) ||
            !isChromeDrop(hit) || bar.tabs[bar.selected].address != "https://example.test/from-page") {
            return fail("Separate standalone address pill drop failed");
        }
        (void)beforeSep;
        std::fprintf(stderr, "[ToolbarDrag PASS] separate tab strip & address pill drop\n");

        // Case 7: Favorites bar visible -> drop at y = 66 selects SXNativeChromeDropView
        app.settingsStore().data().tabLayout = "compact";
        app.settingsStore().data().showFavoritesBar = true;
        app.setViewport(1200, 800);
        pump(0.2);
        if (app.webBoundsForTesting().y <= 66.f) return fail("Favorites bar did not expand webBounds().y past 66");
        if (!findDragTarget(NSMakePoint(200, 66), linkPB, op, NO, &hit) || !isChromeDrop(hit)) {
            std::cerr << "[ToolbarDrag] case7 hit=" << (hit ? NSStringFromClass(hit.class).UTF8String : "nil")
                      << " webY=" << app.webBoundsForTesting().y << '\n';
            return fail("Favorites bar area did not hit SXNativeChromeDropView");
        }
        app.settingsStore().data().showFavoritesBar = false;
        std::fprintf(stderr, "[ToolbarDrag PASS] favorites bar area hits SXNativeChromeDropView\n");

        // Case 8: Vertical tab rail -> top toolbar and left rail drop
        app.settingsStore().data().tabLayout = "vertical";
        app.setViewport(1200, 800);
        pump(0.2);
        if (!findDragTarget(NSMakePoint(400, 26), linkPB, op, NO, &hit) || !isChromeDrop(hit)) {
            return fail("Vertical layout top toolbar did not hit SXNativeChromeDropView");
        }
        const auto railHitPt = NSMakePoint(26, 78);
        if (!findDragTarget(railHitPt, linkPB, op, YES, &hit) || op == NSDragOperationNone) {
            return fail("Vertical rail drop returned NSDragOperationNone");
        }
        app.settingsStore().data().tabLayout = "compact";
        app.setViewport(1200, 800);
        pump(0.15);
        std::fprintf(stderr, "[ToolbarDrag PASS] vertical layout toolbar & rail drop\n");

        // Case 9: Blocked drop (tab overview open) -> hits SXNativeChromeDropView and returns NSDragOperationNone
        app.setTabOverviewOpen(true, true);
        pump(0.15);
        if (findDragTarget(NSMakePoint(400, 300), linkPB, op, NO, &hit) || !isChromeDrop(hit) || op != NSDragOperationNone) {
            std::cerr << "[ToolbarDrag] case9 hit=" << (hit ? NSStringFromClass(hit.class).UTF8String : "nil")
                      << " op=" << op << '\n';
            return fail("Blocked tab overview drop leaked through to WebContentsViewCocoa");
        }
        app.setTabOverviewOpen(false, true);
        pump(0.15);
        std::fprintf(stderr, "[ToolbarDrag PASS] blocked overview drop returns None via SXNativeChromeDropView\n");

        // Case 10: Web fullscreen -> SXNativeChromeDropView hidden, (120, 26) routes to WebContentsViewCocoa
        app.selectTab(0);
        app.navigateActiveTab("file://" + pagePath);
        if (!waitTitle("DragReady")) return fail("Failed to reload fixture for fullscreen check");
        app.setWebFullscreen(true);
        pump(0.15);
        findDragTarget(NSMakePoint(120, 26), textPB, op, NO, &hit);
        app.setWebFullscreen(false);
        pump(0.15);
        if (isChromeDrop(hit) || !hit || hit == host) {
            std::cerr << "[ToolbarDrag] case10 hit=" << (hit ? NSStringFromClass(hit.class).UTF8String : "nil") << '\n';
            return fail("Fullscreen top region did not route to WebContentsViewCocoa");
        }
        std::fprintf(stderr, "[ToolbarDrag PASS] fullscreen hides chrome drop view\n");

        [linkPB releaseGlobally];
        [textPB releaseGlobally];
        return 0;
    }
}
