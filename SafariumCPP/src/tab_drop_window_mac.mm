#import <AppKit/AppKit.h>
#include "tab_drop_window.hpp"
#include <cmath>

namespace safarium {

// Keep browser frames in AppKit points, including negative display origins.
// A missing display must never put the title bar beyond reach.
static void restoreBrowserFrame(NSWindow* window, const std::string& saved) {
    if (saved.empty() || saved.size() > 256) return;
    NSString* text = [NSString stringWithUTF8String:saved.c_str()];
    if (!text) return;
    NSRect frame = NSRectFromString(text);
    if (!std::isfinite(frame.origin.x) || !std::isfinite(frame.origin.y) ||
        !std::isfinite(frame.size.width) || !std::isfinite(frame.size.height) ||
        frame.size.width <= 0 || frame.size.height <= 0) return;
    NSScreen* target = NSScreen.mainScreen;
    CGFloat best = 0;
    for (NSScreen* screen in NSScreen.screens) {
        const NSRect overlap = NSIntersectionRect(frame, screen.visibleFrame);
        const CGFloat area = overlap.size.width * overlap.size.height;
        if (area > best) { target = screen; best = area; }
    }
    if (!target) return;
    const NSRect work = target.visibleFrame;
    frame.size.width = std::min(work.size.width, std::max(frame.size.width, window.minSize.width));
    frame.size.height = std::min(work.size.height, std::max(frame.size.height, window.minSize.height));
    frame.origin.x = std::clamp(frame.origin.x, NSMinX(work), NSMaxX(work) - frame.size.width);
    frame.origin.y = std::clamp(frame.origin.y, NSMinY(work), NSMaxY(work) - frame.size.height);
    [window setFrame:frame display:NO animate:NO];
}

struct MacWindowPlacement {
    std::vector<id> observations;
    bool fullscreen = false;
    ~MacWindowPlacement() {
        for (id observation : observations) [NSNotificationCenter.defaultCenter removeObserver:observation];
    }
};

std::shared_ptr<MacWindowPlacement> trackMacWindowPlacement(TabWindowHandle handle,
    const std::string& frame, std::function<void(std::string)> changed) {
    NSWindow* window = [NSApp windowWithWindowNumber:NSInteger(handle)];
    if (!window || !window.isVisible) return {};
    auto placement = std::make_shared<MacWindowPlacement>();
    placement->fullscreen = (window.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (!placement->fullscreen) restoreBrowserFrame(window, frame);

    std::weak_ptr<MacWindowPlacement> weak = placement;
    auto observe = ^(NSNotification* note) {
        auto current = weak.lock();
        if (!current) return;
        NSWindow* win = note.object;
        if ([note.name isEqualToString:NSWindowWillEnterFullScreenNotification]) current->fullscreen = true;
        if ([note.name isEqualToString:NSWindowDidExitFullScreenNotification]) current->fullscreen = false;
        if (current->fullscreen || (win.styleMask & NSWindowStyleMaskFullScreen) ||
            !win.isVisible || win.isMiniaturized || win.inLiveResize) return;
        changed(NSStringFromRect(win.frame).UTF8String);
    };
    for (NSString* name in @[NSWindowDidMoveNotification, NSWindowDidResizeNotification,
                             NSWindowDidEndLiveResizeNotification, NSWindowWillEnterFullScreenNotification,
                             NSWindowDidExitFullScreenNotification]) {
        placement->observations.push_back([NSNotificationCenter.defaultCenter
            addObserverForName:name object:window queue:nil usingBlock:observe]);
    }
    if (!placement->fullscreen && !window.isMiniaturized) changed(NSStringFromRect(window.frame).UTF8String);
    return placement;
}

struct MacWindowOcclusion {
    std::vector<id> observations;
    bool lastOccluded = false;
    bool initialized = false;
    ~MacWindowOcclusion() {
        for (id observation : observations) [NSNotificationCenter.defaultCenter removeObserver:observation];
    }
};

std::shared_ptr<MacWindowOcclusion> trackMacWindowOcclusion(TabWindowHandle handle,
    std::function<void(bool occluded)> changed) {
    NSWindow* window = [NSApp windowWithWindowNumber:NSInteger(handle)];
    if (!window || !changed) return {};
    auto state = std::make_shared<MacWindowOcclusion>();
    std::weak_ptr<MacWindowOcclusion> weak = state;
    auto evaluate = ^(NSNotification* note) {
        auto current = weak.lock();
        if (!current) return;
        const bool appHidden = note && [note.name isEqualToString:NSApplicationDidHideNotification]
            ? true : (note && [note.name isEqualToString:NSApplicationDidUnhideNotification]
                ? false : bool(NSApp.isHidden));
        const bool miniaturized = note && [note.name isEqualToString:NSWindowDidMiniaturizeNotification]
            ? true : (note && [note.name isEqualToString:NSWindowDidDeminiaturizeNotification]
                ? false : bool(window.isMiniaturized));
        const bool occluded = appHidden || miniaturized || !window.isVisible ||
            ((window.occlusionState & NSWindowOcclusionStateVisible) == 0);
        if (current->initialized && current->lastOccluded == occluded) return;
        current->initialized = true;
        current->lastOccluded = occluded;
        changed(occluded);
    };
    for (NSString* name in @[NSWindowDidMiniaturizeNotification,
                             NSWindowDidDeminiaturizeNotification,
                             NSWindowDidChangeOcclusionStateNotification]) {
        state->observations.push_back([NSNotificationCenter.defaultCenter
            addObserverForName:name object:window queue:nil usingBlock:evaluate]);
    }
    for (NSString* name in @[NSApplicationDidHideNotification,
                             NSApplicationDidUnhideNotification]) {
        state->observations.push_back([NSNotificationCenter.defaultCenter
            addObserverForName:name object:NSApp queue:nil usingBlock:evaluate]);
    }
    evaluate(nil);
    return state;
}

int tabWindowRefreshRate(TabWindowHandle handle) {
    @autoreleasepool {
        NSWindow* window = handle ? [NSApp windowWithWindowNumber:NSInteger(handle)] : NSApp.keyWindow;
        NSScreen* screen = window.screen ?: NSScreen.mainScreen;
        return int(screen.maximumFramesPerSecond);
    }
}

TabWindowHandle focusedTabWindow() {
    NSWindow* window = NSApp.keyWindow;
    return window ? TabWindowHandle(window.windowNumber) : 0;
}

TabWindowHandle findTabWindowByTitle(const std::string& title) {
    if (title.empty()) return 0;
    @autoreleasepool {
        NSString* needle = [NSString stringWithUTF8String:title.c_str()];
        if (!needle) return 0;
        for (NSWindow* window in NSApp.windows) {
            if (window.windowNumber > 0 && [window.title isEqualToString:needle]) {
                return TabWindowHandle(window.windowNumber);
            }
        }
    }
    return 0;
}

std::vector<TabWindowHandle> orderedTabWindows() {
    std::vector<TabWindowHandle> result;
    NSArray<NSWindow*>* windows = NSApp.orderedWindows;
    result.reserve(windows.count);
    for (NSWindow* window in windows) {
        if (!window.isVisible || window.isMiniaturized || !window.contentView) continue;
        result.push_back(TabWindowHandle(window.windowNumber));
    }
    return result;
}

std::optional<lg::Vec2> tabDropPointInWindow(TabWindowHandle handle) {
    if (!handle) return {};
    NSWindow* window = [NSApp windowWithWindowNumber:NSInteger(handle)];
    if (!window.isVisible || window.isMiniaturized || !window.contentView) return {};
    NSView* content = window.contentView;
    const auto point = [content convertPoint:[window convertPointFromScreen:NSEvent.mouseLocation] fromView:nil];
    const auto bounds = content.bounds;
    if (!NSPointInRect(point, bounds)) return {};
    return lg::Vec2{float(point.x - NSMinX(bounds)), float(content.isFlipped ? point.y - NSMinY(bounds) : NSMaxY(bounds) - point.y)};
}

bool setTabWindowOpacity(TabWindowHandle handle, float alpha) {
    NSWindow* window = [NSApp windowWithWindowNumber:NSInteger(handle)];
    if (!window) return false;
    // Preserve the active AppKit mouse tracking and independent popup panel.
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext* context) {
        context.duration = 0;
        context.allowsImplicitAnimation = NO;
        window.alphaValue = alpha;
    } completionHandler:nil];
    return true;
}

