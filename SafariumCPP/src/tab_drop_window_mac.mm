#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include "tab_drop_window.hpp"
#include <cmath>
#include <dlfcn.h>
#include <unordered_map>

namespace safarium {

namespace {

using SLSMainConnectionIDFn = int32_t (*)();
using SLSSetWindowTransformFn = int32_t (*)(int32_t cid, uint32_t wid, CGAffineTransform transform);
using SLSGetWindowTransformFn = int32_t (*)(int32_t cid, uint32_t wid, CGAffineTransform* outTransform);
using SLSDisableUpdateFn = int32_t (*)(int32_t cid);
using SLSReenableUpdateFn = int32_t (*)(int32_t cid);

struct SkyLightWindowTransformAPI {
    SLSMainConnectionIDFn mainConnection = nullptr;
    SLSSetWindowTransformFn setTransform = nullptr;
    SLSGetWindowTransformFn getTransform = nullptr;
    SLSDisableUpdateFn disableUpdate = nullptr;
    SLSReenableUpdateFn reenableUpdate = nullptr;
    bool loaded = false;
};

const SkyLightWindowTransformAPI& skyLightTransformAPI() {
    static SkyLightWindowTransformAPI api;
    if (!api.loaded) {
        api.loaded = true;
        void* sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (sl) {
            api.mainConnection = reinterpret_cast<SLSMainConnectionIDFn>(dlsym(sl, "SLSMainConnectionID"));
            api.setTransform = reinterpret_cast<SLSSetWindowTransformFn>(dlsym(sl, "SLSSetWindowTransform"));
            api.getTransform = reinterpret_cast<SLSGetWindowTransformFn>(dlsym(sl, "SLSGetWindowTransform"));
            api.disableUpdate = reinterpret_cast<SLSDisableUpdateFn>(dlsym(sl, "SLSDisableUpdate"));
            api.reenableUpdate = reinterpret_cast<SLSReenableUpdateFn>(dlsym(sl, "SLSReenableUpdate"));
        }
        if (!api.mainConnection || !api.setTransform) {
            void* cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY);
            if (cg) {
                if (!api.mainConnection)
                    api.mainConnection = reinterpret_cast<SLSMainConnectionIDFn>(dlsym(cg, "CGSMainConnectionID"));
                if (!api.setTransform)
                    api.setTransform = reinterpret_cast<SLSSetWindowTransformFn>(dlsym(cg, "CGSSetWindowTransform"));
                if (!api.getTransform)
                    api.getTransform = reinterpret_cast<SLSGetWindowTransformFn>(dlsym(cg, "CGSGetWindowTransform"));
            }
        }
    }
    return api;
}

CGFloat primaryScreenHeight() {
    NSScreen* primary = NSScreen.screens.firstObject ?: NSScreen.mainScreen;
    return primary ? NSHeight(primary.frame) : 0.0;
}

lg::Rect appKitFrameToQuartz(NSRect frame, CGFloat primaryH) {
    return {
        float(NSMinX(frame)),
        float(primaryH - NSMaxY(frame)),
        float(NSWidth(frame)),
        float(NSHeight(frame))
    };
}

// SLSSetWindowTransform maps global Quartz screen coordinates into window-local
// coordinates: visual top-left (vx, vy) at uniform scale s has inverse transform
// (a=1/s, d=1/s, tx=-vx/s, ty=-vy/s). Untransformed identity at (wx, wy) is
// translation (-wx, -wy), NOT CGAffineTransformIdentity (which moves to (0,0)).
CGAffineTransform quartzWindowTransform(float vx, float vy, float scale) {
    const CGFloat inv = 1.0 / std::max<double>(0.05, scale);
    return CGAffineTransformMake(inv, 0.0, 0.0, inv, -double(vx) * inv, -double(vy) * inv);
}

void setWindowAlphaImmediate(NSWindow* window, CGFloat alpha) {
    if (!window) return;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext* context) {
        context.duration = 0;
        context.allowsImplicitAnimation = NO;
        window.alphaValue = alpha;
    } completionHandler:nil];
}

} // namespace

} // namespace safarium

