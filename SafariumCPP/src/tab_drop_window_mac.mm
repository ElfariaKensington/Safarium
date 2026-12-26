#import <AppKit/AppKit.h>
#include "tab_drop_window.hpp"

namespace safarium {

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
