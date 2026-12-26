#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>

#include "pip_controller.hpp"
#include "renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

namespace safarium {
namespace {

enum class ResizeEdge : uint8_t {
    None = 0,
    Left = 1 << 0,
    Right = 1 << 1,
    Top = 1 << 2,
    Bottom = 1 << 3,
};

constexpr CGFloat kScreenMargin = 16.0;
constexpr CGFloat kDefaultWidth = 514.0;
constexpr CGFloat kMinWidth = 240.0;
constexpr CGFloat kTuckWidth = 28.0;
constexpr CGFloat kTuckHeight = 124.0;
constexpr double kSnapAnimDuration = 0.24;

// Zero-copy Metal texture wrapper passed into lg::Image::updateNativeSurface.
class PipMetalTextureSurface final : public lg::NativeImageSurface {
public:
    explicit PipMetalTextureSurface(id<MTLTexture> tex) : texture_(tex) {}
    void* metalTexture() const override { return (__bridge void*)texture_; }
    bool sampleMeaningful() const override { return texture_ != nil; }
    bool serializedOnRendererQueue() const override { return true; }

private:
    id<MTLTexture> texture_ = nil;
};

class PipTexturePool {
public:
    std::shared_ptr<lg::NativeImageSurface> upload(const uint8_t* pixels, int width, int height, bool bgra) {
        if (!pixels || width <= 0 || height <= 0) return nullptr;
        id<MTLDevice> dev = (__bridge id<MTLDevice>)lg::sharedMetalDeviceHandle();
        if (!dev) return nullptr;

        const MTLPixelFormat fmt = bgra ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
        const size_t slot = nextSlot_ & 1u;
        nextSlot_ ^= 1u;

        auto& tex = textures_[slot];
        if (!tex || int(tex.width) != width || int(tex.height) != height || tex.pixelFormat != fmt) {
            MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                            width:NSUInteger(width)
                                                                                           height:NSUInteger(height)
                                                                                        mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead;
            desc.storageMode = MTLStorageModeShared;
            tex = [dev newTextureWithDescriptor:desc];
            if (!tex) return nullptr;
            surfaces_[slot] = std::make_shared<PipMetalTextureSurface>(tex);
        }

        [tex replaceRegion:MTLRegionMake2D(0, 0, NSUInteger(width), NSUInteger(height))
               mipmapLevel:0
                 withBytes:pixels
               bytesPerRow:NSUInteger(width) * 4u];
        return surfaces_[slot];
    }

    void clear() {
        textures_[0] = nil;
        textures_[1] = nil;
        surfaces_[0].reset();
        surfaces_[1].reset();
    }

private:
    id<MTLTexture> textures_[2] = {nil, nil};
    std::shared_ptr<lg::NativeImageSurface> surfaces_[2];
    size_t nextSlot_ = 0;
};

NSScreen* screenForPoint(NSPoint pt, NSScreen* fallback) {
    for (NSScreen* s in NSScreen.screens) {
        if (NSPointInRect(pt, s.frame)) return s;
    }
    return fallback ?: NSScreen.mainScreen ?: NSScreen.screens.firstObject;
}

NSScreen* screenForWindowNumber(uintptr_t handle) {
    if (handle) {
        NSWindow* owner = [NSApp windowWithWindowNumber:NSInteger(handle)];
        if (owner && owner.screen) return owner.screen;
    }
    return NSScreen.mainScreen ?: NSScreen.screens.firstObject;
}

NSRect snapToNearestCorner(NSRect frame, NSScreen* screen) {
    const NSRect vis = screen ? screen.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    const CGFloat minX = NSMinX(vis) + kScreenMargin;
    const CGFloat maxX = std::max(minX, NSMaxX(vis) - kScreenMargin - NSWidth(frame));
    const CGFloat minY = NSMinY(vis) + kScreenMargin;
    const CGFloat maxY = std::max(minY, NSMaxY(vis) - kScreenMargin - NSHeight(frame));

    const CGFloat cx = NSMidX(frame);
    const CGFloat cy = NSMidY(frame);
    const CGFloat targetX = (cx < NSMidX(vis)) ? minX : maxX;
    const CGFloat targetY = (cy < NSMidY(vis)) ? minY : maxY;
    return NSMakeRect(std::round(targetX), std::round(targetY), std::round(NSWidth(frame)), std::round(NSHeight(frame)));
}

NSRect clampToVisibleFrame(NSRect frame, NSScreen* screen) {
    const NSRect vis = screen ? screen.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    const CGFloat minX = NSMinX(vis) + 8.0;
    const CGFloat maxX = std::max(minX, NSMaxX(vis) - 8.0 - NSWidth(frame));
    const CGFloat minY = NSMinY(vis) + 8.0;
    const CGFloat maxY = std::max(minY, NSMaxY(vis) - 8.0 - NSHeight(frame));
    return NSMakeRect(std::round(std::clamp(NSMinX(frame), minX, maxX)),
                      std::round(std::clamp(NSMinY(frame), minY, maxY)),
                      std::round(NSWidth(frame)),
                      std::round(NSHeight(frame)));
}

NSRect tuckedRectFor(NSScreen* screen, PipTuckSide side, CGFloat midY) {
    const NSRect full = screen ? screen.frame : NSMakeRect(0, 0, 1440, 900);
    const NSRect vis  = screen ? screen.visibleFrame : full;
    const CGFloat minY = NSMinY(vis) + kScreenMargin;
    const CGFloat maxY = std::max(minY, NSMaxY(vis) - kScreenMargin - kTuckHeight);
    const CGFloat y = std::round(std::clamp(midY - kTuckHeight * 0.5, minY, maxY));
    const CGFloat x = (side == PipTuckSide::Left) ? NSMinX(full) : (NSMaxX(full) - kTuckWidth);
    return NSMakeRect(std::round(x), y, kTuckWidth, kTuckHeight);
}

CGFloat easeOutCubic(CGFloat t) {
    const CGFloat inv = 1.0 - std::clamp<CGFloat>(t, 0.0, 1.0);
    return 1.0 - inv * inv * inv;
}

} // namespace
} // namespace safarium