@interface SXTabDropZoomAnimator : NSObject {
@public
    NSWindow* _window;
    safarium::TabWindowHandle _handle;
    int32_t _cid;
    uint32_t _wid;
    lg::Rect _previewQuartz;
    lg::Rect _targetQuartz;
    CGAffineTransform _restTransform;
    CFTimeInterval _startTime;
    CADisplayLink* _displayLink;
    NSMutableArray* _observers;
    BOOL _finished;
}
- (instancetype)initWithWindow:(NSWindow*)window
                        handle:(safarium::TabWindowHandle)handle
                           cid:(int32_t)cid
                           wid:(uint32_t)wid
                 previewQuartz:(lg::Rect)previewQuartz
                  targetQuartz:(lg::Rect)targetQuartz
                 restTransform:(CGAffineTransform)restTransform;
- (BOOL)start;
- (void)finishResettingAlpha:(BOOL)resetAlpha isClosing:(BOOL)isClosing;
- (void)step:(CADisplayLink*)link;
@end

static std::unordered_map<safarium::TabWindowHandle, SXTabDropZoomAnimator*> gTabDropZoomAnimators;

@implementation SXTabDropZoomAnimator

- (instancetype)initWithWindow:(NSWindow*)window
                        handle:(safarium::TabWindowHandle)handle
                           cid:(int32_t)cid
                           wid:(uint32_t)wid
                 previewQuartz:(lg::Rect)previewQuartz
                  targetQuartz:(lg::Rect)targetQuartz
                 restTransform:(CGAffineTransform)restTransform {
    self = [super init];
    if (!self) return nil;
    _window = [window retain];
    _handle = handle;
    _cid = cid;
    _wid = wid;
    _previewQuartz = previewQuartz;
    _targetQuartz = targetQuartz;
    _restTransform = restTransform;
    _observers = [[NSMutableArray alloc] init];
    _finished = NO;
    return self;
}

- (void)dealloc {
    [_displayLink invalidate];
    [_displayLink release];
    _displayLink = nil;
    for (id obs in _observers) {
        [NSNotificationCenter.defaultCenter removeObserver:obs];
    }
    [_observers release];
    _observers = nil;
    [_window release];
    _window = nil;
    [super dealloc];
}

- (void)applyProgress:(double)elapsed {
    const auto& api = safarium::skyLightTransformAPI();
    if (!api.setTransform || !_window) return;
    const float p = float(std::clamp(elapsed / double(safarium::kTabDropZoomDuration), 0.0, 1.0));
    const lg::Rect cur = safarium::tabDropZoomRect(_previewQuartz, _targetQuartz, p);
    const float scale = _targetQuartz.w > 0.f ? (cur.w / _targetQuartz.w) : 1.f;
    const double alphaT = std::clamp(elapsed / double(safarium::kTabDropZoomAlphaRampDuration), 0.0, 1.0);
    const CGFloat alpha = CGFloat(safarium::kTabDropZoomStartAlpha +
                                  (1.0 - safarium::kTabDropZoomStartAlpha) * alphaT);
    if (api.disableUpdate) api.disableUpdate(_cid);
    api.setTransform(_cid, _wid, safarium::quartzWindowTransform(cur.x, cur.y, scale));
    safarium::setWindowAlphaImmediate(_window, alpha);
    if (api.reenableUpdate) api.reenableUpdate(_cid);
}

