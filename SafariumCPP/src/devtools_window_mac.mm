#include "devtools_window.hpp"
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>

// Implemented by the embedded shell's shared Chromium dialog adapter.
void SXMarkNativeDevToolsWindow(NSWindow* window);

namespace safarium {
namespace {

const void* dockedWindowKey = &dockedWindowKey;

void allowDockedInspectorFocus(NSWindow* window) {
    objc_setAssociatedObject(window, dockedWindowKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    static NSMutableSet* patched = [NSMutableSet set];
    Class cls = [window class];
    NSString* name = NSStringFromClass(cls);
    if ([patched containsObject:name]) return;
    [patched addObject:name];
    // Keep the override restricted to docked inspectors. Other CEF native
    // windows, including OAuth dialogs, retain the original behavior.
    SEL key = @selector(canBecomeKeyWindow);
    if (Method method = class_getInstanceMethod(cls, key)) {
        auto original = reinterpret_cast<BOOL(*)(id, SEL)>(method_getImplementation(method));
        IMP replacement = imp_implementationWithBlock(^BOOL(id object) {
            return [objc_getAssociatedObject(object, dockedWindowKey) boolValue] || original(object, key);
        });
        if (!class_addMethod(cls, key, replacement, method_getTypeEncoding(method)))
            method_setImplementation(method, replacement);
    }
    for (SEL selector : {@selector(minSize), @selector(contentMinSize)}) {
        if (Method method = class_getInstanceMethod(cls, selector)) {
            auto original = reinterpret_cast<NSSize(*)(id, SEL)>(method_getImplementation(method));
            IMP replacement = imp_implementationWithBlock(^NSSize(id object) {
                return [objc_getAssociatedObject(object, dockedWindowKey) boolValue]
                    ? NSMakeSize(100, 80) : original(object, selector);
            });
            if (!class_addMethod(cls, selector, replacement, method_getTypeEncoding(method)))
                method_setImplementation(method, replacement);
        }
    }
    SEL constrain = @selector(constrainFrameRect:toScreen:);
    if (Method method = class_getInstanceMethod(cls, constrain)) {
        auto original = reinterpret_cast<NSRect(*)(id, SEL, NSRect, NSScreen*)>(method_getImplementation(method));
        IMP replacement = imp_implementationWithBlock(^NSRect(id object, NSRect frame, NSScreen* screen) {
            return [objc_getAssociatedObject(object, dockedWindowKey) boolValue]
                ? frame : original(object, constrain, frame, screen);
        });
        if (!class_addMethod(cls, constrain, replacement, method_getTypeEncoding(method)))
            method_setImplementation(method, replacement);
    }
}

} // namespace

bool layoutNativeDevTools(DevToolsWindowState& state, uintptr_t handle,
                          uintptr_t owner, lg::Rect bounds, bool docked, bool visible) {
    NSView* view = (__bridge NSView*)reinterpret_cast<void*>(handle);
    NSWindow* window = view.window;
    NSWindow* parent = owner ? [NSApp windowWithWindowNumber:NSInteger(owner)] : nil;
    if (parent == window) parent = window.parentWindow;
    if (!window) return false;
    if (state.window != handle) {
        SXMarkNativeDevToolsWindow(window);
        state = {};
        state.window = handle;
        state.originalStyle = window.styleMask;
        const NSRect frame = window.frame;
        state.originalFrame = {float(frame.origin.x), float(frame.origin.y),
                               float(frame.size.width), float(frame.size.height)};
    }
    if (!docked || !parent) {
        if (state.docked) {
            [window.parentWindow removeChildWindow:window];
            objc_setAssociatedObject(window, dockedWindowKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            window.styleMask = state.originalStyle;
            window.opaque = YES;
            window.backgroundColor = NSColor.windowBackgroundColor;
            window.minSize = NSMakeSize(420, 260);
            window.contentMinSize = NSMakeSize(420, 260);
            window.hasShadow = YES;
            window.movable = YES;
            window.titleVisibility = NSWindowTitleVisible;
            window.titlebarAppearsTransparent = NO;
            window.excludedFromWindowsMenu = NO;
            window.collectionBehavior = NSWindowCollectionBehaviorDefault;
            const auto saved = state.originalFrame;
            [window setFrame:NSMakeRect(saved.x, saved.y, saved.w, saved.h) display:YES];
            state.docked = false;
            state.owner = 0;
        }
        if (visible && !window.visible) [window orderFront:nil];
        else if (!visible && window.visible) [window orderOut:nil];
        return true;
    }
    if (!state.docked || state.owner != owner || (visible && window.parentWindow != parent)) {
        [window.parentWindow removeChildWindow:window];
        allowDockedInspectorFocus(window);
        window.styleMask = NSWindowStyleMaskBorderless;
        window.opaque = NO;
        window.backgroundColor = NSColor.clearColor;
        window.minSize = NSMakeSize(100, 80);
        window.contentMinSize = NSMakeSize(100, 80);
        window.hasShadow = NO;
        window.movable = NO;
        window.acceptsMouseMovedEvents = YES;
        window.titleVisibility = NSWindowTitleHidden;
        window.titlebarAppearsTransparent = YES;
        window.collectionBehavior = NSWindowCollectionBehaviorTransient |
            NSWindowCollectionBehaviorIgnoresCycle | NSWindowCollectionBehaviorFullScreenAuxiliary;
        window.excludedFromWindowsMenu = YES;
        [parent addChildWindow:window ordered:NSWindowAbove];
        state.docked = true;
        state.owner = owner;
    }
    if (!visible) {
        if (window.visible) [window orderOut:nil];
        return true;
    }
    NSView* content = parent.contentView;
    if (!content) return false;
    const CGFloat top = content.isFlipped ? bounds.y : NSHeight(content.bounds) - bounds.y - bounds.h;
    const NSRect local = NSMakeRect(bounds.x, top, bounds.w, bounds.h);
    const NSRect screen = [parent convertRectToScreen:[content convertRect:local toView:nil]];
    if (!NSEqualRects(window.frame, screen)) [window setFrame:screen display:YES];
    if (visible) {
        if (!window.visible) [window orderFront:nil];
    } else if (window.visible) {
        [window orderOut:nil];
    }
    return true;
}

bool nativeDevToolsWindowVisible(uintptr_t handle) {
    NSView* view = (__bridge NSView*)reinterpret_cast<void*>(handle);
    NSWindow* window = view.window;
    return window && window.visible && window.alphaValue > 0.5 && !window.ignoresMouseEvents;
}

bool nativeDevToolsWindowFocused(uintptr_t handle) {
    NSView* view = (__bridge NSView*)reinterpret_cast<void*>(handle);
    NSWindow* window = view.window;
    if (!window || !nativeDevToolsWindowVisible(handle)) return false;
    NSEvent* event = NSApp.currentEvent;
    if (event.type == NSEventTypeKeyDown && event.window) return event.window == window;
    return window == NSApp.keyWindow;
}

void focusNativeDevToolsWindow(uintptr_t handle) {
    NSView* view = (__bridge NSView*)reinterpret_cast<void*>(handle);
    [view.window makeKeyAndOrderFront:nil];
}

} // namespace safarium