@class SXPipPanel;
@class SXPipMetalView;

namespace safarium {
struct PipMacState {
    PipHostCallbacks callbacks;
    PipPlaybackState state{};
    PipOverlay overlay;
    lg::Renderer renderer;
    lg::Image videoImage;
    PipTexturePool texturePool;

    SXPipPanel* panel = nil;
    SXPipMetalView* metalView = nil;
    NSTimer* timer = nil;

    bool isOpen = false;
    bool rendererReady = false;
    bool needsRender = true;
    bool closing = false;
    bool hasPreferredCorner = false;
    bool preferRight = true;
    bool preferTop = true;

    NSRect preTuckFrame = NSZeroRect;
    PipTuckSide tuckSide = PipTuckSide::None;

    // Smooth spring/ease frame animation (corner snap, tuck, untuck)
    bool frameAnimActive = false;
    NSRect animStartFrame = NSZeroRect;
    NSRect animEndFrame = NSZeroRect;
    double animStartTime = 0.0;
    double animDuration = kSnapAnimDuration;
    std::function<void()> animCompletion;

    // Fade animation on open/close
    bool alphaAnimActive = false;
    float alphaStart = 1.f;
    float alphaEnd = 1.f;
    double alphaStartTime = 0.0;
    double alphaDuration = 0.16;
    std::function<void()> alphaCompletion;

    double lastTickTime = 0.0;
    int lastNotifiedPixelW = 0;
    int lastNotifiedPixelH = 0;
    double lastResizeNotifyTime = 0.0;
    float currentScale = 2.0f;

    void ensureWindow();
    void configureLayerCorner();
    void resizeRendererToView();
    void startTimerIfNeeded();
    void stopTimer();
    void tick();
    void renderNow(bool immediate = false);
    void startFrameAnimation(NSRect target, double duration, std::function<void()> done = {});
    void startAlphaAnimation(float from, float to, double duration, std::function<void()> done = {});
    void notifyPreferredSize(bool force);
    void applyTuck(PipTuckSide side, NSScreen* screen, bool animate);
    void untuck(bool animate);
    void updateAspectForFrame();
    void finalizeClose();
};
struct PipWindowController::Impl : PipMacState {};
} // namespace safarium

@interface SXPipPanel : NSPanel
@property(nonatomic, assign) safarium::PipMacState* owner;
@end

@implementation SXPipPanel
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return NO; }
- (NSRect)constrainFrameRect:(NSRect)frameRect toScreen:(NSScreen*)screen {
    // Allow dragging past left/right display borders so the user can tuck PiP to the screen edge.
    (void)screen;
    return frameRect;
}
- (void)keyDown:(NSEvent*)event {
    if (!self.owner) return;
    lg::InputEvent e = lg::InputEvent::signal(lg::InputEvent::KeyDown);
    e.keyCode = event.keyCode;
    NSString* chars = event.charactersIgnoringModifiers;
    if (chars.length > 0) e.ch = char([chars characterAtIndex:0] & 0x7F);
    if (self.owner->overlay.input(e)) {
        self.owner->needsRender = true;
        self.owner->startTimerIfNeeded();
    }
}
@end

@interface SXPipMetalView : NSView {
    NSTrackingArea* _trackingArea;
    BOOL _draggingWindow;
    BOOL _draggingTucked;
    uint8_t _resizeMask;
    NSPoint _dragStartScreen;
    NSRect _dragStartFrame;
    BOOL _movedDuringTuckDrag;
}
@property(nonatomic, assign) safarium::PipMacState* owner;
@end

@implementation SXPipMetalView

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawDuringViewResize;
    }
    return self;
}

- (CALayer*)makeBackingLayer {
    CAMetalLayer* layer = [CAMetalLayer layer];
    layer.opaque = NO;
    layer.backgroundColor = CGColorGetConstantColor(kCGColorClear);
    return layer;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }
- (BOOL)acceptsFirstResponder { return YES; }

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) {
        [self removeTrackingArea:_trackingArea];
        _trackingArea = nil;
    }
    NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited |
                                 NSTrackingMouseMoved |
                                 NSTrackingActiveAlways |
                                 NSTrackingInVisibleRect;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:self.bounds options:opts owner:self userInfo:nil];
    [self addTrackingArea:_trackingArea];
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    if (self.owner && self.owner->rendererReady) {
        self.owner->resizeRendererToView();
        self.owner->configureLayerCorner();
        self.owner->needsRender = true;
        self.owner->renderNow(true);
    }
}

- (lg::Vec2)localPointFromEvent:(NSEvent*)event {
    const NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    return {float(pt.x), float(pt.y)};
}