- (BOOL)start {
    NSView* view = _window.contentView;
    if (!view) return NO;
    const auto& api = safarium::skyLightTransformAPI();
    if (!api.setTransform) return NO;

    // Apply t=0 atomically before revealing so the window never flashes full-size.
    const float s0 = _targetQuartz.w > 0.f
        ? (safarium::tabDropZoomRect(_previewQuartz, _targetQuartz, 0.f).w / _targetQuartz.w)
        : 1.f;
    const lg::Rect startRect = safarium::tabDropZoomRect(_previewQuartz, _targetQuartz, 0.f);
    if (api.disableUpdate) api.disableUpdate(_cid);
    const int32_t err = api.setTransform(_cid, _wid, safarium::quartzWindowTransform(startRect.x, startRect.y, s0));
    if (err == 0) safarium::setWindowAlphaImmediate(_window, safarium::kTabDropZoomStartAlpha);
    if (api.reenableUpdate) api.reenableUpdate(_cid);
    if (err != 0) {
        api.setTransform(_cid, _wid, _restTransform);
        return NO;
    }

    _startTime = CACurrentMediaTime();
    NSNotificationCenter* nc = NSNotificationCenter.defaultCenter;
    SXTabDropZoomAnimator* rawSelf = self;
    NSArray<NSNotificationName>* cancelNames = @[
        NSWindowWillStartLiveResizeNotification,
        NSWindowWillEnterFullScreenNotification,
        NSWindowDidMiniaturizeNotification
    ];
    for (NSNotificationName name in cancelNames) {
        id obs = [nc addObserverForName:name object:_window queue:nil usingBlock:^(NSNotification*) {
            [rawSelf finishResettingAlpha:YES isClosing:NO];
        }];
        [_observers addObject:obs];
    }
    id closeObs = [nc addObserverForName:NSWindowWillCloseNotification object:_window queue:nil usingBlock:^(NSNotification*) {
        [rawSelf finishResettingAlpha:NO isClosing:YES];
    }];
    [_observers addObject:closeObs];

    if ([view respondsToSelector:@selector(displayLinkWithTarget:selector:)]) {
        CADisplayLink* link = [view displayLinkWithTarget:self selector:@selector(step:)];
        const float maxFps = std::clamp(float((_window.screen ?: NSScreen.mainScreen).maximumFramesPerSecond), 60.f, 120.f);
        link.preferredFrameRateRange = CAFrameRateRangeMake(std::min(80.f, maxFps), maxFps, maxFps);
        _displayLink = [link retain];
        [_displayLink addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        return YES;
    }

    api.setTransform(_cid, _wid, _restTransform);
    safarium::setWindowAlphaImmediate(_window, 1.0);
    return NO;
}

- (void)step:(CADisplayLink*)link {
    (void)link;
    if (_finished) return;
    const double elapsed = CACurrentMediaTime() - _startTime;
    if (elapsed >= double(safarium::kTabDropZoomDuration)) {
        [self finishResettingAlpha:YES isClosing:NO];
        return;
    }
    [self applyProgress:elapsed];
}

- (void)finishResettingAlpha:(BOOL)resetAlpha isClosing:(BOOL)isClosing {
    if (_finished) return;
    _finished = YES;

    [self retain];
    if (_displayLink) {
        [_displayLink invalidate];
        [_displayLink release];
        _displayLink = nil;
    }
    for (id obs in _observers) {
        [NSNotificationCenter.defaultCenter removeObserver:obs];
    }
    [_observers removeAllObjects];

    auto it = gTabDropZoomAnimators.find(_handle);
    if (it != gTabDropZoomAnimators.end() && it->second == self) {
        SXTabDropZoomAnimator* stored = it->second;
        gTabDropZoomAnimators.erase(it);
        [stored release];
    }

    if (!isClosing && _window) {
        const auto& api = safarium::skyLightTransformAPI();
        if (api.setTransform) {
            if (api.disableUpdate) api.disableUpdate(_cid);
            api.setTransform(_cid, _wid, _restTransform);
            if (resetAlpha) safarium::setWindowAlphaImmediate(_window, 1.0);
            if (api.reenableUpdate) api.reenableUpdate(_cid);
        } else if (resetAlpha) {
            safarium::setWindowAlphaImmediate(_window, 1.0);
        }
    }
    [self release];
}

@end

namespace safarium {

static void cancelWindowTabDropAnimationInternal(TabWindowHandle handle, bool resetAlpha) {
    auto it = gTabDropZoomAnimators.find(handle);
    if (it == gTabDropZoomAnimators.end()) return;
    SXTabDropZoomAnimator* animator = it->second;
    [animator finishResettingAlpha:resetAlpha isClosing:NO];
}

void cancelWindowTabDropAnimation(TabWindowHandle handle) {
    cancelWindowTabDropAnimationInternal(handle, true);
}

bool animateWindowFromTabDrop(TabWindowHandle handle, lg::Rect previewRelativeToCursor) {
    if (!handle || !NSThread.isMainThread) return false;
    cancelWindowTabDropAnimationInternal(handle, false);

    NSWindow* window = [NSApp windowWithWindowNumber:NSInteger(handle)];
    if (!window || !window.contentView || window.isMiniaturized ||
        (window.styleMask & NSWindowStyleMaskFullScreen)) {
        return false;
    }
    const auto& api = skyLightTransformAPI();
    if (!api.mainConnection || !api.setTransform) return false;

    const CGFloat primaryH = primaryScreenHeight();
    if (primaryH <= 0.0) return false;

    const lg::Rect targetQuartz = appKitFrameToQuartz(window.frame, primaryH);
    if (targetQuartz.w <= 1.f || targetQuartz.h <= 1.f) return false;

    const NSPoint pointer = NSEvent.mouseLocation;
    const lg::Vec2 cursorQuartz{float(pointer.x), float(primaryH - pointer.y)};
    lg::Rect previewQuartz{};
    if (previewRelativeToCursor.w > 0.f && previewRelativeToCursor.h > 0.f) {
        previewQuartz = {
            cursorQuartz.x + previewRelativeToCursor.x,
            cursorQuartz.y + previewRelativeToCursor.y,
            previewRelativeToCursor.w,
            previewRelativeToCursor.h
        };
    } else {
        previewQuartz = {
            cursorQuartz.x - kTabDropDefaultPreviewW * 0.5f,
            cursorQuartz.y - kTabDropDefaultPreviewH * 0.5f,
            kTabDropDefaultPreviewW,
            kTabDropDefaultPreviewH
        };
    }

    const int32_t cid = api.mainConnection();
    const uint32_t wid = uint32_t(window.windowNumber);
    const CGFloat priorAlpha = window.alphaValue;
    // Flush any pending setFrameOrigin:/setFrame: while hidden so AppKit's
    // deferred move cannot shift our scaled SLSSetWindowTransform on frame 1.
    setWindowAlphaImmediate(window, 0.0);
    [window displayIfNeeded];
    [CATransaction flush];
    const CGAffineTransform restTransform = quartzWindowTransform(targetQuartz.x, targetQuartz.y, 1.f);

    SXTabDropZoomAnimator* animator = [[SXTabDropZoomAnimator alloc] initWithWindow:window
                                                                             handle:handle
                                                                                cid:cid
                                                                                wid:wid
                                                                      previewQuartz:previewQuartz
                                                                       targetQuartz:targetQuartz
                                                                      restTransform:restTransform];
    if (!animator) {
        setWindowAlphaImmediate(window, priorAlpha);
        return false;
    }
    gTabDropZoomAnimators[handle] = animator;
    if (![animator start]) {
        [animator finishResettingAlpha:NO isClosing:NO];
        setWindowAlphaImmediate(window, priorAlpha);
        return false;
    }
    return true;
}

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
    cancelWindowTabDropAnimationInternal(handle, false);
    NSWindow* window = [NSApp windowWithWindowNumber:NSInteger(handle)];
    if (!window) return false;
    // Preserve the active AppKit mouse tracking and independent popup panel.
    setWindowAlphaImmediate(window, alpha);
    return true;
}

void moveWindowToTabDrop(TabWindowHandle handle) {
    if (!handle) return;
    cancelWindowTabDropAnimationInternal(handle, true);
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