void moveWindowToTabDrop(TabWindowHandle handle) {
    if (!handle) return;
    NSWindow* window = [NSApp windowWithWindowNumber:NSInteger(handle)];
    if (!window) return;

    const NSPoint pointer = NSEvent.mouseLocation;
    NSScreen* screen = window.screen ?: NSScreen.mainScreen;
    for (NSScreen* candidate in NSScreen.screens) {
        if (!NSPointInRect(pointer, candidate.frame)) continue;
        screen = candidate;
        break;
    }
    const NSRect work = screen.visibleFrame;
    const NSRect frame = window.frame;
    const auto target = tabDropWindowFrame({float(pointer.x), float(-pointer.y)},
        {float(NSWidth(frame)), float(NSHeight(frame))},
        {float(NSMinX(work)), float(-NSMaxY(work)), float(NSWidth(work)), float(NSHeight(work))}, 12, 26);
    const CGFloat newX = std::round(target.x);
    const CGFloat newY = std::round(-target.bottom());
    const CGFloat newW = std::round(target.w);
    const CGFloat newH = std::round(target.h);
    if (std::abs(NSWidth(frame) - newW) < 0.5 && std::abs(NSHeight(frame) - newH) < 0.5) {
        [window setFrameOrigin:NSMakePoint(newX, newY)];
    } else {
        [window setFrame:NSMakeRect(newX, newY, newW, newH) display:NO animate:NO];
    }
}

} // namespace safarium