- (uint8_t)resizeEdgeAt:(lg::Vec2)pt {
    using namespace safarium;
    if (!self.owner || self.owner->tuckSide != PipTuckSide::None) return 0;
    if (self.owner->overlay.hitControl(pt)) return 0;

    const NSRect b = self.bounds;
    const float w = float(NSWidth(b));
    const float h = float(NSHeight(b));
    const float edge = self.owner->overlay.controlsVisible() ? 7.f : 10.f;
    const float corner = self.owner->overlay.controlsVisible() ? 10.f : 18.f;

    uint8_t mask = 0;
    if (pt.x <= edge) mask |= uint8_t(ResizeEdge::Left);
    else if (pt.x >= w - edge) mask |= uint8_t(ResizeEdge::Right);
    if (pt.y <= edge) mask |= uint8_t(ResizeEdge::Top);
    else if (pt.y >= h - edge) mask |= uint8_t(ResizeEdge::Bottom);

    // Corner grab zone when controls are hidden
    if (mask != 0) {
        if (pt.x <= corner && (mask & (uint8_t(ResizeEdge::Top) | uint8_t(ResizeEdge::Bottom)))) mask |= uint8_t(ResizeEdge::Left);
        if (pt.x >= w - corner && (mask & (uint8_t(ResizeEdge::Top) | uint8_t(ResizeEdge::Bottom)))) mask |= uint8_t(ResizeEdge::Right);
        if (pt.y <= corner && (mask & (uint8_t(ResizeEdge::Left) | uint8_t(ResizeEdge::Right)))) mask |= uint8_t(ResizeEdge::Top);
        if (pt.y >= h - corner && (mask & (uint8_t(ResizeEdge::Left) | uint8_t(ResizeEdge::Right)))) mask |= uint8_t(ResizeEdge::Bottom);
    }
    return mask;
}

- (void)updateCursorForPoint:(lg::Vec2)pt {
    using namespace safarium;
    if (!self.owner) return;
    if (self.owner->tuckSide != PipTuckSide::None) {
        [NSCursor.arrowCursor set];
        return;
    }
    const auto hit = self.owner->overlay.hitTest(pt);
    if (hit != PipOverlay::Part::None) {
        [NSCursor.arrowCursor set];
        return;
    }
    const uint8_t mask = [self resizeEdgeAt:pt];
    const bool L = (mask & uint8_t(ResizeEdge::Left)) != 0;
    const bool R = (mask & uint8_t(ResizeEdge::Right)) != 0;
    const bool T = (mask & uint8_t(ResizeEdge::Top)) != 0;
    const bool B = (mask & uint8_t(ResizeEdge::Bottom)) != 0;
    if ((L || R) && !(T || B)) {
        [NSCursor.resizeLeftRightCursor set];
    } else if ((T || B) && !(L || R)) {
        [NSCursor.resizeUpDownCursor set];
    } else if ((L && T) || (R && B) || (R && T) || (L && B)) {
        [NSCursor.crosshairCursor set];
    } else {
        [NSCursor.arrowCursor set];
    }
}

- (void)mouseEntered:(NSEvent*)event {
    if (!self.owner) return;
    const auto pt = [self localPointFromEvent:event];
    lg::InputEvent e = lg::InputEvent::signal(lg::InputEvent::MouseMove);
    e.x = pt.x; e.y = pt.y;
    self.owner->overlay.input(e);
    self.owner->needsRender = true;
    self.owner->startTimerIfNeeded();
    [self updateCursorForPoint:pt];
}

- (void)mouseMoved:(NSEvent*)event {
    if (!self.owner) return;
    const auto pt = [self localPointFromEvent:event];
    lg::InputEvent e = lg::InputEvent::signal(lg::InputEvent::MouseMove);
    e.x = pt.x; e.y = pt.y;
    self.owner->overlay.input(e);
    self.owner->needsRender = true;
    self.owner->startTimerIfNeeded();
    [self updateCursorForPoint:pt];
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    if (!self.owner || _draggingWindow || _resizeMask != 0) return;
    self.owner->overlay.input(lg::InputEvent::signal(lg::InputEvent::PointerLeave));
    self.owner->needsRender = true;
    self.owner->startTimerIfNeeded();
    [NSCursor.arrowCursor set];
}

- (void)mouseDown:(NSEvent*)event {
    using namespace safarium;
    if (!self.owner) return;
    self.owner->frameAnimActive = false;

    const auto pt = [self localPointFromEvent:event];
    const NSPoint screenPt = [self.window convertPointToScreen:event.locationInWindow];

    if (self.owner->tuckSide != PipTuckSide::None) {
        _draggingTucked = YES;
        _movedDuringTuckDrag = NO;
        _dragStartScreen = screenPt;
        _dragStartFrame = self.window.frame;
        lg::InputEvent e = lg::InputEvent::signal(lg::InputEvent::MouseDown);
        e.x = pt.x; e.y = pt.y;
        self.owner->overlay.input(e);
        self.owner->needsRender = true;
        self.owner->startTimerIfNeeded();
        return;
    }

    // 1. Check interactive Glass Prism HUD controls first
    lg::InputEvent down = lg::InputEvent::signal(lg::InputEvent::MouseDown);
    down.x = pt.x; down.y = pt.y; down.clickCount = int(event.clickCount);
    if (self.owner->overlay.input(down)) {
        self.owner->needsRender = true;
        self.owner->startTimerIfNeeded();
        return;
    }

    // 2. Check outer border resize
    _resizeMask = [self resizeEdgeAt:pt];
    _dragStartScreen = screenPt;
    _dragStartFrame = self.window.frame;
    if (_resizeMask != 0) {
        return;
    }

    // 3. Double-click on bare video toggles Play/Pause
    if (event.clickCount == 2) {
        if (self.owner->callbacks.onTogglePlay) self.owner->callbacks.onTogglePlay();
        self.owner->overlay.revealControls(2.0);
        self.owner->needsRender = true;
        self.owner->startTimerIfNeeded();
        return;
    }

    // 4. Otherwise start smooth window drag
    _draggingWindow = YES;
}

- (void)mouseDragged:(NSEvent*)event {
    using namespace safarium;
    if (!self.owner) return;

    const NSPoint screenPt = [self.window convertPointToScreen:event.locationInWindow];
    const CGFloat dx = screenPt.x - _dragStartScreen.x;
    const CGFloat dy = screenPt.y - _dragStartScreen.y;

    if (_draggingTucked) {
        if (std::hypot(dx, dy) > 6.0) _movedDuringTuckDrag = YES;
        // Pulling inward by >= 18pt untucks immediately
        const bool pulledIn = (self.owner->tuckSide == PipTuckSide::Right && dx < -18.0) ||
                              (self.owner->tuckSide == PipTuckSide::Left && dx > 18.0);
        if (pulledIn) {
            _draggingTucked = NO;
            self.owner->untuck(true);
            return;
        }
        // Slide tucked tab vertically along screen edge
        NSScreen* scr = screenForPoint(screenPt, self.window.screen);
        const NSRect vis = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1440, 900);
        const CGFloat minY = NSMinY(vis) + kScreenMargin;
        const CGFloat maxY = std::max(minY, NSMaxY(vis) - kScreenMargin - NSHeight(_dragStartFrame));
        NSRect next = _dragStartFrame;
        next.origin.y = std::round(std::clamp(NSMinY(_dragStartFrame) + dy, minY, maxY));
        [self.window setFrame:next display:NO animate:NO];
        return;
    }

    if (_draggingWindow) {
        NSRect next = _dragStartFrame;
        next.origin.x = std::round(NSMinX(_dragStartFrame) + dx);
        next.origin.y = std::round(NSMinY(_dragStartFrame) + dy);
        [self.window setFrame:next display:NO animate:NO];
        return;
    }

    if (_resizeMask != 0) {
        const CGFloat aspect = CGFloat(self.owner->state.aspectRatio());
        NSScreen* scr = self.window.screen ?: NSScreen.mainScreen;
        const CGFloat maxW = scr ? std::floor(NSWidth(scr.visibleFrame) * 0.68) : 960.0;
        const bool L = (_resizeMask & uint8_t(ResizeEdge::Left)) != 0;
        const bool R = (_resizeMask & uint8_t(ResizeEdge::Right)) != 0;
        const bool T = (_resizeMask & uint8_t(ResizeEdge::Top)) != 0;
        const bool B = (_resizeMask & uint8_t(ResizeEdge::Bottom)) != 0;

        CGFloat newW = NSWidth(_dragStartFrame);
        if (R) newW = NSWidth(_dragStartFrame) + dx;
        else if (L) newW = NSWidth(_dragStartFrame) - dx;
        else if (T) newW = (NSHeight(_dragStartFrame) + dy) * aspect;
        else if (B) newW = (NSHeight(_dragStartFrame) - dy) * aspect;

        if ((L || R) && (T || B)) {
            const CGFloat wFromY = (T ? (NSHeight(_dragStartFrame) + dy) : (NSHeight(_dragStartFrame) - dy)) * aspect;
            if (std::abs(wFromY - NSWidth(_dragStartFrame)) > std::abs(newW - NSWidth(_dragStartFrame))) {
                newW = wFromY;
            }
        }

        newW = std::round(std::clamp(newW, kMinWidth, std::max(kMinWidth, maxW)));
        const CGFloat newH = std::round(newW / aspect);

        // Anchor opposite corner/edge smoothly
        CGFloat newX = NSMinX(_dragStartFrame);
        CGFloat newY = NSMinY(_dragStartFrame);
        if (L) newX = NSMaxX(_dragStartFrame) - newW;
        else if (!R) newX = NSMidX(_dragStartFrame) - newW * 0.5;
        if (B) newY = NSMaxY(_dragStartFrame) - newH;
        else if (!T) newY = NSMidY(_dragStartFrame) - newH * 0.5;

        [self.window setFrame:NSMakeRect(std::round(newX), std::round(newY), newW, newH) display:NO animate:NO];
        [self.window invalidateShadow];
        self.owner->notifyPreferredSize(false);
        return;
    }

    // Otherwise route to HUD overlay (scrubber drag / button press tracking)
    const auto pt = [self localPointFromEvent:event];
    lg::InputEvent move = lg::InputEvent::signal(lg::InputEvent::MouseMove);
    move.x = pt.x; move.y = pt.y;
    if (self.owner->overlay.input(move)) {
        self.owner->needsRender = true;
        self.owner->startTimerIfNeeded();
    }
}

- (void)mouseUp:(NSEvent*)event {
    using namespace safarium;
    if (!self.owner) return;

    const auto pt = [self localPointFromEvent:event];

    if (_draggingTucked) {
        _draggingTucked = NO;
        if (!_movedDuringTuckDrag) {
            lg::InputEvent up = lg::InputEvent::signal(lg::InputEvent::MouseUp);
            up.x = pt.x; up.y = pt.y;
            self.owner->overlay.input(up);
        } else {
            self.owner->overlay.input(lg::InputEvent::signal(lg::InputEvent::Cancel));
        }
        self.owner->needsRender = true;
        self.owner->startTimerIfNeeded();
        return;
    }

    if (_draggingWindow) {
        _draggingWindow = NO;
        const NSRect cur = self.window.frame;
        const NSPoint mid = NSMakePoint(NSMidX(cur), NSMidY(cur));
        NSScreen* scr = screenForPoint(mid, self.window.screen);
        const NSRect full = scr ? scr.frame : NSMakeRect(0, 0, 1440, 900);
        const CGFloat tuckThreshold = NSWidth(cur) * 0.35;

        if (NSMaxX(cur) - NSMaxX(full) > tuckThreshold) {
            self.owner->applyTuck(PipTuckSide::Right, scr, true);
        } else if (NSMinX(full) - NSMinX(cur) > tuckThreshold) {
            self.owner->applyTuck(PipTuckSide::Left, scr, true);
        } else {
            const bool cmdHeld = (event.modifierFlags & NSEventModifierFlagCommand) != 0;
            const NSRect target = cmdHeld ? clampToVisibleFrame(cur, scr) : snapToNearestCorner(cur, scr);
            const NSRect vis = scr ? scr.visibleFrame : full;
            self.owner->hasPreferredCorner = true;
            self.owner->preferRight = NSMidX(target) >= NSMidX(vis);
            self.owner->preferTop = NSMidY(target) >= NSMidY(vis);
            self.owner->startFrameAnimation(target, kSnapAnimDuration);
        }
        return;
    }

    if (_resizeMask != 0) {
        _resizeMask = 0;
        NSScreen* scr = self.window.screen ?: NSScreen.mainScreen;
        const NSRect cur = self.window.frame;
        const NSRect clamped = clampToVisibleFrame(cur, scr);
        if (!NSEqualRects(cur, clamped)) {
            self.owner->startFrameAnimation(clamped, 0.18);
        }
        self.owner->notifyPreferredSize(true);
        return;
    }

    lg::InputEvent up = lg::InputEvent::signal(lg::InputEvent::MouseUp);
    up.x = pt.x; up.y = pt.y;
    if (self.owner->overlay.input(up)) {
        self.owner->needsRender = true;
        self.owner->startTimerIfNeeded();
    }
    [self updateCursorForPoint:pt];
}

@end

namespace safarium {

void PipMacState::ensureWindow() {
    if (panel) return;

    const NSRect initial = NSMakeRect(100, 100, kDefaultWidth, std::round(kDefaultWidth * 9.0 / 16.0));
    panel = [[SXPipPanel alloc] initWithContentRect:initial
                                          styleMask:(NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel)
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    panel.owner = this;
    panel.floatingPanel = YES;
    panel.becomesKeyOnlyIfNeeded = YES;
    panel.hidesOnDeactivate = NO;
    panel.level = NSFloatingWindowLevel;
    panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                               NSWindowCollectionBehaviorFullScreenAuxiliary |
                               NSWindowCollectionBehaviorStationary;
    panel.opaque = NO;
    panel.backgroundColor = NSColor.clearColor;
    panel.hasShadow = YES;
    panel.movableByWindowBackground = NO;
    panel.acceptsMouseMovedEvents = YES;
    panel.excludedFromWindowsMenu = YES;
    panel.releasedWhenClosed = NO;

    metalView = [[SXPipMetalView alloc] initWithFrame:NSMakeRect(0, 0, NSWidth(initial), NSHeight(initial))];
    metalView.owner = this;
    metalView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    panel.contentView = metalView;

    currentScale = float(panel.backingScaleFactor > 0.0 ? panel.backingScaleFactor : 2.0);
    CAMetalLayer* layer = (CAMetalLayer*)metalView.layer;
    layer.contentsScale = currentScale;
    rendererReady = renderer.init((__bridge void*)layer, currentScale);
    if (rendererReady) {
        resizeRendererToView();
    }
    configureLayerCorner();

    overlay.onClose = [this] {
        if (callbacks.onUserClose) callbacks.onUserClose();
    };
    overlay.onReturnToTab = [this] {
        if (callbacks.onUserReturnToTab) callbacks.onUserReturnToTab();
    };
    overlay.onTogglePlay = [this] {
        if (callbacks.onTogglePlay) callbacks.onTogglePlay();
    };
    overlay.onSeekRelative = [this](double d) {
        if (callbacks.onSeekRelative) callbacks.onSeekRelative(d);
    };
    overlay.onSeekAbsolute = [this](double t) {
        if (callbacks.onSeekAbsolute) callbacks.onSeekAbsolute(t);
    };
    overlay.onUntuck = [this] {
        untuck(true);
    };
}

void PipMacState::configureLayerCorner() {
    if (!metalView || !metalView.layer) return;
    CAMetalLayer* layer = (CAMetalLayer*)metalView.layer;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (tuckSide != PipTuckSide::None) {
        layer.cornerRadius = 0.0;
        layer.masksToBounds = NO;
    } else {
        const auto l = PipHudLayout::compute(overlay.bounds(), state.liveStream);
        layer.cornerRadius = l.cornerRadius;
        layer.cornerCurve = kCACornerCurveContinuous;
        layer.masksToBounds = YES;
    }
    [CATransaction commit];
    if (panel) [panel invalidateShadow];
}

void PipMacState::resizeRendererToView() {
    if (!metalView || !rendererReady) return;
    const NSSize sz = metalView.bounds.size;
    if (sz.width < 2.0 || sz.height < 2.0) return;
    const float scale = float(panel.backingScaleFactor > 0.0 ? panel.backingScaleFactor : 2.0);
    currentScale = scale;
    CAMetalLayer* layer = (CAMetalLayer*)metalView.layer;
    layer.contentsScale = scale;
    const int pw = std::max(2, int(std::lround(sz.width * scale)));
    const int ph = std::max(2, int(std::lround(sz.height * scale)));
    renderer.resize(pw, ph, scale);
    overlay.setBounds({0.f, 0.f, float(sz.width), float(sz.height)});
}

void PipMacState::startTimerIfNeeded() {
    if (timer || !isOpen) return;
    lastTickTime = CACurrentMediaTime();
    NSScreen* scr = panel ? (panel.screen ?: NSScreen.mainScreen) : NSScreen.mainScreen;
    const double hz = (scr && scr.maximumFramesPerSecond > 0) ? double(scr.maximumFramesPerSecond) : 60.0;
    const double interval = 1.0 / std::clamp(hz, 30.0, 120.0);
    PipMacState* self = this;
    timer = [NSTimer scheduledTimerWithTimeInterval:interval repeats:YES block:^(NSTimer*) {
        self->tick();
    }];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
}

void PipMacState::stopTimer() {
    if (timer) {
        [timer invalidate];
        timer = nil;
    }
}

void PipMacState::startFrameAnimation(NSRect target, double duration, std::function<void()> done) {
    if (!panel) return;
    if (duration <= 0.001 || overlay.reducedMotion) {
        frameAnimActive = false;
        [panel setFrame:target display:NO animate:NO];
        [panel invalidateShadow];
        if (done) done();
        return;
    }
    animStartFrame = panel.frame;
    animEndFrame = target;
    animStartTime = CACurrentMediaTime();
    animDuration = duration;
    animCompletion = std::move(done);
    frameAnimActive = true;
    startTimerIfNeeded();
}

void PipMacState::startAlphaAnimation(float from, float to, double duration, std::function<void()> done) {
    if (!panel) return;
    if (duration <= 0.001 || overlay.reducedMotion) {
        alphaAnimActive = false;
        panel.alphaValue = to;
        if (done) done();
        return;
    }
    alphaStart = from;
    alphaEnd = to;
    alphaStartTime = CACurrentMediaTime();
    alphaDuration = duration;
    alphaCompletion = std::move(done);
    panel.alphaValue = from;
    alphaAnimActive = true;
    startTimerIfNeeded();
}

void PipMacState::notifyPreferredSize(bool force) {
    if (!callbacks.onPreferredFrameSizeChanged || !metalView || tuckSide != PipTuckSide::None) return;
    const double now = CACurrentMediaTime();
    if (!force && (now - lastResizeNotifyTime) < 0.15) return;
    const NSSize sz = metalView.bounds.size;
    // Cap capture texture cleanly at 1280px wide to keep 60fps smooth with zero GPU stall.
    const float rawW = float(sz.width) * currentScale;
    const float rawH = float(sz.height) * currentScale;
    const float capScale = rawW > 1280.f ? (1280.f / rawW) : 1.f;
    const int pw = std::max(160, (int(std::lround(rawW * capScale)) + 1) & ~1);
    const int ph = std::max(90,  (int(std::lround(rawH * capScale)) + 1) & ~1);
    if (!force && std::abs(pw - lastNotifiedPixelW) < 16 && std::abs(ph - lastNotifiedPixelH) < 16) return;
    lastNotifiedPixelW = pw;
    lastNotifiedPixelH = ph;
    lastResizeNotifyTime = now;
    callbacks.onPreferredFrameSizeChanged(pw, ph);
}

void PipMacState::applyTuck(PipTuckSide side, NSScreen* screen, bool animate) {
    if (!panel || side == PipTuckSide::None) return;
    if (tuckSide == PipTuckSide::None) {
        preTuckFrame = clampToVisibleFrame(panel.frame, screen);
    }
    const NSRect tucked = tuckedRectFor(screen, side, NSMidY(panel.frame));
    tuckSide = side;
    overlay.setTuckSide(side);
    configureLayerCorner();
    needsRender = true;
    startFrameAnimation(tucked, animate ? 0.22 : 0.0, [this] {
        configureLayerCorner();
        needsRender = true;
        renderNow(true);
    });
}

void PipMacState::untuck(bool animate) {
    if (!panel || tuckSide == PipTuckSide::None) return;
    NSScreen* scr = panel.screen ?: NSScreen.mainScreen;
    NSRect restore = preTuckFrame;
    if (NSWidth(restore) < kMinWidth || NSHeight(restore) < 100.0) {
        const CGFloat w = kDefaultWidth;
        const CGFloat h = std::round(w / CGFloat(state.aspectRatio()));
        restore = NSMakeRect(0, 0, w, h);
    }
    const NSRect vis = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    const CGFloat x = (tuckSide == PipTuckSide::Left)
        ? (NSMinX(vis) + kScreenMargin)
        : std::max(NSMinX(vis) + kScreenMargin, NSMaxX(vis) - kScreenMargin - NSWidth(restore));
    const CGFloat y = std::clamp(NSMidY(panel.frame) - NSHeight(restore) * 0.5,
                                 NSMinY(vis) + kScreenMargin,
                                 std::max(NSMinY(vis) + kScreenMargin, NSMaxY(vis) - kScreenMargin - NSHeight(restore)));
    restore.origin = NSMakePoint(std::round(x), std::round(y));

    tuckSide = PipTuckSide::None;
    overlay.setTuckSide(PipTuckSide::None);
    configureLayerCorner();
    needsRender = true;
    startFrameAnimation(restore, animate ? 0.22 : 0.0, [this] {
        configureLayerCorner();
        notifyPreferredSize(true);
        needsRender = true;
        renderNow(true);
    });
}

void PipMacState::updateAspectForFrame() {
    if (!panel || tuckSide != PipTuckSide::None) return;
    const NSRect cur = panel.frame;
    const CGFloat aspect = CGFloat(state.aspectRatio());
    const CGFloat idealH = std::round(NSWidth(cur) / aspect);
    if (std::abs(idealH - NSHeight(cur)) <= 2.0) return;
    NSScreen* scr = panel.screen ?: NSScreen.mainScreen;
    NSRect next = NSMakeRect(NSMinX(cur), NSMaxY(cur) - idealH, NSWidth(cur), idealH);
    next = clampToVisibleFrame(next, scr);
    [panel setFrame:next display:NO animate:NO];
    [panel invalidateShadow];
    notifyPreferredSize(true);
}

void PipMacState::tick() {
    if (!isOpen) {
        stopTimer();
        return;
    }
    const double now = CACurrentMediaTime();
    const float dt = float(std::clamp(now - lastTickTime, 0.0, 0.05));
    lastTickTime = now;

    if (frameAnimActive && panel) {
        const CGFloat t = CGFloat((now - animStartTime) / std::max(0.001, animDuration));
        const CGFloat e = easeOutCubic(t);
        NSRect f;
        f.origin.x = std::round(animStartFrame.origin.x + (animEndFrame.origin.x - animStartFrame.origin.x) * e);
        f.origin.y = std::round(animStartFrame.origin.y + (animEndFrame.origin.y - animStartFrame.origin.y) * e);
        f.size.width  = std::round(animStartFrame.size.width  + (animEndFrame.size.width  - animStartFrame.size.width) * e);
        f.size.height = std::round(animStartFrame.size.height + (animEndFrame.size.height - animStartFrame.size.height) * e);
        [panel setFrame:f display:NO animate:NO];
        needsRender = true;
        if (t >= 1.0) {
            frameAnimActive = false;
            [panel setFrame:animEndFrame display:NO animate:NO];
            [panel invalidateShadow];
            auto cb = std::move(animCompletion);
            animCompletion = {};
            if (cb) cb();
        }
    }

    if (alphaAnimActive && panel) {
        const float t = float(std::clamp((now - alphaStartTime) / std::max(0.001, alphaDuration), 0.0, 1.0));
        panel.alphaValue = alphaStart + (alphaEnd - alphaStart) * float(easeOutCubic(t));
        if (t >= 1.0f) {
            alphaAnimActive = false;
            panel.alphaValue = alphaEnd;
            auto cb = std::move(alphaCompletion);
            alphaCompletion = {};
            if (cb) cb();
            if (!isOpen) return;
        }
    }

    const bool wasAnimating = overlay.isAnimating();
    overlay.tick(dt);
    if (wasAnimating || overlay.isAnimating()) {
        needsRender = true;
    }

    if (needsRender) {
        renderNow(false);
    }

    if (!frameAnimActive && !alphaAnimActive && !overlay.isAnimating() && !needsRender && !renderer.hasPendingCapture()) {
        stopTimer();
    }
}

void PipMacState::renderNow(bool immediate) {
    if (!rendererReady || !metalView || !panel) return;
    const NSSize sz = metalView.bounds.size;
    if (sz.width < 2.0 || sz.height < 2.0) return;

    const float w = float(sz.width);
    const float h = float(sz.height);
    const lg::Rect bounds{0.f, 0.f, w, h};
    overlay.setBounds(bounds);

    lg::DrawList list;
    list.backdrop.viewportW = w;
    list.backdrop.viewportH = h;
    list.backdrop.darkMode = 1u;
    list.backdrop.style = uint32_t(tuckSide != PipTuckSide::None
                                       ? lg::BackdropStyle::BehindWindowBlur
                                       : lg::BackdropStyle::PureSurface);

    lg::ElementContext ctx{};
    ctx.vpW = w;
    ctx.vpH = h;
    ctx.darkMode = true;
    ctx.windowActive = true;
    ctx.retainInactiveGlass = true;
    ctx.displayHeadroom = float(panel.screen ? panel.screen.maximumExtendedDynamicRangeColorComponentValue : 1.0);
    if (ctx.displayHeadroom < 1.f) ctx.displayHeadroom = 1.f;
    ctx.time = float(CACurrentMediaTime());

    if (tuckSide == PipTuckSide::None) {
        // Solid black base behind video before the first frame arrives
        list.backdropRects.push_back(lg::makeRectCmd(ctx, bounds, 0.f, lg::Vec4::rgba(0.f, 0.f, 0.f, 1.f)));
        if (videoImage) {
            lg::ImageStyle style{};
            style.layer = lg::ImageLayer::Backdrop;
            style.scale = lg::ImageScale::Fill;
            style.opacity = 1.f;
            list.drawImage(videoImage, bounds, style);
        }
    }

    overlay.draw(ctx, list);

    needsRender = false;
    if (immediate) {
        renderer.renderImmediate(list, false);
    } else {
        renderer.render(list);
    }
}

void PipMacState::finalizeClose() {
    stopTimer();
    frameAnimActive = false;
    alphaAnimActive = false;
    closing = false;
    isOpen = false;
    tuckSide = PipTuckSide::None;
    overlay.setTuckSide(PipTuckSide::None);
    videoImage = {};
    texturePool.clear();
    if (panel) {
        [panel orderOut:nil];
        panel.alphaValue = 1.0;
    }
    if (callbacks.onWindowDidClose) callbacks.onWindowDidClose();
}

// MARK: - Public PipWindowController API

PipWindowController::PipWindowController(PipHostCallbacks callbacks)
    : impl_(std::make_unique<Impl>()) {
    impl_->callbacks = std::move(callbacks);
}

PipWindowController::~PipWindowController() {
    if (!impl_) return;
    impl_->stopTimer();
    if (impl_->panel) {
        impl_->panel.owner = nil;
        if (impl_->metalView) impl_->metalView.owner = nil;
        [impl_->panel orderOut:nil];
        [impl_->panel close];
        impl_->panel = nil;
        impl_->metalView = nil;
    }
    impl_->texturePool.clear();
}

void PipWindowController::open(const PipPlaybackState& initialState, uintptr_t ownerWindowHandle) {
    auto* self = impl_.get();
    dispatch_block_t work = ^{
        self->closing = false;
        self->frameAnimActive = false;
        self->alphaAnimActive = false;
        self->state = initialState;
        self->overlay.reducedMotion = NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
        self->overlay.setPlaybackState(initialState);
        self->tuckSide = PipTuckSide::None;
        self->overlay.setTuckSide(PipTuckSide::None);

        self->ensureWindow();

        NSScreen* scr = screenForWindowNumber(ownerWindowHandle);
        const NSRect vis = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1440, 900);
        const CGFloat aspect = CGFloat(initialState.aspectRatio());
        const CGFloat maxW = std::floor(NSWidth(vis) * 0.42);
        const CGFloat w = std::round(std::clamp(kDefaultWidth, kMinWidth, std::max(kMinWidth, maxW)));
        const CGFloat h = std::round(w / aspect);

        const CGFloat x = self->preferRight
            ? std::max(NSMinX(vis) + kScreenMargin, NSMaxX(vis) - kScreenMargin - w)
            : (NSMinX(vis) + kScreenMargin);
        const CGFloat y = self->preferTop
            ? std::max(NSMinY(vis) + kScreenMargin, NSMaxY(vis) - kScreenMargin - h)
            : (NSMinY(vis) + kScreenMargin);
        const NSRect target = NSMakeRect(std::round(x), std::round(y), w, h);

        [self->panel setFrame:target display:NO animate:NO];
        self->resizeRendererToView();
        self->configureLayerCorner();
        self->overlay.revealControls(2.6);
        self->isOpen = true;
        self->needsRender = true;
        self->renderNow(true);

        [self->panel orderFrontRegardless];
        self->startAlphaAnimation(0.f, 1.f, 0.16);
        self->notifyPreferredSize(true);
        self->startTimerIfNeeded();
    };
    if (NSThread.isMainThread) work();
    else dispatch_async(dispatch_get_main_queue(), work);
}

void PipWindowController::close(bool animate) {
    auto* self = impl_.get();
    dispatch_block_t work = ^{
        if (!self->isOpen || self->closing) return;
        self->closing = true;
        if (!animate || !self->panel || self->overlay.reducedMotion) {
            self->finalizeClose();
            return;
        }
        self->startAlphaAnimation(float(self->panel.alphaValue), 0.f, 0.15, [self] {
            self->finalizeClose();
        });
    };
    if (NSThread.isMainThread) work();
    else dispatch_async(dispatch_get_main_queue(), work);
}

bool PipWindowController::isOpen() const {
    return impl_ && impl_->isOpen && !impl_->closing;
}

void PipWindowController::updatePlaybackState(const PipPlaybackState& state) {
    auto* self = impl_.get();
    dispatch_block_t work = ^{
        const float oldAspect = self->state.aspectRatio();
        self->state = state;
        self->overlay.setPlaybackState(state);
        if (self->isOpen) {
            if (std::abs(state.aspectRatio() - oldAspect) > 0.03f) {
                self->updateAspectForFrame();
            }
            self->needsRender = true;
            self->startTimerIfNeeded();
        }
    };
    if (NSThread.isMainThread) work();
    else dispatch_async(dispatch_get_main_queue(), work);
}

void PipWindowController::submitFrame(const PipVideoFrame& frame) {
    if (!frame.pixels || frame.width <= 0 || frame.height <= 0) return;
    auto* self = impl_.get();
    if (NSThread.isMainThread) {
        if (!self->isOpen) return;
        if (auto surf = self->texturePool.upload(frame.pixels, frame.width, frame.height, frame.bgra)) {
            self->videoImage.updateNativeSurface(frame.width, frame.height, std::move(surf));
            self->needsRender = true;
            self->startTimerIfNeeded();
        }
    } else {
        const size_t bytes = size_t(frame.width) * size_t(frame.height) * 4u;
        auto copy = std::make_shared<std::vector<uint8_t>>(frame.pixels, frame.pixels + bytes);
        const int w = frame.width, h = frame.height;
        const bool bgra = frame.bgra;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!self->isOpen) return;
            if (auto surf = self->texturePool.upload(copy->data(), w, h, bgra)) {
                self->videoImage.updateNativeSurface(w, h, std::move(surf));
                self->needsRender = true;
                self->startTimerIfNeeded();
            }
        });
    }
}

void PipWindowController::submitNativeSurface(int width, int height, std::shared_ptr<lg::NativeImageSurface> surface) {
    if (!surface || width <= 0 || height <= 0) return;
    auto* self = impl_.get();
    dispatch_block_t work = ^{
        if (!self->isOpen) return;
        self->videoImage.updateNativeSurface(width, height, surface);
        self->needsRender = true;
        self->startTimerIfNeeded();
    };
    if (NSThread.isMainThread) work();
    else dispatch_async(dispatch_get_main_queue(), work);
}

lg::Rect PipWindowController::windowFrame() const {
    if (!impl_ || !impl_->panel) return {};
    const NSRect f = impl_->panel.frame;
    return {float(f.origin.x), float(f.origin.y), float(f.size.width), float(f.size.height)};
}

PipTuckSide PipWindowController::tuckSide() const {
    return impl_ ? impl_->tuckSide : PipTuckSide::None;
}

void PipWindowController::setTuckSide(PipTuckSide side) {
    auto* self = impl_.get();
    dispatch_block_t work = ^{
        if (!self->isOpen || !self->panel) return;
        if (side == PipTuckSide::None) {
            self->untuck(true);
        } else {
            NSScreen* scr = self->panel.screen ?: NSScreen.mainScreen;
            self->applyTuck(side, scr, true);
        }
    };
    if (NSThread.isMainThread) work();
    else dispatch_async(dispatch_get_main_queue(), work);
}

void PipWindowController::revealControls(double autoHideDelay) {
    auto* self = impl_.get();
    dispatch_block_t work = ^{
        if (!self->isOpen) return;
        self->overlay.revealControls(autoHideDelay);
        self->needsRender = true;
        self->startTimerIfNeeded();
    };
    if (NSThread.isMainThread) work();
    else dispatch_async(dispatch_get_main_queue(), work);
}

bool PipWindowController::captureNextFrameToPNG(const std::string& path) {
    if (!impl_ || !impl_->isOpen || !impl_->rendererReady || path.empty()) return false;
    const bool armed = impl_->renderer.captureNextFrameToPNG(path);
    if (armed) {
        impl_->needsRender = true;
        impl_->renderNow(true);
    }
    return armed;
}

} // namespace safarium
