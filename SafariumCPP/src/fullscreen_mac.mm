#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include "fullscreen_controller.hpp"
#include "cef_surface_mac.hpp"
#include "json_lite.hpp"
#include "video_script.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// MARK: - Helpers (1:1 from SafariShell HTMLVideoFullscreenWindowController.swift)

static inline void SXPreferFullRefreshRate(CAAnimation* anim) {
    if (!anim) return;
    if (@available(macOS 12.0, *)) {
        NSScreen* screen = NSApp.keyWindow.screen ?: NSScreen.mainScreen;
        const float hz = float(screen.maximumFramesPerSecond);
        if (hz > 0) anim.preferredFrameRateRange = CAFrameRateRangeMake(std::min(80.f, hz), hz, hz);
    }
}

static inline BOOL SXFullscreenDebugEnabled(void) {
    static BOOL enabled = NO;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char* env = getenv("SAFARIUM_FS_DEBUG");
        enabled = (env && strcmp(env, "1") == 0);
    });
    return enabled;
}

static inline BOOL SXFullscreenSameSpaceEnabled(void) {
    static BOOL enabled = NO;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char* env = getenv("SAFARIUM_FS_SAME_SPACE");
        enabled = (env && strcmp(env, "1") == 0);
    });
    return enabled;
}

static void SXFsLog(NSString* msg) {
    if (!SXFullscreenDebugEnabled()) return;
    fprintf(stderr, "[vfs %.3f] %s\n", CACurrentMediaTime(), msg.UTF8String ?: "");
}

static inline CGFloat SXRubberBand(CGFloat offset, CGFloat dimension) {
    const CGFloat c = 0.55;
    if (dimension <= 0.0) return 0.0;
    return (1.0 - (1.0 / ((offset * c / dimension) + 1.0))) * dimension;
}

// MARK: - HDR Window Frame Capture (1:1 from HDRWindowFrameCapture)

static void SXCaptureHDRWindowFrame(NSInteger windowNumber,
                                    NSRect windowFrame,
                                    NSRect screenRect,
                                    CGFloat scale,
                                    NSTimeInterval timeout,
                                    void (^completion)(CGImageRef _Nullable image)) {
    if (windowNumber <= 0 || screenRect.size.width <= 4 || screenRect.size.height <= 4 ||
        !CGPreflightScreenCaptureAccess()) {
        completion(NULL);
        return;
    }
    if (@available(macOS 14.0, *)) {
        const CGWindowID targetID = (CGWindowID)windowNumber;
        const CGFloat localX = fmax(0.0, screenRect.origin.x - windowFrame.origin.x);
        const CGFloat localTopY = fmax(0.0, NSMaxY(windowFrame) - NSMaxY(screenRect));
        const CGFloat cropW = fmin(screenRect.size.width, fmax(1.0, windowFrame.size.width - localX));
        const CGFloat cropH = fmin(screenRect.size.height, fmax(1.0, windowFrame.size.height - localTopY));
        if (cropW <= 4 || cropH <= 4) {
            completion(NULL);
            return;
        }
        const CGRect scSourceRect = CGRectMake(localX, localTopY, cropW, cropH);
        const CGFloat maxW = 2560.0;
        const CGFloat effScale = fmin(fmax(1.0, scale), maxW / cropW);

        NSLock* lock = [[NSLock alloc] init];
        __block BOOL finished = NO;
        void (^finishOnce)(CGImageRef _Nullable) = ^(CGImageRef _Nullable img) {
            [lock lock];
            if (finished) {
                [lock unlock];
                return;
            }
            finished = YES;
            [lock unlock];
            if (img) CGImageRetain(img);
            dispatch_async(dispatch_get_main_queue(), ^{
                completion(img);
                if (img) CGImageRelease(img);
            });
        };

        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeout * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            finishOnce(NULL);
        });

        [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                   onScreenWindowsOnly:YES
                                                     completionHandler:^(SCShareableContent* _Nullable content, NSError* _Nullable error) {
            if (error || !content) {
                finishOnce(NULL);
                return;
            }
            SCWindow* scWin = nil;
            for (SCWindow* w in content.windows) {
                if (w.windowID == targetID) { scWin = w; break; }
            }
            if (!scWin) {
                finishOnce(NULL);
                return;
            }
            const CGFloat maxX = fmax(0.0, scWin.frame.size.width - scSourceRect.origin.x);
            const CGFloat maxY = fmax(0.0, scWin.frame.size.height - scSourceRect.origin.y);
            const CGRect clamped = CGRectMake(scSourceRect.origin.x, scSourceRect.origin.y,
                                              fmin(scSourceRect.size.width, maxX),
                                              fmin(scSourceRect.size.height, maxY));
            if (clamped.size.width <= 4 || clamped.size.height <= 4) {
                finishOnce(NULL);
                return;
            }
            SCContentFilter* filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:scWin];
            SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
            // Crop in window pixels, independent of the display's menu bar and safe area.
            const CGSize size = scWin.frame.size;
            const CGFloat ratio = fmin(effScale, maxW / size.width);
            cfg.ignoreShadowsSingleWindow = YES;
            cfg.ignoreGlobalClipSingleWindow = YES;
            cfg.width = lround(size.width * ratio);
            cfg.height = lround(size.height * ratio);
            cfg.scalesToFit = YES;
            cfg.showsCursor = NO;
#if defined(__MAC_15_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_15_0
            if (@available(macOS 15.0, *)) {
                cfg.captureDynamicRange = SCCaptureDynamicRangeHDRLocalDisplay;
            }
#endif
            [SCScreenshotManager captureImageWithFilter:filter
                                          configuration:cfg
                                      completionHandler:^(CGImageRef _Nullable sampleImage, NSError* _Nullable err) {
                if (err || !sampleImage) {
                    finishOnce(NULL);
                    return;
                }
                const CGFloat sx = CGImageGetWidth(sampleImage) / size.width;
                const CGFloat sy = CGImageGetHeight(sampleImage) / size.height;
                const CGRect pixels = CGRectApplyAffineTransform(clamped, CGAffineTransformMakeScale(sx, sy));
                CGImageRef picture = CGImageCreateWithImageInRect(sampleImage, pixels);
                finishOnce(picture);
                if (picture) CGImageRelease(picture);
            }];
        }];
    } else {
        completion(NULL);
    }
}

// MARK: - Zero-Permission BGRA Frame Crop & DataURL Decode

static CGImageRef _Nullable SXCropBGRAToCGImage(const uint8_t* bgra,
                                                int pw,
                                                int ph,
                                                CGSize logicalHostSize,
                                                NSRect localAppKitRect) CF_RETURNS_RETAINED {
    if (!bgra || pw <= 4 || ph <= 4 || logicalHostSize.width <= 4 || logicalHostSize.height <= 4) return NULL;
    const CGFloat sx = (CGFloat)pw / logicalHostSize.width;
    const CGFloat sy = (CGFloat)ph / logicalHostSize.height;
    const int rawX = (int)llround(localAppKitRect.origin.x * sx);
    const int rawY = (int)llround((logicalHostSize.height - NSMaxY(localAppKitRect)) * sy);
    const int rawW = (int)llround(localAppKitRect.size.width * sx);
    const int rawH = (int)llround(localAppKitRect.size.height * sy);
    const int px = std::clamp(rawX, 0, pw - 1);
    const int py = std::clamp(rawY, 0, ph - 1);
    const int cw = std::clamp(rawW, 0, pw - px);
    const int ch = std::clamp(rawH, 0, ph - py);
    if (cw <= 4 || ch <= 4) return NULL;

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    const CGBitmapInfo bitmapInfo = (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst;
    CGContextRef ctx = CGBitmapContextCreate(NULL, (size_t)cw, (size_t)ch, 8, (size_t)cw * 4, cs, bitmapInfo);
    CGColorSpaceRelease(cs);
    if (!ctx) return NULL;

    uint8_t* dst = (uint8_t*)CGBitmapContextGetData(ctx);
    const size_t srcBpr = (size_t)pw * 4;
    const size_t dstBpr = (size_t)cw * 4;
    for (int row = 0; row < ch; ++row) {
        memcpy(dst + (size_t)row * dstBpr, bgra + (size_t)(py + row) * srcBpr + (size_t)px * 4, dstBpr);
    }
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return img;
}

static CGImageRef _Nullable SXMakeFullCGImageFromBGRA(const uint8_t* bgra, int pw, int ph) CF_RETURNS_RETAINED {
    if (!bgra || pw <= 2 || ph <= 2) return NULL;
    return SXCropBGRAToCGImage(bgra, pw, ph, CGSizeMake(pw, ph), NSMakeRect(0, 0, pw, ph));
}

static CGImageRef _Nullable SXCropIOSurfaceToCGImage(IOSurfaceRef _Nullable surface,
                                                     CGSize logicalHostSize,
                                                     NSRect localAppKitRect) CF_RETURNS_RETAINED {
    if (!surface || logicalHostSize.width <= 4 || logicalHostSize.height <= 4) return NULL;
    const int pw = (int)IOSurfaceGetWidth(surface);
    const int ph = (int)IOSurfaceGetHeight(surface);
    if (pw <= 4 || ph <= 4 || IOSurfaceGetBytesPerElement(surface) != 4) return NULL;
    const CGFloat sx = (CGFloat)pw / logicalHostSize.width;
    const CGFloat sy = (CGFloat)ph / logicalHostSize.height;
    const int rawX = (int)llround(localAppKitRect.origin.x * sx);
    const int rawY = (int)llround((logicalHostSize.height - NSMaxY(localAppKitRect)) * sy);
    const int rawW = (int)llround(localAppKitRect.size.width * sx);
    const int rawH = (int)llround(localAppKitRect.size.height * sy);
    const int px = std::clamp(rawX, 0, pw - 1);
    const int py = std::clamp(rawY, 0, ph - 1);
    const int cw = std::clamp(rawW, 0, pw - px);
    const int ch = std::clamp(rawH, 0, ph - py);
    if (cw <= 4 || ch <= 4) return NULL;
    if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return NULL;

    CGColorSpaceRef cs = NULL;
    CFTypeRef csProp = IOSurfaceCopyValue(surface, kIOSurfaceColorSpace);
    if (csProp) {
        cs = CGColorSpaceCreateWithPropertyList(csProp);
        CFRelease(csProp);
    }
    if (!cs) cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) cs = CGColorSpaceCreateDeviceRGB();

    const CGBitmapInfo bitmapInfo = (CGBitmapInfo)kCGBitmapByteOrder32Little |
                                    (CGBitmapInfo)kCGImageAlphaPremultipliedFirst;
    CGContextRef ctx = CGBitmapContextCreate(NULL, (size_t)cw, (size_t)ch, 8, (size_t)cw * 4, cs, bitmapInfo);
    CGColorSpaceRelease(cs);
    if (!ctx) {
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
        return NULL;
    }
    const uint8_t* base = (const uint8_t*)IOSurfaceGetBaseAddress(surface);
    const size_t srcBpr = IOSurfaceGetBytesPerRow(surface);
    uint8_t* dst = (uint8_t*)CGBitmapContextGetData(ctx);
    const size_t dstBpr = (size_t)cw * 4;
    for (int row = 0; row < ch; ++row) {
        memcpy(dst + (size_t)row * dstBpr, base + (size_t)(py + row) * srcBpr + (size_t)px * 4, dstBpr);
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return img;
}

static CGImageRef _Nullable SXDecodeDataURLToCGImage(const std::string& dataUrl) CF_RETURNS_RETAINED {
    if (dataUrl.rfind("data:image/", 0) != 0) return NULL;
    const size_t comma = dataUrl.find(',');
    if (comma == std::string::npos || comma + 1 >= dataUrl.size()) return NULL;
    NSString* b64 = [NSString stringWithUTF8String:dataUrl.c_str() + comma + 1];
    if (!b64.length) return NULL;
    NSData* data = [[NSData alloc] initWithBase64EncodedString:b64 options:NSDataBase64DecodingIgnoreUnknownCharacters];
    if (!data.length) return NULL;
    CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
    if (!src) return NULL;
    NSDictionary* opts = @{ (__bridge NSString*)kCGImageSourceShouldCacheImmediately : @YES };
    CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
    CFRelease(src);
    return img;
}

static BOOL SXFrameLooksUnpainted(const uint8_t* bgra, int w, int h, NSRect videoRect, NSSize hostSize) {
    if (!bgra || w <= 4 || h <= 4 || hostSize.width <= 4 || hostSize.height <= 4) return NO;
    const CGFloat sx = (CGFloat)w / hostSize.width;
    const CGFloat sy = (CGFloat)h / hostSize.height;
    const NSRect r = (videoRect.size.width > 10 && videoRect.size.height > 10)
        ? videoRect
        : NSMakeRect(hostSize.width * 0.25, hostSize.height * 0.3, hostSize.width * 0.5, hostSize.height * 0.4);
    static const CGFloat pts[5] = { 0.2, 0.35, 0.5, 0.65, 0.8 };
    const size_t bpr = (size_t)w * 4;
    for (int iy = 0; iy < 5; ++iy) {
        for (int ix = 0; ix < 5; ++ix) {
            const int px = (int)((r.origin.x + r.size.width * pts[ix]) * sx);
            const int py = (int)((hostSize.height - (r.origin.y + r.size.height * pts[iy])) * sy);
            if (px < 0 || px >= w || py < 0 || py >= h) continue;
            const uint8_t* p = bgra + (size_t)py * bpr + (size_t)px * 4;
            if (p[0] < 245 || p[1] < 245 || p[2] < 245) return NO;
        }
    }
    return YES;
}

// MARK: - Fullscreen Video Zoom (1:1 from FullscreenVideoZoom.swift)

@interface SXFullscreenVideoZoom : NSObject
- (void)attachToTab:(safarium::WebTab* _Nullable)tab;
- (void)resetAnimated:(BOOL)animated;
- (void)handleTouchEvent:(NSEvent*)event;
- (void)endPhysicalGestureIfNeeded;
- (BOOL)handleEvent:(NSEvent*)event inView:(NSView* _Nullable)targetView window:(NSWindow*)window;
@end

@implementation SXFullscreenVideoZoom {
    safarium::WebTab* _tab;
    CGFloat _rawScale;
    CGFloat _scale;
    BOOL _hasLiveTouchEvents;
    NSInteger _touchingFingerCount;
    BOOL _pendingRubberBandRelease;
    BOOL _hasInstalledScriptForCurrentSession;
    CGFloat _lastFX;
    CGFloat _lastFY;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _rawScale = 1.0;
        _scale = 1.0;
        _lastFX = 0.5;
        _lastFY = 0.5;
    }
    return self;
}

- (void)resetState {
    _rawScale = 1.0;
    _scale = 1.0;
}

- (void)attachToTab:(safarium::WebTab* _Nullable)tab {
    if (tab != _tab) {
        [self resetState];
        _hasInstalledScriptForCurrentSession = NO;
    }
    _tab = tab;
}

- (void)sendCall:(NSString*)call ensureScript:(BOOL)ensure {
    if (!_tab || !call.length) return;
    if (ensure || !_hasInstalledScriptForCurrentSession) {
        _hasInstalledScriptForCurrentSession = YES;
        std::string js = "(function(){var Z=(window.__sxVZ&&window.__sxVZ.v3)?window.__sxVZ:(";
        js += safarium::fullscreenScript;
        js += ");if(document.fullscreenElement)Z.";
        js += call.UTF8String;
        js += ";})();";
        _tab->executeJavaScriptInAllFrames(js);
    } else {
        std::string js = "if(window.__sxVZ&&document.fullscreenElement)window.__sxVZ.";
        js += call.UTF8String;
        js += ";";
        _tab->executeJavaScriptInAllFrames(js);
    }
}

- (void)resetAnimated:(BOOL)animated {
    _touchingFingerCount = 0;
    _pendingRubberBandRelease = NO;
    if (!_tab || (_scale == 1.0 && _rawScale == 1.0)) {
        _hasInstalledScriptForCurrentSession = NO;
        return;
    }
    [self resetState];
    [self sendCall:[NSString stringWithFormat:@"z(1,0.5,0.5,%d)", animated ? 1 : 0] ensureScript:NO];
    _hasInstalledScriptForCurrentSession = NO;
}

- (void)handleTouchEvent:(NSEvent*)event {
    if (event.type != NSEventTypeGesture) return;
    NSInteger count = (NSInteger)[event touchesMatchingPhase:NSTouchPhaseTouching inView:nil].count;
    _hasLiveTouchEvents = YES;
    _touchingFingerCount = MAX(0, count);
    if (_touchingFingerCount < 2 && _pendingRubberBandRelease) {
        _pendingRubberBandRelease = NO;
        if (_tab && (_scale < 0.999 || _rawScale < 0.999)) {
            [self resetState];
            [self sendCall:[NSString stringWithFormat:@"z(1,%.5f,%.5f,1)", _lastFX, _lastFY] ensureScript:NO];
        }
    }
}

- (void)endPhysicalGestureIfNeeded {
    _touchingFingerCount = 0;
    _pendingRubberBandRelease = NO;
    if (!_tab || (_scale >= 0.999 && _rawScale >= 0.999)) return;
    [self resetState];
    [self sendCall:[NSString stringWithFormat:@"z(1,%.5f,%.5f,1)", _lastFX, _lastFY] ensureScript:NO];
}

- (BOOL)handleEvent:(NSEvent*)event inView:(NSView* _Nullable)targetView window:(NSWindow*)window {
    NSView* view = targetView ?: window.contentView;
    if (!_tab || !view || view.bounds.size.width <= 0 || view.bounds.size.height <= 0) return NO;
    if (event.type == NSEventTypeGesture) {
        [self handleTouchEvent:event];
        return NO;
    }
    NSPoint p = [view convertPoint:event.locationInWindow fromView:nil];
    const CGFloat fx = fmin(1.0, fmax(0.0, p.x / view.bounds.size.width));
    const CGFloat fy = fmin(1.0, fmax(0.0, view.isFlipped
        ? (p.y / view.bounds.size.height)
        : (1.0 - p.y / view.bounds.size.height)));

    if (event.type == NSEventTypeMagnify) {
        _lastFX = fx;
        _lastFY = fy;
        const BOOL began = (event.phase & (NSEventPhaseBegan | NSEventPhaseMayBegin)) != 0;
        const BOOL ended = (event.phase & (NSEventPhaseEnded | NSEventPhaseCancelled)) != 0;
        const BOOL twoFingersHeld = _hasLiveTouchEvents && _touchingFingerCount >= 2;
        if (began) {
            if (_pendingRubberBandRelease && twoFingersHeld && _rawScale < 1.0) {
                _pendingRubberBandRelease = NO;
            } else {
                _pendingRubberBandRelease = NO;
                _rawScale = _scale;
            }
        }
        if (!ended || fabs(event.magnification) > 0.0001) {
            _rawScale = fmin(5.0, fmax(0.5, _rawScale * (1.0 + event.magnification)));
            if (_rawScale >= 1.0) {
                _scale = _rawScale;
            } else {
                _scale = fmax(0.82, 1.0 - SXRubberBand(1.0 - _rawScale, 0.22));
            }
        }
        if (ended) {
            if (_rawScale < 1.0) {
                if (twoFingersHeld) {
                    _pendingRubberBandRelease = YES;
                } else {
                    _pendingRubberBandRelease = NO;
                    [self resetState];
                    [self sendCall:[NSString stringWithFormat:@"z(1,%.5f,%.5f,1)", fx, fy] ensureScript:NO];
                }
            } else if (fabs(event.magnification) > 0.0001) {
                [self sendCall:[NSString stringWithFormat:@"z(%.5f,%.5f,%.5f,0)", _scale, fx, fy] ensureScript:NO];
            }
        } else {
            [self sendCall:[NSString stringWithFormat:@"z(%.5f,%.5f,%.5f,0)", _scale, fx, fy]
              ensureScript:(began || !_hasInstalledScriptForCurrentSession)];
        }
        return YES;
    }
    if (event.type == NSEventTypeSmartMagnify) {
        _lastFX = fx;
        _lastFY = fy;
        _pendingRubberBandRelease = NO;
        _scale = (_scale > 1.001) ? 1.0 : 2.5;
        _rawScale = _scale;
        [self sendCall:[NSString stringWithFormat:@"z(%.5f,%.5f,%.5f,1)", _scale, fx, fy] ensureScript:YES];
        return YES;
    }
    if (event.type == NSEventTypeScrollWheel) {
        if (_scale < 0.999 || _pendingRubberBandRelease) return YES;
        if (_scale <= 1.001 || !event.hasPreciseScrollingDeltas) return NO;
        const CGFloat dx = event.scrollingDeltaX / view.bounds.size.width;
        const CGFloat dy = event.scrollingDeltaY / view.bounds.size.height;
        [self sendCall:[NSString stringWithFormat:@"pan(%.5f,%.5f)", dx, dy] ensureScript:NO];
        return YES;
    }
    return NO;
}
@end

// MARK: - Unconstrained Fullscreen NSWindow (1:1 from HTMLVideoFullscreenWindow)

@interface SXHTMLVideoFullscreenWindow : NSWindow
@property (nonatomic, copy, nullable) void (^onEscapeKeyPressed)(void);
@property (nonatomic, copy, nullable) BOOL (^eventInterceptor)(NSEvent* event);
@property (nonatomic, copy, nullable) BOOL (^onToggleFullScreen)(id _Nullable sender);
@end

@implementation SXHTMLVideoFullscreenWindow

- (void)sendEvent:(NSEvent*)event {
    if (self.eventInterceptor && self.eventInterceptor(event)) return;
    if (event.type == NSEventTypeKeyDown && event.keyCode == 53 && self.onEscapeKeyPressed) {
        NSEventModifierFlags mods = event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagShift |
                                                           NSEventModifierFlagOption | NSEventModifierFlagControl);
        if (mods == 0) {
            self.onEscapeKeyPressed();
            return;
        }
    }
    [super sendEvent:event];
}

- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }

- (NSRect)constrainFrameRect:(NSRect)frameRect toScreen:(NSScreen*)screen {
    (void)screen;
    return frameRect;
}

- (void)cancelOperation:(id)sender {
    (void)sender;
    if (self.onEscapeKeyPressed) self.onEscapeKeyPressed();
}

- (void)performClose:(id)sender {
    (void)sender;
    if (self.onEscapeKeyPressed) self.onEscapeKeyPressed();
}

- (void)toggleFullScreen:(id)sender {
    if (self.onToggleFullScreen && self.onToggleFullScreen(sender)) return;
    [super toggleFullScreen:sender];
}
@end

// MARK: - Sublayer-Transform Zoom Host (1:1 from FullscreenContentHostView)

@interface SXFullscreenContentHostView : NSView
@property (nonatomic, assign) CATransform3D pinnedTransform;
- (CATransform3D)layerTransformFor:(CATransform3D)t;
@end

@implementation SXFullscreenContentHostView

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        _pinnedTransform = CATransform3DIdentity;
    }
    return self;
}

- (CATransform3D)layerTransformFor:(CATransform3D)t {
    CALayer* l = self.layer;
    if (!l) return t;
    const CGFloat ax = l.anchorPoint.x * l.bounds.size.width;
    const CGFloat ay = l.anchorPoint.y * l.bounds.size.height;
    if (ax == 0.0 && ay == 0.0) return t;
    return CATransform3DConcat(CATransform3DConcat(CATransform3DMakeTranslation(ax, ay, 0.0), t),
                               CATransform3DMakeTranslation(-ax, -ay, 0.0));
}

- (void)setPinnedTransform:(CATransform3D)pinnedTransform {
    _pinnedTransform = pinnedTransform;
    if (self.layer) {
        self.layer.sublayerTransform = [self layerTransformFor:pinnedTransform];
    }
}

- (void)layout {
    [super layout];
    if (self.layer && ![self.layer animationForKey:@"sxVideoFSTransform"]) {
        self.layer.sublayerTransform = [self layerTransformFor:_pinnedTransform];
    }
}
@end

// MARK: - Live CEF OSR WebView Surface inside Dedicated Fullscreen Window

static int SXMapMacKeyToWindowsVK(uint16_t kc, unichar ch) {
    (void)ch;
    switch (kc) {
        // ANSI letters
        case 0:   return 'A'; case 1:   return 'S'; case 2:   return 'D'; case 3:   return 'F';
        case 4:   return 'H'; case 5:   return 'G'; case 6:   return 'Z'; case 7:   return 'X';
        case 8:   return 'C'; case 9:   return 'V'; case 11:  return 'B'; case 12:  return 'Q';
        case 13:  return 'W'; case 14:  return 'E'; case 15:  return 'R'; case 16:  return 'Y';
        case 17:  return 'T'; case 31:  return 'O'; case 32:  return 'U'; case 34:  return 'I';
        case 35:  return 'P'; case 37:  return 'L'; case 38:  return 'J'; case 40:  return 'K';
        case 45:  return 'N'; case 46:  return 'M';
        // Digits
        case 18:  return '1'; case 19:  return '2'; case 20:  return '3'; case 21:  return '4';
        case 23:  return '5'; case 22:  return '6'; case 26:  return '7'; case 28:  return '8';
        case 25:  return '9'; case 29:  return '0';
        // OEM punctuation (fixes ./,/-/=/' colliding with VK_DELETE/VK_SNAPSHOT/VK_INSERT/Arrow keys)
        case 24:  return 0xBB; // VK_OEM_PLUS (=)
        case 27:  return 0xBD; // VK_OEM_MINUS (-)
        case 30:  return 0xDD; // VK_OEM_6 (])
        case 33:  return 0xDB; // VK_OEM_4 ([)
        case 39:  return 0xDE; // VK_OEM_7 (')
        case 41:  return 0xBA; // VK_OEM_1 (;)
        case 42:  return 0xDC; // VK_OEM_5 (\)
        case 43:  return 0xBC; // VK_OEM_COMMA (,)
        case 44:  return 0xBF; // VK_OEM_2 (/)
        case 47:  return 0xBE; // VK_OEM_PERIOD (.)
        case 50:  return 0xC0; // VK_OEM_3 (`)
        // Control & navigation
        case 36:
        case 76:  return 0x0D; // Return / KeypadEnter
        case 48:  return 0x09; // Tab
        case 49:  return 0x20; // Space
        case 51:  return 0x08; // Backspace
        case 53:  return 0x1B; // Escape
        case 115: return 0x24; // Home
        case 116: return 0x21; // PageUp
        case 117: return 0x2E; // ForwardDelete
        case 119: return 0x23; // End
        case 121: return 0x22; // PageDown
        case 123: return 0x25; // Left
        case 124: return 0x27; // Right
        case 125: return 0x28; // Down
        case 126: return 0x26; // Up
        // Function keys F1-F12
        case 122: return 0x70; case 120: return 0x71; case 99:  return 0x72; case 118: return 0x73;
        case 96:  return 0x74; case 97:  return 0x75; case 98:  return 0x76; case 100: return 0x77;
        case 101: return 0x78; case 109: return 0x79; case 103: return 0x7A; case 111: return 0x7B;
        // Numpad
        case 65:  return 0x6E; // Decimal
        case 67:  return 0x6A; // Multiply
        case 69:  return 0x6B; // Add
        case 71:  return 0x90; // Clear / NumLock
        case 75:  return 0x6F; // Divide
        case 78:  return 0x6D; // Subtract
        case 82:  return 0x60; case 83:  return 0x61; case 84:  return 0x62; case 85:  return 0x63;
        case 86:  return 0x64; case 87:  return 0x65; case 88:  return 0x66; case 89:  return 0x67;
        case 91:  return 0x68; case 92:  return 0x69;
        default: break;
    }
    if (ch >= 'a' && ch <= 'z') return (int)('A' + (ch - 'a'));
    if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) return (int)ch;
    return 0;
}

static uint32_t SXMapMacSpecialChar(uint16_t kc, unichar ch) {
    switch (kc) {
        case 51:  return 0x7Fu;
        case 126: return 0xF700u;
        case 125: return 0xF701u;
        case 123: return 0xF702u;
        case 124: return 0xF703u;
        case 117: return 0xF728u;
        case 115: return 0xF729u;
        case 119: return 0xF72Bu;
        case 116: return 0xF72Cu;
        case 121: return 0xF72Du;
        case 48:  return 0x09u;
        case 36:
        case 76:  return 0x0Du;
        case 53:  return 0x1Bu;
        default: break;
    }
    return (uint32_t)ch;
}

static uint32_t SXMapCefModifiers(NSEventModifierFlags flags) {
    uint32_t m = 0;
    if (flags & NSEventModifierFlagShift)   m |= 2u;
    if (flags & NSEventModifierFlagControl) m |= 4u;
    if (flags & NSEventModifierFlagOption)  m |= 8u;
    if (flags & NSEventModifierFlagCommand) m |= 128u;
    if (flags & NSEventModifierFlagCapsLock) m |= 1u;
    return m;
}

static uint32_t SXMapCefMouseModifiers(NSEventModifierFlags flags, NSUInteger pressedButtons) {
    uint32_t m = SXMapCefModifiers(flags);
    if (pressedButtons & (1u << 0)) m |= 16u; // Left
    if (pressedButtons & (1u << 1)) m |= 64u; // Right
    if (pressedButtons & (1u << 2)) m |= 32u; // Middle
    return m;
}

static NSCursor* SXHiddenCursor(void) {
    static NSCursor* cursor = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSImage* img = [[NSImage alloc] initWithSize:NSMakeSize(1, 1)];
        [img lockFocus];
        [NSColor.clearColor setFill];
        NSRectFill(NSMakeRect(0, 0, 1, 1));
        [img unlockFocus];
        cursor = [[NSCursor alloc] initWithImage:img hotSpot:NSZeroPoint];
    });
    return cursor;
}

static NSCursor* SXCursorForCefType(int cefCursorType) {
    // Matches Chromium/CEF cef_cursor_type_t values.
    switch (cefCursorType) {
        case 2:  return NSCursor.crosshairCursor;          // CT_CROSS
        case 3:  return NSCursor.pointingHandCursor;       // CT_HAND
        case 4:                                            // CT_IBEAM
        case 30: return NSCursor.IBeamCursor;              // CT_VERTICALTEXT
        case 6:                                            // CT_EASTRESIZE
        case 13:                                           // CT_WESTRESIZE
        case 15:                                           // CT_EASTWESTRESIZE
        case 18: return NSCursor.resizeLeftRightCursor;    // CT_COLUMNRESIZE
        case 7:                                            // CT_NORTHRESIZE
        case 10:                                           // CT_SOUTHRESIZE
        case 14:                                           // CT_NORTHSOUTHRESIZE
        case 19: return NSCursor.resizeUpDownCursor;       // CT_ROWRESIZE
        case 34:                                           // CT_NOTALLOWED
        case 35: return NSCursor.operationNotAllowedCursor;// CT_NODROP
        case 37: return SXHiddenCursor();                  // CT_NONE
        case 41: return NSCursor.openHandCursor;           // CT_GRAB
        case 42: return NSCursor.closedHandCursor;         // CT_GRABBING
        default: return NSCursor.arrowCursor;
    }
}

static lg::ScrollPhase SXMapScrollPhase(NSEventPhase phase) {
    if (phase & NSEventPhaseMayBegin)  return lg::ScrollPhase::MayBegin;
    if (phase & NSEventPhaseBegan)     return lg::ScrollPhase::Began;
    if (phase & NSEventPhaseChanged)   return lg::ScrollPhase::Changed;
    if (phase & NSEventPhaseEnded)     return lg::ScrollPhase::Ended;
    if (phase & NSEventPhaseCancelled) return lg::ScrollPhase::Cancelled;
    return lg::ScrollPhase::Unspecified;
}

@interface SXFullscreenLiveWebView : NSView
@property (nonatomic, assign, nullable) safarium::WebTab* tab;
@property (nonatomic, assign) BOOL inputDisabled;
@property (nonatomic, copy, nullable) void (^onRequestExitShortcut)(void);
- (void)presentNativeFrame:(std::shared_ptr<lg::NativeImageSurface>)frame;
- (void)presentBGRAFrame:(const uint8_t*)bgra width:(int)width height:(int)height;
- (void)syncTabSizeToBounds;
- (void)restoreActiveCursor;
- (void)clearSurfaces;
@end

@implementation SXFullscreenLiveWebView {
    IOSurfaceRef _surfaces[2];
    std::shared_ptr<lg::NativeImageSurface> _nativeFrame;
    uintptr_t _attachedNativeContainer;
    int _surfW;
    int _surfH;
    int _nextIndex;
    NSTrackingArea* _trackingArea;
    NSCursor* _currentCursor;
    BOOL _leftButtonDown;
    BOOL _rightButtonDown;
    int _lastSentW;
    int _lastSentH;
    float _lastSentScale;
}

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.allowedTouchTypes = NSTouchTypeMaskIndirect;
        self.wantsRestingTouches = YES;
        _currentCursor = NSCursor.arrowCursor;
        self.layer.masksToBounds = NO;
        self.layer.contentsGravity = kCAGravityResize;
        self.layer.opaque = NO;
        self.layer.backgroundColor = NSColor.blackColor.CGColor;
        self.layer.actions = @{
            @"contents": [NSNull null],
            @"bounds": [NSNull null],
            @"position": [NSNull null],
            @"opacity": [NSNull null],
        };
    }
    return self;
}

- (void)dealloc {
    if (_tab) {
        _tab->setFullscreenCursorObserver({});
    }
    if (_attachedNativeContainer != 0) {
        safarium::detachMacNativeTabContainerFromFullscreenView(_attachedNativeContainer, (__bridge void*)self);
        _attachedNativeContainer = 0;
    }
    [NSCursor.arrowCursor set];
    [self clearSurfaces];
}

- (void)applyCursorType:(int)cefCursorType {
    NSCursor* next = SXCursorForCefType(cefCursorType);
    if (!next) next = NSCursor.arrowCursor;
    _currentCursor = next;
    if (self.window.isKeyWindow && !_inputDisabled) {
        [_currentCursor set];
    }
}

- (void)restoreActiveCursor {
    if (_inputDisabled) {
        [NSCursor.arrowCursor set];
        return;
    }
    [(_currentCursor ?: NSCursor.arrowCursor) set];
}

- (void)setInputDisabled:(BOOL)inputDisabled {
    _inputDisabled = inputDisabled;
    if (inputDisabled) {
        _leftButtonDown = NO;
        _rightButtonDown = NO;
        [NSCursor.arrowCursor set];
    }
}

- (void)clearButtonState {
    _leftButtonDown = NO;
    _rightButtonDown = NO;
}

- (void)setTab:(safarium::WebTab* _Nullable)tab {
    if (_tab == tab) {
        if (_attachedNativeContainer != 0) {
            safarium::attachMacNativeTabContainerToFullscreenView(_attachedNativeContainer, (__bridge void*)self);
        }
        return;
    }
    if (_tab) {
        _tab->setFullscreenCursorObserver({});
    }
    _currentCursor = NSCursor.arrowCursor;
    _leftButtonDown = NO;
    _rightButtonDown = NO;
    if (_attachedNativeContainer != 0) {
        safarium::detachMacNativeTabContainerFromFullscreenView(_attachedNativeContainer, (__bridge void*)self);
        _attachedNativeContainer = 0;
    }
    _tab = tab;
    _lastSentW = 0;
    _lastSentH = 0;
    _lastSentScale = 0.0f;
    if (_tab) {
        __weak SXFullscreenLiveWebView* weakSelf = self;
        _tab->setFullscreenCursorObserver([weakSelf](int cefCursorType) {
            if ([NSThread isMainThread]) {
                [weakSelf applyCursorType:cefCursorType];
            } else {
                dispatch_async(dispatch_get_main_queue(), ^{
                    [weakSelf applyCursorType:cefCursorType];
                });
            }
        });
        if (_tab->hasNativeChildView()) {
            _attachedNativeContainer = _tab->nativeChildViewHandle();
            if (_attachedNativeContainer != 0) {
                [self clearSurfaces];
                safarium::attachMacNativeTabContainerToFullscreenView(_attachedNativeContainer, (__bridge void*)self);
            }
        }
    } else {
        [NSCursor.arrowCursor set];
    }
}

- (void)clearSurfaces {
    self.layer.contents = nil;
    _nativeFrame.reset();
    for (int i = 0; i < 2; ++i) {
        if (_surfaces[i]) {
            CFRelease(_surfaces[i]);
            _surfaces[i] = NULL;
        }
    }
    _surfW = _surfH = 0;
}

- (void)ensureSurfacesForWidth:(int)width height:(int)height {
    if (_surfW == width && _surfH == height && _surfaces[0] && _surfaces[1]) return;
    [self clearSurfaces];
    if (width <= 0 || height <= 0) return;
    const size_t bpr = (size_t)width * 4;
    NSDictionary* props = @{
        (__bridge NSString*)kIOSurfaceWidth: @(width),
        (__bridge NSString*)kIOSurfaceHeight: @(height),
        (__bridge NSString*)kIOSurfaceBytesPerElement: @(4),
        (__bridge NSString*)kIOSurfaceBytesPerRow: @(bpr),
        (__bridge NSString*)kIOSurfaceAllocSize: @(bpr * (size_t)height),
        (__bridge NSString*)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
    };
    _surfaces[0] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    _surfaces[1] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (_surfaces[0] && _surfaces[1]) {
        _surfW = width;
        _surfH = height;
    } else {
        [self clearSurfaces];
    }
}

- (void)presentNativeFrame:(std::shared_ptr<lg::NativeImageSurface>)frame {
    if (!_tab || _attachedNativeContainer != 0 || _tab->hasNativeChildView() || !frame || !frame->nativeHandle()) return;
    frame->waitReady();
    // The CEF pool owns this copy already. Give Core Animation that IOSurface
    // directly instead of reading every pixel back to the CPU and uploading it again.
    self.layer.contents = (__bridge id)frame->nativeHandle();
    _nativeFrame = std::move(frame);
}

- (void)presentBGRAFrame:(const uint8_t*)bgra width:(int)width height:(int)height {
    if (!_tab || _attachedNativeContainer != 0 || _tab->hasNativeChildView() || !bgra || width <= 0 || height <= 0) return;
    _nativeFrame.reset();
    [self ensureSurfacesForWidth:width height:height];
    IOSurfaceRef surface = _surfaces[_nextIndex];
    _nextIndex = (_nextIndex + 1) & 1;
    if (!surface) return;
    if (IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess) {
        uint8_t* dst = (uint8_t*)IOSurfaceGetBaseAddress(surface);
        const size_t dstBpr = IOSurfaceGetBytesPerRow(surface);
        const size_t srcBpr = (size_t)width * 4;
        if (dstBpr == srcBpr) {
            memcpy(dst, bgra, srcBpr * (size_t)height);
        } else {
            for (int y = 0; y < height; ++y) {
                memcpy(dst + (size_t)y * dstBpr, bgra + (size_t)y * srcBpr, srcBpr);
            }
        }
        IOSurfaceUnlock(surface, 0, NULL);
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.layer.contents = (__bridge id)surface;
    [CATransaction commit];
}

- (void)syncTabSizeToBounds {
    if (!_tab) return;
    const int w = std::max(1, (int)llround(self.bounds.size.width));
    const int h = std::max(1, (int)llround(self.bounds.size.height));
    const float scale = (float)fmax(1.0, self.window.backingScaleFactor > 0 ? self.window.backingScaleFactor : 2.0);
    if (w == _lastSentW && h == _lastSentH && fabsf(scale - _lastSentScale) < 0.01f) return;
    _lastSentW = w;
    _lastSentH = h;
    _lastSentScale = scale;
    _tab->resize(w, h, scale);
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    if (_attachedNativeContainer != 0) {
        safarium::attachMacNativeTabContainerToFullscreenView(_attachedNativeContainer, (__bridge void*)self);
    }
    [self syncTabSizeToBounds];
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    [self syncTabSizeToBounds];
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) {
        [self removeTrackingArea:_trackingArea];
        _trackingArea = nil;
    }
    NSTrackingAreaOptions opts = NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                 NSTrackingCursorUpdate | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:self.bounds options:opts owner:self userInfo:nil];
    [self addTrackingArea:_trackingArea];
}

- (void)cursorUpdate:(NSEvent*)event {
    (void)event;
    if (_inputDisabled) {
        [NSCursor.arrowCursor set];
        return;
    }
    [(_currentCursor ?: NSCursor.arrowCursor) set];
}

- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }

- (NSPoint)topDownPointForEvent:(NSEvent*)event {
    NSPoint winPt = event.locationInWindow;
    if (event.window && self.window && event.window != self.window) {
        winPt = [self.window convertPointFromScreen:[event.window convertPointToScreen:winPt]];
    }
    NSPoint local = [self convertPoint:winPt fromView:nil];
    return NSMakePoint(local.x, self.bounds.size.height - local.y);
}

- (void)mouseEntered:(NSEvent*)event {
    if (!_tab || _inputDisabled) return;
    NSPoint pt = [self topDownPointForEvent:event];
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), false,
                        SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons));
}

- (void)mouseMoved:(NSEvent*)event {
    if (!_tab || _inputDisabled) return;
    NSPoint pt = [self topDownPointForEvent:event];
    const NSUInteger buttons = NSEvent.pressedMouseButtons;
    const uint32_t mods = SXMapCefMouseModifiers(event.modifierFlags, buttons);
    if (_rightButtonDown && !(buttons & (1u << 1))) {
        _rightButtonDown = NO;
        _tab->sendMouseClick((int)llround(pt.x), (int)llround(pt.y), 1, true, 1, mods & ~64u);
    }
    if (_leftButtonDown && !(buttons & (1u << 0))) {
        _leftButtonDown = NO;
        _tab->sendMouseClick((int)llround(pt.x), (int)llround(pt.y), 0, true, 1, mods & ~16u);
    }
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), false, mods);
}

- (void)mouseExited:(NSEvent*)event {
    if (!_tab || _inputDisabled) return;
    NSPoint pt = [self topDownPointForEvent:event];
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), true,
                        SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons));
}

- (void)mouseDown:(NSEvent*)event {
    [self.window makeFirstResponder:self];
    if (!_tab || _inputDisabled) return;
    _tab->setFocus(true);
    _leftButtonDown = YES;
    NSPoint pt = [self topDownPointForEvent:event];
    const uint32_t mods = SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons);
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), false, mods & ~16u);
    _tab->sendMouseClick((int)llround(pt.x), (int)llround(pt.y), 0, false, (int)MAX(1, event.clickCount), mods);
}

- (void)mouseUp:(NSEvent*)event {
    _leftButtonDown = NO;
    if (!_tab || _inputDisabled) return;
    NSPoint pt = [self topDownPointForEvent:event];
    const uint32_t mods = SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons);
    _tab->sendMouseClick((int)llround(pt.x), (int)llround(pt.y), 0, true, (int)MAX(1, event.clickCount), mods);
}

- (void)mouseDragged:(NSEvent*)event {
    if (!_tab || _inputDisabled) return;
    NSPoint pt = [self topDownPointForEvent:event];
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), false,
                        SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons) | 16u);
}

- (void)rightMouseDown:(NSEvent*)event {
    [self.window makeFirstResponder:self];
    if (!_tab || _inputDisabled) return;
    _tab->setFocus(true);
    _rightButtonDown = YES;
    NSPoint pt = [self topDownPointForEvent:event];
    const uint32_t mods = SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons);
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), false, mods & ~64u);
    _tab->sendMouseClick((int)llround(pt.x), (int)llround(pt.y), 1, false, (int)MAX(1, event.clickCount), mods);
}

- (void)rightMouseUp:(NSEvent*)event {
    _rightButtonDown = NO;
    if (!_tab || _inputDisabled) return;
    NSPoint pt = [self topDownPointForEvent:event];
    const uint32_t mods = SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons);
    _tab->sendMouseClick((int)llround(pt.x), (int)llround(pt.y), 1, true, (int)MAX(1, event.clickCount), mods);
}

- (void)rightMouseDragged:(NSEvent*)event {
    if (!_tab || _inputDisabled) return;
    NSPoint pt = [self topDownPointForEvent:event];
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), false,
                        SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons) | 64u);
}

- (void)otherMouseDown:(NSEvent*)event {
    if (!_tab || _inputDisabled || event.buttonNumber != 2) return;
    [self.window makeFirstResponder:self];
    _tab->setFocus(true);
    NSPoint pt = [self topDownPointForEvent:event];
    const uint32_t mods = SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons);
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), false, mods & ~32u);
    _tab->sendMouseClick((int)llround(pt.x), (int)llround(pt.y), 2, false, (int)MAX(1, event.clickCount), mods);
}

- (void)otherMouseUp:(NSEvent*)event {
    if (!_tab || _inputDisabled || event.buttonNumber != 2) return;
    NSPoint pt = [self topDownPointForEvent:event];
    const uint32_t mods = SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons);
    _tab->sendMouseClick((int)llround(pt.x), (int)llround(pt.y), 2, true, (int)MAX(1, event.clickCount), mods);
}

- (void)otherMouseDragged:(NSEvent*)event {
    if (!_tab || _inputDisabled || event.buttonNumber != 2) return;
    NSPoint pt = [self topDownPointForEvent:event];
    _tab->sendMouseMove((int)llround(pt.x), (int)llround(pt.y), false,
                        SXMapCefMouseModifiers(event.modifierFlags, NSEvent.pressedMouseButtons) | 32u);
}

- (void)scrollWheel:(NSEvent*)event {
    if (!_tab || _inputDisabled) return;
    NSPoint pt = [self topDownPointForEvent:event];
    if (event.hasPreciseScrollingDeltas) {
        const NSEventPhase mom = event.momentumPhase;
        lg::ScrollPhase phase = SXMapScrollPhase(event.phase);
        if (mom & NSEventPhaseBegan)       phase = lg::ScrollPhase::MomentumBegan;
        else if (mom & NSEventPhaseChanged) phase = lg::ScrollPhase::MomentumChanged;
        else if (mom & NSEventPhaseEnded)   phase = lg::ScrollPhase::MomentumEnded;
        _tab->sendTrackpadScroll((int)llround(pt.x), (int)llround(pt.y),
                                 (float)event.scrollingDeltaX, (float)event.scrollingDeltaY, phase);
        return;
    }
    const CGFloat dx = event.scrollingDeltaX * 32.0;
    const CGFloat dy = event.scrollingDeltaY * 32.0;
    _tab->sendMouseWheel((int)llround(pt.x), (int)llround(pt.y), (int)llround(dx), (int)llround(dy));
}

- (void)keyDown:(NSEvent*)event {
    NSEventModifierFlags mods = event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
    NSString* charsNoMod = event.charactersIgnoringModifiers ?: @"";
    unichar ch0 = charsNoMod.length > 0 ? [charsNoMod characterAtIndex:0] : 0;
    if ((mods & NSEventModifierFlagCommand) && (mods & NSEventModifierFlagControl) &&
        (ch0 == 'f' || ch0 == 'F')) {
        if (self.onRequestExitShortcut) self.onRequestExitShortcut();
        return;
    }
    if (!_tab || _inputDisabled) return;
    uint32_t cefMods = SXMapCefModifiers(mods);
    if (event.isARepeat) cefMods |= (1u << 13); // EVENTFLAG_IS_REPEAT
    const int vk = SXMapMacKeyToWindowsVK(event.keyCode, ch0);
    const uint32_t keyChar = SXMapMacSpecialChar(event.keyCode, ch0);
    _tab->sendKeyEvent(vk, keyChar, true, cefMods, (int)event.keyCode);
    const BOOL cmdOrCtrl = (mods & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) != 0;
    if (!cmdOrCtrl) {
        if (vk == 0x0D) {
            _tab->sendCharEvent(0x0Du, cefMods);
        } else {
            NSString* chars = event.characters ?: @"";
            for (NSUInteger i = 0; i < chars.length; ++i) {
                unichar c = [chars characterAtIndex:i];
                if (c >= 32 && c != 127 && (c < 0xF700 || c > 0xF8FF)) {
                    _tab->sendCharEvent((uint32_t)c, cefMods);
                }
            }
        }
    }
}

- (void)keyUp:(NSEvent*)event {
    if (!_tab) return;
    NSString* charsNoMod = event.charactersIgnoringModifiers ?: @"";
    unichar ch0 = charsNoMod.length > 0 ? [charsNoMod characterAtIndex:0] : 0;
    const uint32_t cefMods = SXMapCefModifiers(event.modifierFlags);
    const int vk = SXMapMacKeyToWindowsVK(event.keyCode, ch0);
    const uint32_t keyChar = SXMapMacSpecialChar(event.keyCode, ch0);
    _tab->sendKeyEvent(vk, keyChar, false, cefMods, (int)event.keyCode);
}
@end

// MARK: - Frosted Tab Placeholder (1:1 from HTMLVideoFullscreenTabOverlayView)

static constexpr CGFloat kSXBrowserPlaceholderZ = 50.0;

@interface SXHTMLVideoFullscreenTabOverlayView : NSView
@property (nonatomic, copy, nullable) void (^onExitRequested)(void);
- (void)updateVideoFrame:(CGImageRef _Nullable)image;
- (void)clearVideoFrame;
@end

@implementation SXHTMLVideoFullscreenTabOverlayView {
    NSView* _videoBackdropView;
    NSVisualEffectView* _effectView;
    NSTextField* _titleLabel;
    BOOL _trackingMouseDown;
}

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = YES;
        self.layer.backgroundColor = NSColor.blackColor.CGColor;
        self.hidden = YES;

        _videoBackdropView = [[NSView alloc] initWithFrame:NSInsetRect(self.bounds, -64, -64)];
        _videoBackdropView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        _videoBackdropView.wantsLayer = YES;
        _videoBackdropView.layerUsesCoreImageFilters = YES;
        _videoBackdropView.layer.contentsGravity = kCAGravityResizeAspectFill;
        _videoBackdropView.layer.magnificationFilter = kCAFilterTrilinear;
        _videoBackdropView.layer.masksToBounds = YES;
        _videoBackdropView.layer.backgroundColor = NSColor.blackColor.CGColor;
        _videoBackdropView.layer.actions = @{ @"contents": [NSNull null], @"bounds": [NSNull null], @"position": [NSNull null] };
        CIFilter* blur = [CIFilter filterWithName:@"CIGaussianBlur"];
        if (blur) {
            [blur setValue:@36.0 forKey:kCIInputRadiusKey];
            _videoBackdropView.layer.filters = @[ blur ];
        }
        [self addSubview:_videoBackdropView];

        _effectView = [[NSVisualEffectView alloc] initWithFrame:self.bounds];
        _effectView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        _effectView.material = NSVisualEffectMaterialPopover;
        _effectView.blendingMode = NSVisualEffectBlendingModeWithinWindow;
        _effectView.state = NSVisualEffectStateActive;
        [self addSubview:_effectView];

        _titleLabel = [NSTextField labelWithString:@"Click to Exit Full Screen"];
        _titleLabel.translatesAutoresizingMaskIntoConstraints = NO;
        _titleLabel.font = [NSFont systemFontOfSize:27.0 weight:NSFontWeightRegular];
        _titleLabel.textColor = NSColor.secondaryLabelColor;
        _titleLabel.alignment = NSTextAlignmentCenter;
        _titleLabel.lineBreakMode = NSLineBreakByTruncatingTail;
        _titleLabel.selectable = NO;
        [_titleLabel setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [_effectView addSubview:_titleLabel];

        [NSLayoutConstraint activateConstraints:@[
            [_titleLabel.centerXAnchor constraintEqualToAnchor:_effectView.centerXAnchor],
            [_titleLabel.centerYAnchor constraintEqualToAnchor:_effectView.centerYAnchor],
            [_titleLabel.leadingAnchor constraintGreaterThanOrEqualToAnchor:_effectView.leadingAnchor constant:24.0],
            [_titleLabel.trailingAnchor constraintLessThanOrEqualToAnchor:_effectView.trailingAnchor constant:-24.0],
        ]];

        [self setAccessibilityRole:NSAccessibilityButtonRole];
        [self setAccessibilityLabel:@"Click to Exit Full Screen"];
    }
    return self;
}

- (void)layout {
    [super layout];
    _videoBackdropView.frame = NSInsetRect(self.bounds, -64.0, -64.0);
    _effectView.frame = self.bounds;
}

- (void)updateVideoFrame:(CGImageRef _Nullable)image {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _videoBackdropView.layer.contents = (__bridge id)image;
    [CATransaction commit];
}

- (void)clearVideoFrame {
    [self updateVideoFrame:NULL];
}

- (NSView*)hitTest:(NSPoint)point {
    return [super hitTest:point] ? self : nil;
}

- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }

- (BOOL)accessibilityPerformPress {
    if (!self.onExitRequested) return NO;
    self.onExitRequested();
    return YES;
}

- (void)mouseDown:(NSEvent*)event {
    (void)event;
    _trackingMouseDown = YES;
}

- (void)mouseUp:(NSEvent*)event {
    if (!_trackingMouseDown) return;
    _trackingMouseDown = NO;
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    if (NSPointInRect(pt, self.bounds) && self.onExitRequested) {
        self.onExitRequested();
    }
}

- (void)scrollWheel:(NSEvent*)event { (void)event; }
- (void)rightMouseDown:(NSEvent*)event { (void)event; }
- (void)otherMouseDown:(NSEvent*)event { (void)event; }
@end

// MARK: - Dedicated Fullscreen Space Window Controller (1:1 from HTMLVideoFullscreenWindowController)

static NSMutableDictionary<NSString*, NSValue*>* SXObservedFullScreenFrames(void) {
    static NSMutableDictionary<NSString*, NSValue*>* dict = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ dict = [NSMutableDictionary dictionary]; });
    return dict;
}

static NSString* SXScreenKey(NSScreen* screen) {
    NSNumber* num = screen.deviceDescription[@"NSScreenNumber"];
    return [NSString stringWithFormat:@"%d:%dx%d",
            num ? num.intValue : 0, (int)screen.frame.size.width, (int)screen.frame.size.height];
}

static NSRect SXFullScreenFrameForScreen(NSScreen* screen) {
    NSValue* observed = SXObservedFullScreenFrames()[SXScreenKey(screen)];
    if (observed) return observed.rectValue;
    if (@available(macOS 12.0, *)) {
        if (screen.safeAreaInsets.top > 0.0) {
            CGFloat targetH = fmax(200.0, floor(screen.frame.size.height - screen.safeAreaInsets.top - 1.0));
            return NSMakeRect(screen.frame.origin.x, screen.frame.origin.y, screen.frame.size.width, targetH);
        }
    }
    return screen.frame;
}

@interface SXHTMLVideoFullscreenWindowController : NSWindowController <NSWindowDelegate>
@property (nonatomic, assign) BOOL fillsSourceRect;
@property (nonatomic, assign) CGFloat videoAspectRatio;
@property (nonatomic, strong, nullable) id enterPlayerStill;
@property (nonatomic, assign) BOOL enterPlayerStillIsHDR;
@property (nonatomic, assign) float pageZoomFactor;
@property (nonatomic, weak, nullable) NSWindow* browserWindow;
@property (nonatomic, readonly) BOOL isCurrentlyFullScreenOrTransitioning;
@property (nonatomic, readonly) SXFullscreenLiveWebView* liveWebView;

@property (nonatomic, copy, nullable) void (^onExitStillAnchored)(void);
@property (nonatomic, copy, nullable) void (^onExitStillLanded)(void);
@property (nonatomic, copy, nullable) void (^onWillStartLiveExit)(void);
@property (nonatomic, copy, nullable) void (^onExitHDRStillCaptured)(CGImageRef image, BOOL isHDR);
@property (nonatomic, copy, nullable) void (^onRequestFallbackExitStill)(void);
@property (nonatomic, copy, nullable) id (^copyWindowedPlayerStill)(void);
@property (nonatomic, copy, nullable) void (^onWindowedPlayerStillCaptured)(id image, BOOL isHDR);
@property (nonatomic, copy, nullable) void (^onDidFinishEnter)(void);
@property (nonatomic, copy, nullable) void (^onWillStartEnterZoom)(void);
@property (nonatomic, copy, nullable) void (^onUserInitiatedExit)(void);
@property (nonatomic, copy, nullable) void (^onPrepareTabForWindowedReturn)(safarium::WebTab* tab);
@property (nonatomic, copy, nullable) void (^onReturnTabToBrowser)(safarium::WebTab* tab);
@property (nonatomic, copy, nullable) void (^onDidFinishExit)(void);

- (instancetype)initWithScreen:(NSScreen*)screen;
- (void)receiveVideoStill:(CGImageRef)image isHDR:(BOOL)isHDR;
- (void)notePagePaintedAtFullscreenSize;
- (void)noteFallbackStillTainted;
- (void)hideExitOverlay;
- (void)beginEnterWithTab:(safarium::WebTab*)tab
                   screen:(NSScreen*)screen
      browserWindowNumber:(NSInteger)browserWindowNumber
   sourceScreenRectProvider:(NSRect (^)(void))sourceProvider;
- (void)beginDeferredPageExit:(void (^)(void))proceedBlinkExit;
- (void)beginExit;
- (void)userRequestedExit;
- (void)cancelImmediately;
@end

@implementation SXHTMLVideoFullscreenWindowController {
    NSView* _rootView;
    NSView* _backdropView;
    SXFullscreenContentHostView* _zoomView;
    NSView* _contentHostView;
    SXFullscreenLiveWebView* _liveWebView;
    SXFullscreenVideoZoom* _videoZoom;

    safarium::WebTab* _hostedTab;
    NSRect (^_sourceScreenRectProvider)(void);
    NSRect _fullScreenTargetFrame;

    NSTimer* _prepareTimer;
    uint64_t _transitionToken;
    BOOL _isTransitionInFlight;
    BOOL _isCustomAnimationActive;
    BOOL _didStartCustomEnterAnimation;
    BOOL _didStartCustomExitAnimation;
    BOOL _enterAnimationFinished;
    BOOL _didEnterFullScreenReceived;
    BOOL _didFinalizeEnter;
    BOOL _exitAnimationFinished;
    BOOL _didExitFullScreenReceived;
    BOOL _isExiting;
    BOOL _pendingExitAfterEnter;
    BOOL _hasReturnedTab;
    BOOL _preparedWindowedReturn;

    CALayer* _exitStillLayer;
    CALayer* _enterStillLayer;
    CALayer* _destinationStillLayer;
    BOOL _didPreZoomEnter;
    BOOL _didPreShrinkExit;

    CFTimeInterval _enterPaintedAt;
    BOOL _hasEnterPainted;
    BOOL _enterStillCovering;
    BOOL _isFadingOutEnterStill;

    BOOL _sameSpace;
    BOOL _isPresented;
    BOOL _hasSavedPresentationOptions;
    NSApplicationPresentationOptions _savedPresentationOptions;

    id _latestStill;
    BOOL _latestStillIsHDR;
    CFTimeInterval _latestStillAt;
    void (^_stillWaiter)(CGImageRef _Nullable image);
    void (^_fallbackSurfaceTrigger)(void);
}

static NSString* const kSXTransformAnimKey = @"sxVideoFSTransform";
static NSString* const kSXBackdropAnimKey = @"sxVideoFSBackdrop";
static const NSTimeInterval kSXPreZoomEnterDuration = 0.38;
static const NSTimeInterval kSXRevealFadeDuration = 0.14;
static const NSTimeInterval kSXSameSpaceEnterDuration = 0.50;
static const NSTimeInterval kSXSameSpaceExitDuration = 0.38;

- (SXFullscreenLiveWebView*)liveWebView { return _liveWebView; }

- (BOOL)isShownFullScreen {
    return _sameSpace ? _isPresented : ((self.window.styleMask & NSWindowStyleMaskFullScreen) != 0);
}

- (BOOL)isCurrentlyFullScreenOrTransitioning {
    if (!self.window) return NO;
    return _isTransitionInFlight || [self isShownFullScreen] || _prepareTimer != nil ||
           (_sameSpace && self.window.isVisible);
}

- (void)setFullScreenTitlebarControlsVisible:(BOOL)visible {
    NSWindow* win = self.window;
    if (!win || _sameSpace) return;
    NSButton* closeBtn = [win standardWindowButton:NSWindowCloseButton];
    NSButton* miniBtn = [win standardWindowButton:NSWindowMiniaturizeButton];
    NSButton* zoomBtn = [win standardWindowButton:NSWindowZoomButton];
    [closeBtn.superview setHidden:!visible];
    [closeBtn setHidden:!visible];
    [miniBtn setHidden:!visible];
    [zoomBtn setHidden:!visible];
    win.titlebarAppearsTransparent = !visible;
    win.titleVisibility = visible ? NSWindowTitleVisible : NSWindowTitleHidden;
}

- (instancetype)initWithScreen:(NSScreen*)screen {
    const BOOL sameSpace = SXFullscreenSameSpaceEnabled();
    const BOOL nativeSpace = !sameSpace;
    const NSRect initialFrame = SXFullScreenFrameForScreen(screen);
    const NSRect initialWindowFrame = nativeSpace ? initialFrame : screen.frame;
    const NSWindowStyleMask styleMask = nativeSpace
        ? (NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView)
        : NSWindowStyleMaskBorderless;

    SXHTMLVideoFullscreenWindow* win = [[SXHTMLVideoFullscreenWindow alloc]
        initWithContentRect:initialWindowFrame
                  styleMask:styleMask
                    backing:NSBackingStoreBuffered
                      defer:NO
                     screen:screen];
    win.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    win.title = @"Safarium";
    win.titleVisibility = NSWindowTitleHidden;
    win.titlebarAppearsTransparent = YES;
    if (@available(macOS 11.0, *)) {
        win.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
    }
    [[win standardWindowButton:NSWindowCloseButton] setHidden:YES];
    [[win standardWindowButton:NSWindowMiniaturizeButton] setHidden:YES];
    [[win standardWindowButton:NSWindowZoomButton] setHidden:YES];
    [[win standardWindowButton:NSWindowCloseButton].superview setHidden:YES];
    win.collectionBehavior = nativeSpace ? NSWindowCollectionBehaviorFullScreenPrimary
                                         : NSWindowCollectionBehaviorFullScreenAuxiliary;
    win.backgroundColor = NSColor.clearColor;
    win.opaque = NO;
    win.hasShadow = NO;
    win.animationBehavior = NSWindowAnimationBehaviorNone;
    win.restorable = NO;
    win.releasedWhenClosed = NO;
    win.acceptsMouseMovedEvents = YES;
    win.level = NSNormalWindowLevel;

    self = [super initWithWindow:win];
    if (self) {
        _sameSpace = sameSpace;
        _fullScreenTargetFrame = initialFrame;
        _videoZoom = [[SXFullscreenVideoZoom alloc] init];
        win.delegate = self;

        __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
        __weak SXHTMLVideoFullscreenWindow* weakWin = win;
        win.eventInterceptor = ^BOOL(NSEvent* event) {
            SXHTMLVideoFullscreenWindowController* s = weakSelf;
            SXHTMLVideoFullscreenWindow* w = weakWin;
            if (!s || !w) return NO;
            if (event.type == NSEventTypeGesture) {
                [s->_videoZoom handleTouchEvent:event];
                return NO;
            }
            if (event.type != NSEventTypeMagnify && event.type != NSEventTypeSmartMagnify &&
                event.type != NSEventTypeScrollWheel) {
                return NO;
            }
            if (!s->_didFinalizeEnter || s->_isExiting ||
                s->_isTransitionInFlight || ![s isShownFullScreen]) {
                return NO;
            }
            return [s->_videoZoom handleEvent:event inView:s->_liveWebView window:w];
        };
        win.onEscapeKeyPressed = ^{
            [weakSelf userRequestedExit];
        };
        win.onToggleFullScreen = ^BOOL(id _Nullable sender) {
            if (!nativeSpace) {
                [weakSelf userRequestedExit];
                return YES;
            }
            if (sender != nil) {
                SXHTMLVideoFullscreenWindowController* s = weakSelf;
                if (s && [s isShownFullScreen] && !s->_isExiting) {
                    [s userRequestedExit];
                    return YES;
                }
            }
            return NO;
        };

        _rootView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, initialWindowFrame.size.width, initialWindowFrame.size.height)];
        _rootView.wantsLayer = YES;
        _rootView.allowedTouchTypes = NSTouchTypeMaskIndirect;
        _rootView.wantsRestingTouches = YES;
        _rootView.layer.masksToBounds = NO;
        _rootView.layer.backgroundColor = NSColor.clearColor.CGColor;
        win.contentView = _rootView;

        _backdropView = [[NSView alloc] initWithFrame:_rootView.bounds];
        _backdropView.wantsLayer = YES;
        _backdropView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        _backdropView.layer.backgroundColor = NSColor.blackColor.CGColor;
        _backdropView.layer.opacity = 0.0f;
        _backdropView.layer.actions = @{ @"opacity": [NSNull null], @"bounds": [NSNull null], @"position": [NSNull null] };
        [_rootView addSubview:_backdropView];

        _zoomView = [[SXFullscreenContentHostView alloc] initWithFrame:NSMakeRect(
            initialFrame.origin.x - initialWindowFrame.origin.x,
            initialFrame.origin.y - initialWindowFrame.origin.y,
            initialFrame.size.width,
            initialFrame.size.height)];
        _zoomView.wantsLayer = YES;
        _zoomView.allowedTouchTypes = NSTouchTypeMaskIndirect;
        _zoomView.wantsRestingTouches = YES;
        _zoomView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        _zoomView.layer.masksToBounds = NO;
        _zoomView.layer.actions = @{ @"sublayerTransform": [NSNull null], @"bounds": [NSNull null], @"position": [NSNull null] };
        [_rootView addSubview:_zoomView];

        _contentHostView = [[NSView alloc] initWithFrame:_zoomView.bounds];
        _contentHostView.wantsLayer = YES;
        _contentHostView.allowedTouchTypes = NSTouchTypeMaskIndirect;
        _contentHostView.wantsRestingTouches = YES;
        _contentHostView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        _contentHostView.hidden = NO;
        _contentHostView.alphaValue = 1.0;
        _contentHostView.layer.masksToBounds = NO;
        _contentHostView.layer.actions = @{ @"transform": [NSNull null], @"bounds": [NSNull null], @"position": [NSNull null] };
        [_zoomView addSubview:_contentHostView];

        _liveWebView = [[SXFullscreenLiveWebView alloc] initWithFrame:_contentHostView.bounds];
        _liveWebView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        _liveWebView.onRequestExitShortcut = ^{ [weakSelf userRequestedExit]; };
        [_contentHostView addSubview:_liveWebView];

        _enterStillLayer = [CALayer layer];
        _enterStillLayer.hidden = YES;
        _enterStillLayer.contentsGravity = kCAGravityCenter;
        _enterStillLayer.contentsFormat = kCAContentsFormatRGBA16Float;
        if (@available(macOS 26.0, *)) {
            _enterStillLayer.preferredDynamicRange = CADynamicRangeHigh;
        }
        _enterStillLayer.masksToBounds = YES;
        _enterStillLayer.backgroundColor = NSColor.blackColor.CGColor;
        _enterStillLayer.zPosition = 100.0;
        _enterStillLayer.actions = @{ @"position": [NSNull null], @"bounds": [NSNull null],
                                      @"contents": [NSNull null], @"hidden": [NSNull null], @"opacity": [NSNull null] };
        [_zoomView.layer addSublayer:_enterStillLayer];

        _exitStillLayer = [CALayer layer];
        _exitStillLayer.hidden = YES;
        _exitStillLayer.contentsGravity = kCAGravityCenter;
        _exitStillLayer.contentsFormat = kCAContentsFormatRGBA16Float;
        if (@available(macOS 26.0, *)) {
            _exitStillLayer.preferredDynamicRange = CADynamicRangeHigh;
        }
        _exitStillLayer.masksToBounds = YES;
        _exitStillLayer.backgroundColor = NSColor.blackColor.CGColor;
        _exitStillLayer.zPosition = 100.0;
        _exitStillLayer.actions = @{ @"position": [NSNull null], @"bounds": [NSNull null],
                                     @"contents": [NSNull null], @"hidden": [NSNull null], @"opacity": [NSNull null] };
        [_rootView.layer addSublayer:_exitStillLayer];

        _destinationStillLayer = [CALayer layer];
        _destinationStillLayer.contentsGravity = kCAGravityCenter;
        _destinationStillLayer.masksToBounds = YES;
        _destinationStillLayer.backgroundColor = NSColor.blackColor.CGColor;
        _destinationStillLayer.actions = _exitStillLayer.actions;
    }
    return self;
}

- (void)dealloc {
    [_prepareTimer invalidate];
    _prepareTimer = nil;
}

- (NSRect)contentRectInRoot {
    NSWindow* win = self.window;
    if (!win) return _rootView.bounds;
    return [_rootView convertRect:[win convertRectFromScreen:_fullScreenTargetFrame] fromView:nil];
}

- (void)receiveVideoStill:(CGImageRef)image isHDR:(BOOL)isHDR {
    if (!image) return;
    const CFTimeInterval now = CACurrentMediaTime();
    if (!_latestStill || isHDR || !_latestStillIsHDR || (now - _latestStillAt) >= 2.0) {
        _latestStill = (__bridge id)image;
        _latestStillIsHDR = isHDR;
        _latestStillAt = now;
    }
    if (!self.enterPlayerStill || isHDR || !self.enterPlayerStillIsHDR) {
        self.enterPlayerStill = (__bridge id)image;
        self.enterPlayerStillIsHDR = isHDR;
    }
    if (_stillWaiter) {
        auto waiter = _stillWaiter;
        _stillWaiter = nil;
        waiter(image);
    }
}

- (NSRect)fullscreenVideoPictureRectInRootForWindow:(NSWindow*)win {
    const NSRect full = [self contentRectInRoot];
    if (full.size.width <= 4 || full.size.height <= 4) return full;
    CGFloat aspect = self.videoAspectRatio;
    if (aspect <= 0.05 && self.fillsSourceRect) {
        NSRect src = [self resolvedSourceScreenRectForWindow:win];
        if (src.size.width > 10.0 && src.size.height > 10.0) {
            aspect = src.size.width / src.size.height;
        }
    }
    if (aspect <= 0.05) return full;
    const CGFloat containerAspect = full.size.width / full.size.height;
    if (fabs(aspect - containerAspect) < 0.01) return full;
    if (aspect > containerAspect) {
        const CGFloat h = full.size.width / aspect;
        return NSMakeRect(full.origin.x, full.origin.y + (full.size.height - h) * 0.5, full.size.width, h);
    }
    const CGFloat w = full.size.height * aspect;
    return NSMakeRect(full.origin.x + (full.size.width - w) * 0.5, full.origin.y, w, full.size.height);
}

- (void)applyFullscreenPresentationOptions {
    if (!_sameSpace || _hasSavedPresentationOptions) return;
    NSApplicationPresentationOptions cur = NSApp.presentationOptions;
    if (cur & NSApplicationPresentationFullScreen) return;
    NSApplicationPresentationOptions opts = cur;
    if (!(opts & NSApplicationPresentationHideDock)) opts |= NSApplicationPresentationAutoHideDock;
    if (!(opts & NSApplicationPresentationHideMenuBar)) opts |= NSApplicationPresentationAutoHideMenuBar;
    _savedPresentationOptions = cur;
    _hasSavedPresentationOptions = YES;
    NSApp.presentationOptions = opts;
}

- (void)restorePresentationOptions {
    if (!_hasSavedPresentationOptions) return;
    _hasSavedPresentationOptions = NO;
    NSApp.presentationOptions = _savedPresentationOptions;
}

- (void)configureDynamicRangeOfLayer:(CALayer*)layer isHDR:(BOOL)isHDR {
    layer.contentsFormat = isHDR ? kCAContentsFormatRGBA16Float : kCAContentsFormatRGBA8Uint;
    if (@available(macOS 26.0, *)) {
        layer.preferredDynamicRange = isHDR ? CADynamicRangeHigh : CADynamicRangeStandard;
    }
}

- (void)notePagePaintedAtFullscreenSize {
    if (_hasEnterPainted || _isExiting) return;
    _hasEnterPainted = YES;
    _enterPaintedAt = CACurrentMediaTime();
    SXFsLog([NSString stringWithFormat:@"enter paint signal (finalized=%d animDone=%d stillCovering=%d)",
             _didFinalizeEnter, _enterAnimationFinished, _enterStillCovering]);
    if (_enterStillCovering && _didFinalizeEnter) {
        __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.017 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            [weakSelf revealLiveContentAfterEnterStill];
        });
    }
}

- (void)revealLiveContentAfterEnterStill {
    if (!_enterStillCovering || _isFadingOutEnterStill || _isExiting) return;
    _isFadingOutEnterStill = YES;
    const uint64_t token = _transitionToken;
    SXFsLog(@"enter still -> reveal live video + fade out still");
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _contentHostView.layer.opacity = 1.0f;
    [CATransaction commit];
    [CATransaction flush];

    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.017 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        if (!s || s->_transitionToken != token || !s->_enterStillCovering || s->_isExiting) return;
        [CATransaction begin];
        [CATransaction setAnimationDuration:kSXRevealFadeDuration];
        [CATransaction setAnimationTimingFunction:[CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut]];
        [CATransaction setCompletionBlock:^{
            SXHTMLVideoFullscreenWindowController* s2 = weakSelf;
            if (!s2 || s2->_transitionToken != token || s2->_isExiting) return;
            s2->_enterStillCovering = NO;
            s2->_isFadingOutEnterStill = NO;
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            [s2->_enterStillLayer removeAllAnimations];
            s2->_enterStillLayer.hidden = YES;
            s2->_enterStillLayer.opacity = 1.0f;
            s2->_enterStillLayer.contents = nil;
            [CATransaction commit];
        }];
        CABasicAnimation* fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
        SXPreferFullRefreshRate(fade);
        fade.fromValue = @(1.0f);
        fade.toValue = @(0.0f);
        fade.duration = kSXRevealFadeDuration;
        fade.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut];
        fade.fillMode = kCAFillModeForwards;
        fade.removedOnCompletion = NO;
        s->_enterStillLayer.opacity = 0.0f;
        [s->_enterStillLayer addAnimation:fade forKey:@"sxEnterStillFade"];
        [CATransaction commit];
    });
}

- (void)noteFallbackStillTainted {
    auto trigger = _fallbackSurfaceTrigger;
    _fallbackSurfaceTrigger = nil;
    if (trigger) trigger();
}

- (void)hideExitOverlay {
    NSWindow* win = self.window;
    if (!_didPreShrinkExit || !win || !win.isVisible) return;
    SXFsLog(@"exit overlay hidden (browser page painted)");
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    win.alphaValue = 0.0;
    [CATransaction commit];
    [win orderOut:nil];
}

- (NSRect)resolvedSourceScreenRectForWindow:(NSWindow*)win {
    if (_sourceScreenRectProvider) {
        NSRect rect = _sourceScreenRectProvider();
        if (rect.size.width > 40.0 && rect.size.height > 40.0) return rect;
    }
    NSRect f = win.screen ? win.screen.visibleFrame : _fullScreenTargetFrame;
    return NSInsetRect(f, f.size.width * 0.12, f.size.height * 0.12);
}

- (CATransform3D)transformForFittingContentInScreenRect:(NSRect)screenRect window:(NSWindow*)win {
    NSRect localRect = [_zoomView convertRect:[win convertRectFromScreen:screenRect] fromView:nil];
    const CGFloat w = fmax(1.0, _contentHostView.bounds.size.width);
    const CGFloat h = fmax(1.0, _contentHostView.bounds.size.height);
    const CGFloat scale = _fillsSourceRect
        ? fmax(localRect.size.width / w, localRect.size.height / h)
        : fmin(localRect.size.width / w, localRect.size.height / h);
    const CGFloat scaledW = w * scale;
    const CGFloat scaledH = h * scale;
    const CGFloat dx = NSMidX(localRect) - scaledW * 0.5;
    const CGFloat dy = NSMidY(localRect) - scaledH * 0.5;
    CATransform3D t = CATransform3DIdentity;
    t = CATransform3DTranslate(t, dx, dy, 0.0);
    t = CATransform3DScale(t, scale, scale, 1.0);
    return t;
}

- (void)beginEnterWithTab:(safarium::WebTab*)tab
                   screen:(NSScreen*)screen
      browserWindowNumber:(NSInteger)browserWindowNumber
   sourceScreenRectProvider:(NSRect (^)(void))sourceProvider {
    NSWindow* win = self.window;
    if (!win || !tab) return;
    _hostedTab = tab;
    [_videoZoom attachToTab:tab];
    [_videoZoom resetAnimated:NO];
    _sourceScreenRectProvider = [sourceProvider copy];
    _isExiting = NO;
    _pendingExitAfterEnter = NO;
    _hasReturnedTab = NO;
    _preparedWindowedReturn = NO;
    _didStartCustomEnterAnimation = NO;
    _didStartCustomExitAnimation = NO;
    _enterAnimationFinished = NO;
    _didEnterFullScreenReceived = NO;
    _didFinalizeEnter = NO;
    _exitAnimationFinished = NO;
    _didExitFullScreenReceived = NO;
    _didPreZoomEnter = NO;
    _didPreShrinkExit = NO;
    _hasEnterPainted = NO;
    _enterStillCovering = NO;
    _isFadingOutEnterStill = NO;
    _isPresented = NO;
    _fullScreenTargetFrame = SXFullScreenFrameForScreen(screen);
    const NSRect windowFrame = _sameSpace ? screen.frame : _fullScreenTargetFrame;

    _transitionToken += 1;
    const uint64_t token = _transitionToken;

    win.opaque = NO;
    win.backgroundColor = NSColor.clearColor;
    win.hasShadow = NO;
    if (!NSEqualRects(win.frame, windowFrame)) {
        [win setFrame:windowFrame display:NO];
    }
    _zoomView.frame = [self contentRectInRoot];
    _contentHostView.frame = _zoomView.bounds;
    _liveWebView.frame = _contentHostView.bounds;
    _liveWebView.inputDisabled = NO;
    _liveWebView.tab = tab;

    NSRect initialSourceRect = [self resolvedSourceScreenRectForWindow:win];
    CATransform3D initialTransform = [self transformForFittingContentInScreenRect:initialSourceRect window:win];

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _backdropView.hidden = NO;
    [_backdropView.layer removeAllAnimations];
    _backdropView.layer.opacity = 0.0f;
    [_contentHostView.layer removeAllAnimations];
    [_zoomView.layer removeAllAnimations];
    _zoomView.pinnedTransform = initialTransform;
    _contentHostView.hidden = NO;
    _contentHostView.alphaValue = 1.0;
    win.alphaValue = 0.01;
    [CATransaction commit];

    if (browserWindowNumber > 0) {
        [win orderWindow:NSWindowAbove relativeTo:browserWindowNumber];
    } else {
        [win orderFrontRegardless];
    }

    // Attach direct raw-frame push from CEF OSR OnPaint into our double-buffered IOSurface layer.
    __weak SXFullscreenLiveWebView* weakLiveView = _liveWebView;
    tab->setFrameObserver([weakLiveView](const uint8_t* bgra, int w, int h,
                                        std::shared_ptr<lg::NativeImageSurface> surface) {
        SXFullscreenLiveWebView* lv = weakLiveView;
        if (!lv || w <= 0 || h <= 0) return;
        if (surface) {
            if ([NSThread isMainThread]) {
                [lv presentNativeFrame:std::move(surface)];
            } else {
                dispatch_async(dispatch_get_main_queue(), ^{
                    [weakLiveView presentNativeFrame:surface];
                });
            }
        } else if (bgra) {
            if ([NSThread isMainThread]) {
                [lv presentBGRAFrame:bgra width:w height:h];
            } else {
                std::vector<uint8_t> copy(bgra, bgra + (size_t)w * (size_t)h * 4);
                dispatch_async(dispatch_get_main_queue(), ^{
                    [weakLiveView presentBGRAFrame:copy.data() width:w height:h];
                });
            }
        }
    });

    // Resize CEF OSR viewport to full screen dimensions at native backing scale.
    [_liveWebView syncTabSizeToBounds];
    tab->setFocus(true);

    const NSSize targetSize = _fullScreenTargetFrame.size;
    char notifyJS[128];
    snprintf(notifyJS, sizeof(notifyJS), "window.__sxFsNotifyPainted && window.__sxFsNotifyPainted(%d, true);",
             (int)llround(targetSize.width / fmax(.25f, self.pageZoomFactor)));
    tab->executeJavaScript(notifyJS);

    // Wait briefly for the fullscreen layout so the transition has a still rendered at each endpoint.
    const CFTimeInterval started = CACurrentMediaTime();
    __block BOOL hasMatched = NO;
    const CGFloat scale = fmax(1.0, win.backingScaleFactor > 0 ? win.backingScaleFactor : 2.0);
    const int expectedWpx = (int)llround(targetSize.width * scale);
    const int expectedHpx = (int)llround(targetSize.height * scale);

    [_prepareTimer invalidate];
    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    __weak NSWindow* weakWin = win;
    NSTimer* timer = [NSTimer timerWithTimeInterval:(1.0 / 60.0) repeats:YES block:^(NSTimer* t) {
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        NSWindow* w = weakWin;
        if (!s || !w || s->_transitionToken != token || !s->_hostedTab) {
            [t invalidate];
            return;
        }
        const CFTimeInterval now = CACurrentMediaTime();
        int shownW = 0, shownH = 0;
        s->_hostedTab->getDisplayedFrameSize(shownW, shownH);
        if (!hasMatched && abs(shownW - expectedWpx) <= 4 && abs(shownH - expectedHpx) <= 4) {
            hasMatched = YES;
        }
        const BOOL painted = hasMatched && (s->_hasEnterPainted && (now - s->_enterPaintedAt) >= 0.034);
        const NSTimeInterval limit = s.enterPlayerStill != nil ? 0.18 : 0.90;
        if (!painted && (now - started) <= limit) return;
        [t invalidate];
        s->_prepareTimer = nil;
        SXFsLog([NSString stringWithFormat:@"enter prepared in %dms shown=%dx%d target=%dx%d painted=%d",
                 (int)((now - started) * 1000.0), shownW, shownH, expectedWpx, expectedHpx, painted]);
        [s launchFullScreenEnterForWindow:w token:token];
    }];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
    _prepareTimer = timer;
}

- (void)launchFullScreenEnterForWindow:(NSWindow*)win token:(uint64_t)token {
    if (_transitionToken != token || _isExiting) return;
    if (self.onWillStartEnterZoom) self.onWillStartEnterZoom();

    const NSRect sourceRect = [self resolvedSourceScreenRectForWindow:win];
    const NSRect localSourceRect = [_zoomView convertRect:[win convertRectFromScreen:sourceRect] fromView:nil];
    const CATransform3D startTransform = [self transformForFittingContentInScreenRect:sourceRect window:win];
    id coverStill = self.enterPlayerStill;
    _enterStillCovering = (coverStill != NULL);
    _isFadingOutEnterStill = NO;

    const BOOL nativeVideo = _hostedTab && _hostedTab->hasNativeChildView() && self.fillsSourceRect;
    const NSRect picRect = nativeVideo ? [self fullscreenVideoPictureRectInRootForWindow:win] : [self contentRectInRoot];
    const NSRect localPicRect = NSMakeRect(picRect.origin.x - _zoomView.frame.origin.x,
                                           picRect.origin.y - _zoomView.frame.origin.y,
                                           picRect.size.width,
                                           picRect.size.height);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _backdropView.hidden = NO;
    [_backdropView.layer removeAllAnimations];
    _backdropView.layer.opacity = 0.0f;
    [_zoomView.layer removeAllAnimations];
    _contentHostView.hidden = NO;
    _contentHostView.alphaValue = 1.0;
    if (coverStill) {
        _zoomView.pinnedTransform = CATransform3DIdentity;
        _contentHostView.layer.opacity = 0.0f;
        [self configureDynamicRangeOfLayer:_enterStillLayer isHDR:self.enterPlayerStillIsHDR];
        [_enterStillLayer removeAllAnimations];
        [self setStill:coverStill onLayer:_enterStillLayer logicalWidth:NSWidth(localSourceRect)];
        // A native tab animates one video crop. Scale it with the layer bounds.
        id destination = !nativeVideo && _hasEnterPainted ? [self copyFullscreenPlayerStill] : nil;
        if (nativeVideo) _enterStillLayer.contentsGravity = kCAGravityResizeAspectFill;
        else _enterStillLayer.contentsGravity = destination ? kCAGravityCenter : kCAGravityResizeAspect;
        [self prepareDestinationStill:destination isHDR:NO frame:localSourceRect
                         logicalWidth:NSWidth(localPicRect) above:_enterStillLayer];
        _enterStillLayer.opacity = 1.0f;
        _enterStillLayer.frame = localSourceRect;
        _enterStillLayer.hidden = NO;
        [_exitStillLayer removeAllAnimations];
        _exitStillLayer.hidden = YES;
    } else {
        _zoomView.pinnedTransform = startTransform;
        _contentHostView.layer.opacity = 1.0f;
        _enterStillLayer.hidden = YES;
    }
    win.opaque = NO;
    win.backgroundColor = NSColor.clearColor;
    win.hasShadow = NO;
    win.alphaValue = 1.0;
    [CATransaction commit];
    [CATransaction flush];

    SXFsLog([NSString stringWithFormat:@"launchFullScreenEnter sourceRect=%@ winFrame=%@ stillCover=%d",
             NSStringFromRect(sourceRect), NSStringFromRect(win.frame), coverStill != NULL]);
    [win orderFrontRegardless];

    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    __weak NSWindow* weakWin = win;
    if (_sameSpace) {
        _isTransitionInFlight = YES;
        [self applyFullscreenPresentationOptions];
        _transitionToken += 1;
        void (^done)(void) = ^{
            SXHTMLVideoFullscreenWindowController* s = weakSelf;
            if (!s) return;
            s->_isTransitionInFlight = NO;
            s->_isPresented = YES;
            s->_didEnterFullScreenReceived = YES;
            s->_enterAnimationFinished = YES;
            [s finalizeEnterIfReady];
        };
        if (coverStill) {
            [self runEnterStillZoomFrom:localSourceRect to:localPicRect duration:kSXSameSpaceEnterDuration completion:done];
        } else {
            [self runEnterZoomWithDuration:kSXSameSpaceEnterDuration completion:done];
        }
        return;
    }

    if (coverStill) {
        _didPreZoomEnter = YES;
        _isTransitionInFlight = YES;
        _transitionToken += 1;
        const uint64_t zoomToken = _transitionToken;
        [self runEnterStillZoomFrom:localSourceRect to:localPicRect duration:kSXPreZoomEnterDuration completion:^{
            SXHTMLVideoFullscreenWindowController* s = weakSelf;
            NSWindow* w = weakWin;
            if (!s || !w || s->_transitionToken != zoomToken || s->_isExiting) return;
            s->_enterAnimationFinished = YES;
            if (s->_pendingExitAfterEnter) {
                s->_pendingExitAfterEnter = NO;
                s->_isExiting = YES;
                [s finishExitAndClose];
                return;
            }
            if (s->_hasEnterPainted && s->_hostedTab && s->_hostedTab->hasNativeChildView())
                [s revealLiveContentAfterEnterStill];
            s->_isCustomAnimationActive = YES;
            [w toggleFullScreen:nil];
        }];
        return;
    }
    _isCustomAnimationActive = YES;
    [win toggleFullScreen:nil];
}

// Animate the visible rectangle. The images keep their backing-pixel-to-point
// scale so controls are never enlarged or shrunk with that rectangle.
- (void)setStill:(id)still onLayer:(CALayer*)layer logicalWidth:(CGFloat)width {
    layer.contents = still;
    if (still && width > 0) {
        layer.contentsScale = CGImageGetWidth((__bridge CGImageRef)still) / width;
    }
}

- (void)prepareDestinationStill:(id)still isHDR:(BOOL)isHDR frame:(NSRect)frame
                   logicalWidth:(CGFloat)width above:(CALayer*)source {
    [self removeDestinationStill];
    if (!still) return;
    [self configureDynamicRangeOfLayer:_destinationStillLayer isHDR:isHDR];
    [self setStill:still onLayer:_destinationStillLayer logicalWidth:width];
    _destinationStillLayer.frame = frame;
    _destinationStillLayer.opacity = 0.0f;
    _destinationStillLayer.zPosition = source.zPosition + 1.0;
    [source.superlayer addSublayer:_destinationStillLayer];
    SXFsLog([NSString stringWithFormat:@"player still handoff sourceScale=%.2f destinationScale=%.2f",
             source.contentsScale, _destinationStillLayer.contentsScale]);
}

- (void)removeDestinationStill {
    [_destinationStillLayer removeAllAnimations];
    [_destinationStillLayer removeFromSuperlayer];
    _destinationStillLayer.contents = nil;
}

- (void)animateDestinationStillWithPosition:(CABasicAnimation*)position
                                       size:(CABasicAnimation*)size duration:(NSTimeInterval)duration {
    if (!_destinationStillLayer.superlayer) return;
    [_destinationStillLayer addAnimation:position forKey:@"sxDestinationPos"];
    [_destinationStillLayer addAnimation:size forKey:@"sxDestinationSize"];
    CAKeyframeAnimation* fade = [CAKeyframeAnimation animationWithKeyPath:@"opacity"];
    SXPreferFullRefreshRate(fade);
    fade.values = @[@0.0, @0.0, @1.0, @1.0];
    fade.keyTimes = @[@0.0, @0.12, @0.8, @1.0];
    fade.timingFunctions = @[
        [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionLinear],
        [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut],
        [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionLinear],
    ];
    fade.duration = duration;
    _destinationStillLayer.opacity = 1.0f;
    [_destinationStillLayer addAnimation:fade forKey:@"sxDestinationFade"];
}

- (void)landStillLayer:(CALayer*)source at:(NSRect)frame {
    source.frame = frame;
    if (_destinationStillLayer.superlayer) {
        source.contents = _destinationStillLayer.contents;
        source.contentsScale = _destinationStillLayer.contentsScale;
        source.contentsFormat = _destinationStillLayer.contentsFormat;
        if (@available(macOS 26.0, *)) source.preferredDynamicRange = _destinationStillLayer.preferredDynamicRange;
        [self removeDestinationStill];
    }
}

- (void)runEnterStillZoomFrom:(NSRect)from to:(NSRect)to duration:(NSTimeInterval)duration completion:(void (^)(void))completion {
    const uint64_t token = _transitionToken;
    const NSTimeInterval animDuration = fmax(0.24, duration - 0.03);
    CAMediaTimingFunction* timing = [CAMediaTimingFunction functionWithControlPoints:0.25f :0.1f :0.25f :1.0f];

    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    [CATransaction begin];
    [CATransaction setAnimationDuration:animDuration];
    [CATransaction setAnimationTimingFunction:timing];
    [CATransaction setCompletionBlock:^{
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        if (!s || s->_transitionToken != token || s->_isExiting) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [s landStillLayer:s->_enterStillLayer at:to];
        [s->_enterStillLayer removeAnimationForKey:@"sxEnterPos"];
        [s->_enterStillLayer removeAnimationForKey:@"sxEnterSize"];
        [s->_backdropView.layer removeAnimationForKey:kSXBackdropAnimKey];
        s->_backdropView.layer.opacity = 1.0f;
        [CATransaction commit];
        if (completion) completion();
    }];

    CABasicAnimation* pos = [CABasicAnimation animationWithKeyPath:@"position"];
    SXPreferFullRefreshRate(pos);
    pos.fromValue = [NSValue valueWithPoint:NSMakePoint(NSMidX(from), NSMidY(from))];
    pos.toValue = [NSValue valueWithPoint:NSMakePoint(NSMidX(to), NSMidY(to))];
    pos.duration = animDuration;
    pos.timingFunction = timing;
    pos.fillMode = kCAFillModeForwards;
    pos.removedOnCompletion = NO;

    CABasicAnimation* size = [CABasicAnimation animationWithKeyPath:@"bounds.size"];
    SXPreferFullRefreshRate(size);
    size.fromValue = [NSValue valueWithSize:from.size];
    size.toValue = [NSValue valueWithSize:to.size];
    size.duration = animDuration;
    size.timingFunction = timing;
    size.fillMode = kCAFillModeForwards;
    size.removedOnCompletion = NO;

    [_enterStillLayer addAnimation:pos forKey:@"sxEnterPos"];
    [_enterStillLayer addAnimation:size forKey:@"sxEnterSize"];
    [self animateDestinationStillWithPosition:pos size:size duration:animDuration];

    CALayer* backdropLayer = _backdropView.layer;
    if (backdropLayer) {
        CABasicAnimation* fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
        SXPreferFullRefreshRate(fade);
        fade.fromValue = @(backdropLayer.presentationLayer ? backdropLayer.presentationLayer.opacity : backdropLayer.opacity);
        fade.toValue = @(1.0f);
        fade.duration = animDuration * 0.72;
        fade.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        fade.fillMode = kCAFillModeForwards;
        fade.removedOnCompletion = NO;
        [backdropLayer addAnimation:fade forKey:kSXBackdropAnimKey];
    }
    [CATransaction commit];
}

- (void)runEnterZoomWithDuration:(NSTimeInterval)duration completion:(void (^)(void))completion {
    [self animateContentTransformTo:CATransform3DIdentity backdropTo:1.0f duration:duration token:_transitionToken completion:completion];
}

- (void)prepareExitTransitionState {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _backdropView.hidden = NO;
    [_backdropView.layer removeAllAnimations];
    _backdropView.layer.opacity = 1.0f;
    [_zoomView.layer removeAllAnimations];
    _zoomView.pinnedTransform = CATransform3DIdentity;
    [CATransaction commit];
}

- (void)animateContentTransformTo:(CATransform3D)targetTransform
                       backdropTo:(float)backdropTo
                         duration:(NSTimeInterval)duration
                            token:(uint64_t)token
                       completion:(void (^)(void))completion {
    const NSTimeInterval animDuration = fmax(0.24, duration - 0.03);
    CAMediaTimingFunction* timing = [CAMediaTimingFunction functionWithControlPoints:0.25f :0.1f :0.25f :1.0f];

    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    [CATransaction begin];
    [CATransaction setAnimationDuration:animDuration];
    [CATransaction setAnimationTimingFunction:timing];
    [CATransaction setCompletionBlock:^{
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        if (!s || s->_transitionToken != token) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [s->_zoomView.layer removeAnimationForKey:kSXTransformAnimKey];
        s->_zoomView.pinnedTransform = targetTransform;
        if ([s->_backdropView.layer animationForKey:kSXBackdropAnimKey]) {
            [s->_backdropView.layer removeAnimationForKey:kSXBackdropAnimKey];
            s->_backdropView.layer.opacity = backdropTo;
        }
        [CATransaction commit];
        if (completion) completion();
    }];

    CALayer* contentLayer = _zoomView.layer;
    if (contentLayer) {
        CATransform3D fromTransform = contentLayer.presentationLayer
            ? contentLayer.presentationLayer.sublayerTransform
            : contentLayer.sublayerTransform;
        CABasicAnimation* anim = [CABasicAnimation animationWithKeyPath:@"sublayerTransform"];
        SXPreferFullRefreshRate(anim);
        anim.fromValue = [NSValue valueWithCATransform3D:fromTransform];
        anim.toValue = [NSValue valueWithCATransform3D:[_zoomView layerTransformFor:targetTransform]];
        anim.duration = animDuration;
        anim.timingFunction = timing;
        anim.fillMode = kCAFillModeForwards;
        anim.removedOnCompletion = NO;
        [contentLayer addAnimation:anim forKey:kSXTransformAnimKey];
    }

    CALayer* backdropLayer = _backdropView.layer;
    if (backdropLayer) {
        const float fromOpacity = backdropLayer.presentationLayer ? backdropLayer.presentationLayer.opacity : backdropLayer.opacity;
        if (fabsf(fromOpacity - backdropTo) > 0.001f) {
            CABasicAnimation* fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
            SXPreferFullRefreshRate(fade);
            fade.fromValue = @(fromOpacity);
            fade.toValue = @(backdropTo);
            fade.duration = backdropTo > 0.5f ? animDuration * 0.72 : animDuration * 0.85;
            fade.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
            fade.fillMode = kCAFillModeForwards;
            fade.removedOnCompletion = NO;
            [backdropLayer addAnimation:fade forKey:kSXBackdropAnimKey];
        }
    }
    [CATransaction commit];
}

- (void)userRequestedExit {
    if (_isExiting) return;
    if ([self isShownFullScreen] && !_isTransitionInFlight && _prepareTimer == nil && self.window != nil) {
        __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
        [self captureAndBeginFrozenExitAfterFreeze:^{
            SXHTMLVideoFullscreenWindowController* s = weakSelf;
            if (s && s.onUserInitiatedExit) s.onUserInitiatedExit();
        }];
        return;
    }
    if (self.onUserInitiatedExit) self.onUserInitiatedExit();
    [self beginExit];
}

- (void)beginDeferredPageExit:(void (^)(void))proceedBlinkExit {
    if (_isExiting || ![self isShownFullScreen] || _isTransitionInFlight || _prepareTimer != nil || !self.window) {
        if (proceedBlinkExit) proceedBlinkExit();
        return;
    }
    [self captureAndBeginFrozenExitAfterFreeze:proceedBlinkExit];
}

- (void)captureAndBeginFrozenExitAfterFreeze:(void (^)(void))afterFreeze {
    NSWindow* win = self.window;
    if (!win || _isExiting) {
        if (afterFreeze) afterFreeze();
        return;
    }
    _isExiting = YES;
    [self setFullScreenTitlebarControlsVisible:NO];
    _isFadingOutEnterStill = NO;
    [_videoZoom resetAnimated:NO];
    _didStartCustomExitAnimation = NO;
    _exitAnimationFinished = NO;
    _didExitFullScreenReceived = NO;
    _transitionToken += 1;
    const uint64_t token = _transitionToken;

    const NSRect fromRoot = [self fullscreenVideoPictureRectInRootForWindow:win];
    const NSRect fromScreen = [win convertRectToScreen:[_rootView convertRect:fromRoot toView:nil]];
    const CGFloat scale = win.backingScaleFactor;

    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    __weak NSWindow* weakWin = win;
    void (^freezeAndShrink)(CGImageRef _Nullable, BOOL) = ^(CGImageRef _Nullable captured, BOOL isHDR) {
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        NSWindow* w = weakWin;
        if (!s || !w || s->_transitionToken != token || !s->_isExiting) {
            if (afterFreeze) afterFreeze();
            return;
        }
        CGImageRef stillRef = captured;
        BOOL stillIsHDR = isHDR;
        if (!stillRef && s->_latestStill && (CACurrentMediaTime() - s->_latestStillAt) < 1.5) {
            stillRef = (__bridge CGImageRef)s->_latestStill;
            stillIsHDR = s->_latestStillIsHDR;
        }
        if (stillRef) {
            s->_latestStill = (__bridge id)stillRef;
            s->_latestStillIsHDR = stillIsHDR;
            s->_latestStillAt = CACurrentMediaTime();
            if (s.onExitHDRStillCaptured) s.onExitHDRStillCaptured(stillRef, stillIsHDR);
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            [s configureDynamicRangeOfLayer:s->_exitStillLayer isHDR:stillIsHDR];
            [s->_exitStillLayer removeAllAnimations];
            s->_exitStillLayer.contentsGravity = kCAGravityResizeAspectFill;
            [s setStill:(__bridge id)stillRef onLayer:s->_exitStillLayer logicalWidth:NSWidth(fromRoot)];
            s->_exitStillLayer.frame = fromRoot;
            s->_exitStillLayer.opacity = 1.0f;
            s->_exitStillLayer.hidden = NO;
            [s->_enterStillLayer removeAllAnimations];
            s->_enterStillLayer.hidden = YES;
            s->_enterStillLayer.opacity = 1.0f;
            s->_contentHostView.layer.opacity = 0.0f;
            [CATransaction commit];
            [CATransaction flush];
            if (afterFreeze) afterFreeze();
            [s preShrinkExitForWindow:w still:(__bridge id)stillRef isHDR:stillIsHDR
                        windowedStill:nil windowedHDR:NO token:token];
        } else {
            if (afterFreeze) afterFreeze();
            if (s->_sameSpace) {
                [s sameSpaceLiveExitForWindow:w token:token];
            } else {
                [s prepareExitTransitionState];
                s->_isCustomAnimationActive = YES;
                [w toggleFullScreen:nil];
            }
        }
    };

    SXCaptureHDRWindowFrame(win.windowNumber, win.frame, fromScreen, scale, 0.11, ^(CGImageRef _Nullable hdrImage) {
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        if (!s || s->_transitionToken != token || !s->_isExiting) {
            if (afterFreeze) afterFreeze();
            return;
        }
        if (hdrImage) {
            freezeAndShrink(hdrImage, YES);
            return;
        }
        // 1:1 Swift HTMLVideoFullscreenWindowController fallback 1 (JS canvas grab) + fallback 2 (Viz CopyFromSurface crop)
        __block BOOL fired = NO;
        void (^finishFallback)(CGImageRef _Nullable) = ^(CGImageRef _Nullable img) {
            if (fired) return;
            fired = YES;
            SXHTMLVideoFullscreenWindowController* sInner = weakSelf;
            if (sInner) {
                sInner->_stillWaiter = nil;
                sInner->_fallbackSurfaceTrigger = nil;
            }
            freezeAndShrink(img, NO);
        };
        __block BOOL surfaceStarted = NO;
        void (^triggerSurfaceFallback)(void) = ^{
            SXHTMLVideoFullscreenWindowController* sInner = weakSelf;
            if (!sInner || fired || surfaceStarted || sInner->_transitionToken != token || !sInner->_isExiting) return;
            surfaceStarted = YES;
            safarium::WebTab* tab = sInner->_hostedTab;
            if (!tab) {
                finishFallback(NULL);
                return;
            }
            if (!tab->hasNativeChildView()) {
                id player = [sInner copyFullscreenPlayerStill];
                finishFallback((__bridge CGImageRef)player);
                return;
            }
            const NSSize hostSize = sInner->_contentHostView.bounds.size;
            const NSRect localCrop = NSMakeRect(fromRoot.origin.x - sInner->_zoomView.frame.origin.x,
                                                fromRoot.origin.y - sInner->_zoomView.frame.origin.y,
                                                fromRoot.size.width, fromRoot.size.height);
            tab->captureLiveFrameFast([finishFallback, hostSize, localCrop](
                std::shared_ptr<lg::NativeImageSurface> surf, int, int) {
                CGImageRef cropped = NULL;
                if (surf && surf->nativeHandle()) {
                    surf->waitReady();
                    cropped = SXCropIOSurfaceToCGImage((IOSurfaceRef)surf->nativeHandle(), hostSize, localCrop);
                }
                finishFallback(cropped);
                if (cropped) CGImageRelease(cropped);
            });
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.26 * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                finishFallback(NULL);
            });
        };
        s->_stillWaiter = finishFallback;
        s->_fallbackSurfaceTrigger = triggerSurfaceFallback;
        if (s.onRequestFallbackExitStill) s.onRequestFallbackExitStill();
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.05 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), triggerSurfaceFallback);
    });
}

- (id)copyFullscreenPlayerStill {
    if (!_hostedTab) return nil;
    const NSRect viewport = [self contentRectInRoot];
    const CGFloat scale = fmax(1.0, self.window.backingScaleFactor);
    const int expectedWidth = (int)lround(NSWidth(viewport) * scale);
    const int expectedHeight = (int)lround(NSHeight(viewport) * scale);
    int width = 0, height = 0;
    _hostedTab->getDisplayedFrameSize(width, height);
    if (abs(width - expectedWidth) > 4 || abs(height - expectedHeight) > 4) return nil;
    std::vector<uint8_t> bgra;
    if (!_hostedTab->copyCurrentFrameBGRA(bgra, width, height)) return nil;
    if (abs(width - expectedWidth) > 4 || abs(height - expectedHeight) > 4) return nil;
    SXFsLog([NSString stringWithFormat:@"captured fullscreen player %dx%d", width, height]);
    return CFBridgingRelease(SXMakeFullCGImageFromBGRA(bgra.data(), width, height));
}

- (void)beginExit {
    NSWindow* win = self.window;
    if (!win || _isExiting) return;
    if (_prepareTimer != nil) {
        [self cancelImmediately];
        return;
    }
    if (_isTransitionInFlight && !_didFinalizeEnter) {
        _pendingExitAfterEnter = YES;
        return;
    }
    _isExiting = YES;
    [self setFullScreenTitlebarControlsVisible:NO];
    [_videoZoom resetAnimated:NO];
    _didStartCustomExitAnimation = NO;
    _exitAnimationFinished = NO;
    _didExitFullScreenReceived = NO;
    _transitionToken += 1;

    if (![self isShownFullScreen]) {
        [self prepareExitTransitionState];
        [self finishExitAndClose];
        return;
    }

    const uint64_t token = _transitionToken;
    if (_latestStill && (CACurrentMediaTime() - _latestStillAt) < 1.5) {
        if (self.onExitHDRStillCaptured) {
            self.onExitHDRStillCaptured((__bridge CGImageRef)_latestStill, _latestStillIsHDR);
        }
        [self preShrinkExitForWindow:win still:_latestStill isHDR:_latestStillIsHDR
                       windowedStill:nil windowedHDR:NO token:token];
        return;
    }
    if (_hostedTab && !_hostedTab->hasNativeChildView()) {
        id player = [self copyFullscreenPlayerStill];
        if (player) {
            if (self.onPrepareTabForWindowedReturn) self.onPrepareTabForWindowedReturn(_hostedTab);
            [self waitForWindowedStillAndShrink:win fullscreenStill:player isHDR:NO token:token];
            return;
        }
    }
    if (_hostedTab && _hostedTab->hasNativeChildView()) {
        const NSRect fromRoot = [self fullscreenVideoPictureRectInRootForWindow:win];
        const NSSize hostSize = _contentHostView.bounds.size;
        const NSRect localCrop = NSMakeRect(fromRoot.origin.x - _zoomView.frame.origin.x,
                                            fromRoot.origin.y - _zoomView.frame.origin.y,
                                            fromRoot.size.width, fromRoot.size.height);
        __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
        __weak NSWindow* weakWin = win;
        __block BOOL done = NO;
        auto finishExitCapture = ^(CGImageRef _Nullable cropped) {
            if (done) return;
            done = YES;
            SXHTMLVideoFullscreenWindowController* s = weakSelf;
            NSWindow* w = weakWin;
            if (!s || !w || s->_transitionToken != token || !s->_isExiting) return;
            if (cropped) {
                if (s.onExitHDRStillCaptured) s.onExitHDRStillCaptured(cropped, NO);
                [s preShrinkExitForWindow:w still:(__bridge id)cropped isHDR:NO
                            windowedStill:nil windowedHDR:NO token:token];
                return;
            }
            if (s->_sameSpace) [s sameSpaceLiveExitForWindow:w token:token];
            else {
                [s prepareExitTransitionState];
                s->_isCustomAnimationActive = YES;
                [w toggleFullScreen:nil];
            }
        };
        _hostedTab->captureLiveFrameFast([finishExitCapture, hostSize, localCrop](
            std::shared_ptr<lg::NativeImageSurface> surf, int, int) {
            CGImageRef cropped = NULL;
            if (surf && surf->nativeHandle()) {
                surf->waitReady();
                cropped = SXCropIOSurfaceToCGImage((IOSurfaceRef)surf->nativeHandle(), hostSize, localCrop);
            }
            finishExitCapture(cropped);
            if (cropped) CGImageRelease(cropped);
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.22 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            finishExitCapture(NULL);
        });
        return;
    }
    if (_sameSpace) {
        [self sameSpaceLiveExitForWindow:win token:token];
    } else {
        [self prepareExitTransitionState];
        _isCustomAnimationActive = YES;
        [win toggleFullScreen:nil];
    }
}

- (void)waitForWindowedStillAndShrink:(NSWindow*)win fullscreenStill:(id)fullscreenStill
                                 isHDR:(BOOL)isHDR token:(uint64_t)token {
    const CFTimeInterval deadline = CACurrentMediaTime() + 0.12;
    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    __weak NSWindow* weakWin = win;
    const NSInteger hz = win.screen.maximumFramesPerSecond;
    _prepareTimer = [NSTimer timerWithTimeInterval:1.0 / (hz > 0 ? hz : 60) repeats:YES block:^(NSTimer* timer) {
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        NSWindow* w = weakWin;
        if (!s || !w || s->_transitionToken != token || !s->_isExiting) {
            [timer invalidate];
            return;
        }
        id windowed = s.copyWindowedPlayerStill ? s.copyWindowedPlayerStill() : nil;
        if (!windowed && CACurrentMediaTime() < deadline) return;
        [timer invalidate];
        s->_prepareTimer = nil;
        if (windowed && s.onWindowedPlayerStillCaptured) s.onWindowedPlayerStillCaptured(windowed, NO);
        [s preShrinkExitForWindow:w still:fullscreenStill isHDR:isHDR
                   windowedStill:windowed windowedHDR:NO token:token];
    }];
    [[NSRunLoop mainRunLoop] addTimer:_prepareTimer forMode:NSRunLoopCommonModes];
}

- (void)preShrinkExitForWindow:(NSWindow*)win still:(id)still isHDR:(BOOL)isHDR
                 windowedStill:(id)windowedStill windowedHDR:(BOOL)windowedHDR token:(uint64_t)token {
    const NSRect from = [self fullscreenVideoPictureRectInRootForWindow:win];
    const NSRect to = [_rootView convertRect:[win convertRectFromScreen:[self resolvedSourceScreenRectForWindow:win]] fromView:nil];
    SXFsLog([NSString stringWithFormat:@"pre-shrink exit from=%@ to=%@", NSStringFromRect(from), NSStringFromRect(to)]);
    _didPreShrinkExit = YES;

    BOOL showsBrowserBehind = NO;
    if (_sameSpace) {
        _isPresented = NO;
        [self restorePresentationOptions];
        showsBrowserBehind = self.browserWindow ? self.browserWindow.isVisible : NO;
    }
    // The browser slides back underneath the landed frame during a native Space exit.
    // Hide its copy of the video until the window and the overlay line up.
    if (self.onExitStillAnchored) self.onExitStillAnchored();

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _backdropView.hidden = NO;
    [_backdropView.layer removeAllAnimations];
    _backdropView.layer.opacity = 1.0f;
    _contentHostView.layer.opacity = 0.0f;
    [self configureDynamicRangeOfLayer:_exitStillLayer isHDR:isHDR];
    if (!windowedStill && self.fillsSourceRect) _exitStillLayer.contentsGravity = kCAGravityResizeAspectFill;
    _enterStillLayer.hidden = YES;
    [self setStill:still onLayer:_exitStillLayer logicalWidth:NSWidth(from)];
    [self prepareDestinationStill:windowedStill isHDR:windowedHDR frame:from
                     logicalWidth:NSWidth(to) above:_exitStillLayer];
    _exitStillLayer.frame = from;
    _exitStillLayer.hidden = NO;
    [CATransaction commit];
    [CATransaction flush];

    // The still now owns the animation. Detach and reattach the native view into
    // the browser window before resizing so Chromium lays out the windowed page
    // behind the opaque placeholder during the Space transition.
    _liveWebView.inputDisabled = YES;
    if (_hostedTab && _hostedTab->hasNativeChildView()) _liveWebView.tab = nullptr;
    if (!_preparedWindowedReturn && _hostedTab && self.onPrepareTabForWindowedReturn) {
        _preparedWindowedReturn = YES;
        self.onPrepareTabForWindowedReturn(_hostedTab);
    }

    const NSTimeInterval duration = _sameSpace ? kSXSameSpaceExitDuration : 0.32;
    CAMediaTimingFunction* timing = [CAMediaTimingFunction functionWithControlPoints:0.25f :0.1f :0.25f :1.0f];

    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    __weak NSWindow* weakWin = win;
    [CATransaction begin];
    [CATransaction setAnimationDuration:duration];
    [CATransaction setAnimationTimingFunction:timing];
    [CATransaction setCompletionBlock:^{
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        NSWindow* w = weakWin;
        if (!s || !w || s->_transitionToken != token || !s->_isExiting) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [s landStillLayer:s->_exitStillLayer at:to];
        [s->_exitStillLayer removeAnimationForKey:@"sxExitPos"];
        [s->_exitStillLayer removeAnimationForKey:@"sxExitSize"];
        if (showsBrowserBehind) {
            s->_backdropView.layer.opacity = 0.0f;
            [s->_backdropView.layer removeAnimationForKey:kSXBackdropAnimKey];
        }
        [CATransaction commit];
        if (s->_sameSpace) {
            [s finishSameSpaceExitAfterStillLandedWithToken:token];
            return;
        }
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        w.opaque = NO;
        w.backgroundColor = NSColor.clearColor;
        // Keep the backdrop behind the video until AppKit has brought the browser Space back.
        [s->_backdropView.layer removeAnimationForKey:kSXBackdropAnimKey];
        s->_backdropView.layer.opacity = 1.0f;
        [CATransaction commit];
        [CATransaction flush];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.034 * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            SXHTMLVideoFullscreenWindowController* s2 = weakSelf;
            NSWindow* w2 = weakWin;
            if (!s2 || !w2 || s2->_transitionToken != token || !s2->_isExiting) return;
            s2->_isCustomAnimationActive = YES;
            [w2 toggleFullScreen:nil];
        });
    }];

    CABasicAnimation* pos = [CABasicAnimation animationWithKeyPath:@"position"];
    SXPreferFullRefreshRate(pos);
    pos.fromValue = [NSValue valueWithPoint:NSMakePoint(NSMidX(from), NSMidY(from))];
    pos.toValue = [NSValue valueWithPoint:NSMakePoint(NSMidX(to), NSMidY(to))];
    pos.fillMode = kCAFillModeForwards;
    pos.removedOnCompletion = NO;

    CABasicAnimation* size = [CABasicAnimation animationWithKeyPath:@"bounds.size"];
    SXPreferFullRefreshRate(size);
    size.fromValue = [NSValue valueWithSize:from.size];
    size.toValue = [NSValue valueWithSize:to.size];
    size.fillMode = kCAFillModeForwards;
    size.removedOnCompletion = NO;

    [_exitStillLayer addAnimation:pos forKey:@"sxExitPos"];
    [_exitStillLayer addAnimation:size forKey:@"sxExitSize"];
    [self animateDestinationStillWithPosition:pos size:size duration:duration];

    if (showsBrowserBehind) {
        CABasicAnimation* fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
        SXPreferFullRefreshRate(fade);
        fade.fromValue = @(1.0f);
        fade.toValue = @(0.0f);
        fade.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        fade.fillMode = kCAFillModeForwards;
        fade.removedOnCompletion = NO;
        [_backdropView.layer addAnimation:fade forKey:kSXBackdropAnimKey];
    }
    [CATransaction commit];
}

- (void)finishSameSpaceExitAfterStillLandedWithToken:(uint64_t)token {
    if (self.onExitStillLanded) self.onExitStillLanded();
    [CATransaction flush];
    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.034 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        if (!s || s->_transitionToken != token || !s->_isExiting) return;
        [s finishExitAndClose];
    });
}

- (void)sameSpaceLiveExitForWindow:(NSWindow*)win token:(uint64_t)token {
    _isPresented = NO;
    [self restorePresentationOptions];
    [self prepareExitTransitionState];
    CATransform3D endTransform = [self transformForFittingContentInScreenRect:[self resolvedSourceScreenRectForWindow:win] window:win];
    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    [self animateContentTransformTo:endTransform backdropTo:0.0f duration:(kSXSameSpaceExitDuration + 0.03) token:token completion:^{
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        if (s && s->_isExiting) [s finishExitAndClose];
    }];
}

- (void)resetLayerAnimations {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [_zoomView.layer removeAnimationForKey:kSXTransformAnimKey];
    _zoomView.pinnedTransform = CATransform3DIdentity;
    [_backdropView.layer removeAnimationForKey:kSXBackdropAnimKey];
    [_enterStillLayer removeAllAnimations];
    _enterStillLayer.hidden = YES;
    _enterStillLayer.opacity = 1.0f;
    _enterStillLayer.contents = nil;
    [self removeDestinationStill];
    [_exitStillLayer removeAllAnimations];
    _exitStillLayer.hidden = YES;
    _exitStillLayer.opacity = 1.0f;
    _exitStillLayer.contents = nil;
    _contentHostView.layer.opacity = 1.0f;
    [CATransaction commit];
}

- (void)finalizeEnterIfReady {
    if (_didFinalizeEnter || !(_enterAnimationFinished && _didEnterFullScreenReceived) || _isExiting) return;
    _didFinalizeEnter = YES;
    SXFsLog([NSString stringWithFormat:@"finalizeEnterIfReady frame=%@", NSStringFromRect(self.window.frame)]);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [_zoomView.layer removeAnimationForKey:kSXTransformAnimKey];
    _zoomView.pinnedTransform = CATransform3DIdentity;
    [_backdropView.layer removeAnimationForKey:kSXBackdropAnimKey];
    _backdropView.layer.opacity = 1.0f;
    if (_sameSpace) {
        _backdropView.hidden = NO;
    } else {
        _backdropView.hidden = YES;
        self.window.opaque = YES;
        self.window.backgroundColor = NSColor.blackColor;
    }
    [CATransaction commit];

    if (_enterStillCovering) {
        __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
        NSTimeInterval wait = _hasEnterPainted ? fmax(0.0, 0.034 - (CACurrentMediaTime() - _enterPaintedAt)) : 0.45;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(wait * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
            [weakSelf revealLiveContentAfterEnterStill];
        });
    }

    [self.window makeKeyAndOrderFront:nil];
    [self.window makeFirstResponder:_liveWebView];
    if (_hostedTab) _hostedTab->setFocus(true);
    if (self.onDidFinishEnter) self.onDidFinishEnter();

    if (_pendingExitAfterEnter) {
        _pendingExitAfterEnter = NO;
        [self beginExit];
    }
}

- (void)finalizeExitIfReady {
    if (!(_exitAnimationFinished && _didExitFullScreenReceived)) return;
    SXFsLog(@"finalizeExitIfReady");
    [self finishExitAndClose];
}

- (void)returnTabToBrowserIfNeeded {
    if (_hasReturnedTab || !_hostedTab) return;
    _hasReturnedTab = YES;
    _hostedTab->setFrameObserver({});
    _liveWebView.tab = nullptr;
    if (self.onReturnTabToBrowser) self.onReturnTabToBrowser(_hostedTab);
}

- (void)finishExitAndClose {
    _isTransitionInFlight = NO;
    _isCustomAnimationActive = NO;
    _isPresented = NO;
    [self restorePresentationOptions];
    if (self.onExitStillLanded) self.onExitStillLanded();
    [CATransaction flush];
    if (self.window) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        self.window.alphaValue = 0.0;
        [self.window orderOut:nil];
        [CATransaction commit];
        [CATransaction flush];
    }
    [self returnTabToBrowserIfNeeded];
    [self resetLayerAnimations];
    [_liveWebView clearSurfaces];
    [self.window close];
    if (self.onDidFinishExit) self.onDidFinishExit();
}

- (void)clearCallbacks {
    self.onExitStillAnchored = nil;
    self.onExitStillLanded = nil;
    self.onWillStartLiveExit = nil;
    self.onExitHDRStillCaptured = nil;
    self.onRequestFallbackExitStill = nil;
    _stillWaiter = nil;
    _fallbackSurfaceTrigger = nil;
    _latestStill = nil;
    self.copyWindowedPlayerStill = nil;
    self.onWindowedPlayerStillCaptured = nil;
    self.enterPlayerStill = nil;
    self.onDidFinishEnter = nil;
    self.onWillStartEnterZoom = nil;
    self.onUserInitiatedExit = nil;
    self.onPrepareTabForWindowedReturn = nil;
    self.onReturnTabToBrowser = nil;
    self.onDidFinishExit = nil;
    _sourceScreenRectProvider = nil;
}

- (void)cancelImmediately {
    _transitionToken += 1;
    [_prepareTimer invalidate];
    _prepareTimer = nil;
    _isExiting = YES;
    _pendingExitAfterEnter = NO;
    _isCustomAnimationActive = NO;
    _isTransitionInFlight = NO;
    if (self.window) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        self.window.alphaValue = 0.0;
        [self.window orderOut:nil];
        [CATransaction commit];
        [CATransaction flush];
    }
    _isPresented = NO;
    [self restorePresentationOptions];
    [self returnTabToBrowserIfNeeded];
    [_videoZoom attachToTab:nullptr];
    _hostedTab = nullptr;
    _liveWebView.tab = nullptr;
    [self resetLayerAnimations];
    [_liveWebView clearSurfaces];
    void (^didFinish)(void) = self.onDidFinishExit;
    [self clearCallbacks];
    if (self.window) {
        if ((self.window.styleMask & NSWindowStyleMaskFullScreen) != 0) {
            [self.window toggleFullScreen:nil];
        }
        [self.window close];
    }
    if (didFinish) didFinish();
}

// MARK: NSWindowDelegate (Custom Space Fullscreen Animations)

- (BOOL)windowShouldClose:(NSWindow*)sender {
    (void)sender;
    if (!_isExiting) {
        [self userRequestedExit];
        return NO;
    }
    return YES;
}

- (NSApplicationPresentationOptions)window:(NSWindow*)window
      willUseFullScreenPresentationOptions:(NSApplicationPresentationOptions)proposedOptions {
    (void)window;
    return (proposedOptions |
            NSApplicationPresentationFullScreen |
            NSApplicationPresentationAutoHideMenuBar |
            NSApplicationPresentationAutoHideDock |
            NSApplicationPresentationAutoHideToolbar) &
           ~(NSApplicationPresentationHideDock | NSApplicationPresentationHideMenuBar);
}

- (NSArray<NSWindow*>*)customWindowsToEnterFullScreenForWindow:(NSWindow*)window onScreen:(NSScreen*)screen {
    (void)screen;
    return _isCustomAnimationActive ? @[ window ] : nil;
}

- (NSArray<NSWindow*>*)customWindowsToExitFullScreenForWindow:(NSWindow*)window {
    return _isCustomAnimationActive ? @[ window ] : nil;
}

- (void)window:(NSWindow*)window startCustomAnimationToEnterFullScreenOnScreen:(NSScreen*)screen withDuration:(NSTimeInterval)duration {
    SXFsLog([NSString stringWithFormat:@"startCustomEnter duration=%.3f winFrame=%@ screen=%@",
             duration, NSStringFromRect(window.frame), NSStringFromRect(screen.frame)]);
    _didStartCustomEnterAnimation = YES;
    const NSRect targetFrame = SXFullScreenFrameForScreen(screen);
    _fullScreenTargetFrame = targetFrame;
    if (_didPreZoomEnter) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        window.opaque = YES;
        window.hasShadow = NO;
        window.backgroundColor = NSColor.blackColor;
        if (!NSEqualRects(window.frame, targetFrame)) {
            [window setFrame:targetFrame display:NO];
            _zoomView.frame = [self contentRectInRoot];
            _contentHostView.frame = _zoomView.bounds;
            _liveWebView.frame = _contentHostView.bounds;
            [_liveWebView syncTabSizeToBounds];
            if (_enterStillCovering) {
                NSRect picRect = _hostedTab && _hostedTab->hasNativeChildView() && self.fillsSourceRect
                    ? [self fullscreenVideoPictureRectInRootForWindow:window] : [self contentRectInRoot];
                _enterStillLayer.frame = NSMakeRect(picRect.origin.x - _zoomView.frame.origin.x,
                                                    picRect.origin.y - _zoomView.frame.origin.y,
                                                    picRect.size.width, picRect.size.height);
            }
        }
        _zoomView.pinnedTransform = CATransform3DIdentity;
        _backdropView.layer.opacity = 1.0f;
        [CATransaction commit];
        _enterAnimationFinished = YES;
        [self finalizeEnterIfReady];
        return;
    }

    _enterAnimationFinished = NO;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    window.opaque = NO;
    window.hasShadow = NO;
    window.backgroundColor = NSColor.clearColor;
    if (!NSEqualRects(window.frame, targetFrame)) {
        [window setFrame:targetFrame display:NO];
        _zoomView.frame = [self contentRectInRoot];
        _contentHostView.frame = _zoomView.bounds;
        _liveWebView.frame = _contentHostView.bounds;
        [_liveWebView syncTabSizeToBounds];
        NSRect srcRect = [self resolvedSourceScreenRectForWindow:window];
        _zoomView.pinnedTransform = [self transformForFittingContentInScreenRect:srcRect window:window];
    }
    [CATransaction commit];

    _transitionToken += 1;
    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    [self runEnterZoomWithDuration:duration completion:^{
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        if (!s) return;
        s->_enterAnimationFinished = YES;
        [s finalizeEnterIfReady];
    }];
}

- (void)window:(NSWindow*)window startCustomAnimationToExitFullScreenWithDuration:(NSTimeInterval)duration {
    SXFsLog([NSString stringWithFormat:@"startCustomExit duration=%.3f winFrame=%@", duration, NSStringFromRect(window.frame)]);
    _didStartCustomExitAnimation = YES;
    _exitAnimationFinished = NO;
    __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
    // The video has already landed. Keep its backdrop opaque until AppKit
    // finishes moving the desktop Space underneath this window.
    if (_didPreShrinkExit) return;

    NSRect targetRect = [self resolvedSourceScreenRectForWindow:window];
    CATransform3D endTransform = [self transformForFittingContentInScreenRect:targetRect window:window];

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    window.opaque = NO;
    window.hasShadow = NO;
    window.backgroundColor = NSColor.clearColor;
    _backdropView.layer.opacity = 1.0f;
    _zoomView.pinnedTransform = CATransform3DIdentity;
    [CATransaction commit];

    _transitionToken += 1;
    const uint64_t token = _transitionToken;
    [self animateContentTransformTo:endTransform backdropTo:0.0f duration:duration token:token completion:^{
        SXHTMLVideoFullscreenWindowController* s = weakSelf;
        if (!s) return;
        s->_exitAnimationFinished = YES;
        [s finalizeExitIfReady];
    }];
}

- (void)windowWillEnterFullScreen:(NSNotification*)note {
    (void)note;
    _isTransitionInFlight = YES;
}

- (void)windowDidEnterFullScreen:(NSNotification*)note {
    (void)note;
    SXFsLog([NSString stringWithFormat:@"windowDidEnterFullScreen frame=%@", NSStringFromRect(self.window.frame)]);
    _isTransitionInFlight = NO;
    _isCustomAnimationActive = NO;
    _didEnterFullScreenReceived = YES;
    if (self.window) {
        if (self.window.screen) {
            SXObservedFullScreenFrames()[SXScreenKey(self.window.screen)] = [NSValue valueWithRect:self.window.frame];
        }
        _fullScreenTargetFrame = self.window.frame;
        _zoomView.frame = [self contentRectInRoot];
        _contentHostView.frame = _zoomView.bounds;
        _liveWebView.frame = _contentHostView.bounds;
        [_liveWebView syncTabSizeToBounds];
        if (!_isExiting) {
            [self setFullScreenTitlebarControlsVisible:YES];
        }
    }
    _enterAnimationFinished = YES;
    [self finalizeEnterIfReady];
}

- (void)windowDidResize:(NSNotification*)note {
    (void)note;
    NSWindow* win = self.window;
    if (!win || _isExiting || ![self isShownFullScreen]) return;
    _fullScreenTargetFrame = win.frame;
    if (win.screen) {
        SXObservedFullScreenFrames()[SXScreenKey(win.screen)] = [NSValue valueWithRect:win.frame];
    }
    _zoomView.frame = [self contentRectInRoot];
    _contentHostView.frame = _zoomView.bounds;
    _liveWebView.frame = _contentHostView.bounds;
    [_liveWebView syncTabSizeToBounds];
}

- (void)windowDidChangeScreen:(NSNotification*)note {
    (void)note;
    [self windowDidResize:note];
}

- (void)windowDidChangeBackingProperties:(NSNotification*)note {
    (void)note;
    if (!_isExiting) [_liveWebView syncTabSizeToBounds];
}

- (void)windowDidFailToEnterFullScreen:(NSWindow*)window {
    (void)window;
    _isTransitionInFlight = NO;
    _isCustomAnimationActive = NO;
    if (!_isExiting) {
        _isExiting = YES;
        if (self.onUserInitiatedExit) self.onUserInitiatedExit();
    }
    [self finishExitAndClose];
}

- (void)windowWillExitFullScreen:(NSNotification*)note {
    (void)note;
    _isTransitionInFlight = YES;
    [self setFullScreenTitlebarControlsVisible:NO];
    if (!_isExiting) {
        _isExiting = YES;
        _didStartCustomExitAnimation = NO;
        _exitAnimationFinished = NO;
        _didExitFullScreenReceived = NO;
        _isCustomAnimationActive = YES;
        [self prepareExitTransitionState];
        if (self.onUserInitiatedExit) self.onUserInitiatedExit();
    }
}

- (void)windowDidExitFullScreen:(NSNotification*)note {
    (void)note;
    SXFsLog([NSString stringWithFormat:@"windowDidExitFullScreen animDone=%d", _exitAnimationFinished]);
    _isTransitionInFlight = NO;
    _isCustomAnimationActive = NO;
    _didExitFullScreenReceived = YES;
    if (_didPreShrinkExit && _didStartCustomExitAnimation) {
        // Fading during the Space switch exposes moving windows and can skip
        // the last frames of the fade. Reveal the settled desktop instead.
        const uint64_t token = ++_transitionToken;
        __weak SXHTMLVideoFullscreenWindowController* weakSelf = self;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [CATransaction setCompletionBlock:^{
            SXHTMLVideoFullscreenWindowController* s = weakSelf;
            if (!s || s->_transitionToken != token) return;
            s->_exitAnimationFinished = YES;
            [s finalizeExitIfReady];
        }];
        CABasicAnimation* fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
        SXPreferFullRefreshRate(fade);
        fade.fromValue = @1.0;
        fade.toValue = @0.0;
        fade.duration = kSXRevealFadeDuration;
        fade.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        _backdropView.layer.opacity = 0.0f;
        [_backdropView.layer addAnimation:fade forKey:kSXBackdropAnimKey];
        [CATransaction commit];
        return;
    }
    if (!_didStartCustomExitAnimation) _exitAnimationFinished = YES;
    [self finalizeExitIfReady];
}

- (void)windowDidBecomeKey:(NSNotification*)note {
    (void)note;
    if (_hostedTab && !_isExiting) {
        if (self.window.firstResponder != _liveWebView) {
            [self.window makeFirstResponder:_liveWebView];
        }
        _hostedTab->setFocus(true);
        [_liveWebView restoreActiveCursor];
    }
}

- (void)windowDidResignKey:(NSNotification*)note {
    (void)note;
    [_liveWebView clearButtonState];
    [_videoZoom endPhysicalGestureIfNeeded];
    if (_hostedTab && !_isExiting) {
        _hostedTab->setFocus(false);
    }
}

- (void)windowDidResignMain:(NSNotification*)note {
    (void)note;
    [_videoZoom endPhysicalGestureIfNeeded];
}

- (void)windowDidFailToExitFullScreen:(NSWindow*)window {
    (void)window;
    if (!_isExiting) {
        _isExiting = YES;
        if (self.onUserInitiatedExit) self.onUserInitiatedExit();
    }
    [self finishExitAndClose];
}
@end

// MARK: - Native macOS Video Player "..." Menu (1:1 from SXBrowserClient.mm:1480-1567)

@interface SXVideoMenuTarget : NSObject
@property (nonatomic, assign) double rate;
@property (nonatomic, assign) BOOL isStatsToggle;
@property (nonatomic, copy, nullable) void (^onPick)(double rate, BOOL isStats);
- (void)picked:(id)sender;
@end

@implementation SXVideoMenuTarget
- (void)picked:(id)sender {
    (void)sender;
    if (self.onPick) self.onPick(self.rate, self.isStatsToggle);
}
@end

@interface SXContextMenuTarget : NSObject
@property (nonatomic, assign) int actionId;
@property (nonatomic, copy, nullable) void (^onPick)(int actionId);
- (void)picked:(id)sender;
@end

@implementation SXContextMenuTarget
- (void)picked:(id)sender {
    (void)sender;
    if (self.onPick) self.onPick(self.actionId);
}
@end

static void SXPopulateContextMenu(NSMenu* menu,
                                  const std::vector<safarium::FullscreenMenuItem>& items,
                                  NSMutableArray<SXContextMenuTarget*>* targets,
                                  void (^onPick)(int actionId)) {
    for (const auto& it : items) {
        if (it.separator) {
            [menu addItem:[NSMenuItem separatorItem]];
            continue;
        }
        NSString* title = [NSString stringWithUTF8String:it.label.c_str()] ?: @"";
        NSMenuItem* mi = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
        if (!it.children.empty()) {
            NSMenu* sub = [[NSMenu alloc] initWithTitle:title];
            sub.autoenablesItems = NO;
            sub.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
            SXPopulateContextMenu(sub, it.children, targets, onPick);
            mi.submenu = sub;
            mi.enabled = it.enabled ? YES : NO;
        } else if (it.actionId > 0 && it.enabled) {
            SXContextMenuTarget* t = [[SXContextMenuTarget alloc] init];
            t.actionId = it.actionId;
            t.onPick = onPick;
            [targets addObject:t];
            mi.target = t;
            mi.action = @selector(picked:);
            mi.enabled = YES;
        } else {
            mi.enabled = NO;
        }
        mi.state = it.checked ? NSControlStateValueOn : NSControlStateValueOff;
        [menu addItem:mi];
    }
}

static void SXShowNativeVideoMenu(NSView* hostView,
                                  NSPoint appKitPoint,
                                  safarium::WebTab* tab,
                                  double curRate,
                                  BOOL showStats) {
    if (!hostView || !tab) return;
    NSMenu* menu = [[NSMenu alloc] initWithTitle:@""];
    menu.autoenablesItems = NO;
    NSMutableArray<SXVideoMenuTarget*>* targets = [NSMutableArray array];

    if (@available(macOS 14.0, *)) {
        [menu addItem:[NSMenuItem sectionHeaderWithTitle:@"Playback Speed"]];
    } else {
        NSMenuItem* hdr = [[NSMenuItem alloc] initWithTitle:@"Playback Speed" action:nil keyEquivalent:@""];
        hdr.enabled = NO;
        [menu addItem:hdr];
    }

    NSArray<NSNumber*>* rates = @[ @0.5, @1.0, @1.25, @1.5, @2.0 ];
    NSArray<NSString*>* labels = @[ @"0.5\u00d7", @"1\u00d7", @"1.25\u00d7", @"1.5\u00d7", @"2\u00d7" ];
    for (NSUInteger i = 0; i < rates.count; ++i) {
        const double r = [rates[i] doubleValue];
        SXVideoMenuTarget* t = [[SXVideoMenuTarget alloc] init];
        t.rate = r;
        t.isStatsToggle = NO;
        t.onPick = ^(double pickedRate, BOOL isStats) {
            (void)isStats;
            char js[160];
            snprintf(js, sizeof(js), "window.__sxActiveVideoMenu && window.__sxActiveVideoMenu.setRate(%.3f);", pickedRate);
            tab->executeJavaScript(js);
        };
        [targets addObject:t];
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:labels[i] action:@selector(picked:) keyEquivalent:@""];
        item.target = t;
        item.enabled = YES;
        item.state = (fabs(curRate - r) < 0.01) ? NSControlStateValueOn : NSControlStateValueOff;
        [menu addItem:item];
    }

    [menu addItem:[NSMenuItem separatorItem]];

    SXVideoMenuTarget* stTarget = [[SXVideoMenuTarget alloc] init];
    stTarget.isStatsToggle = YES;
    stTarget.onPick = ^(double pickedRate, BOOL isStats) {
        (void)pickedRate; (void)isStats;
        tab->executeJavaScript("window.__sxActiveVideoMenu && window.__sxActiveVideoMenu.toggleStats();");
    };
    [targets addObject:stTarget];
    NSMenuItem* statsItem = [[NSMenuItem alloc]
        initWithTitle:(showStats ? @"Hide Media Statistics" : @"Show Media Statistics")
               action:@selector(picked:)
        keyEquivalent:@""];
    statsItem.target = stTarget;
    statsItem.enabled = YES;
    [menu addItem:statsItem];

    [menu popUpMenuPositioningItem:nil atLocation:appKitPoint inView:hostView];
    (void)targets;
}

// MARK: - C++ FullscreenHost::Impl (1:1 from SafariWindowController.swift fullscreen orchestration)

namespace safarium {

static NSWindow* _Nullable findOwningBrowserWindow() {
    auto isBrowserWin = [](NSWindow* w) -> BOOL {
        if (!w || !w.isVisible) return NO;
        if ([w isKindOfClass:[SXHTMLVideoFullscreenWindow class]]) return NO;
        if ([w isKindOfClass:[NSPanel class]]) return NO;
        if (w.sheetParent != nil) return NO;
        return w.frame.size.width >= 300.0 && w.frame.size.height >= 200.0;
    };
    if (isBrowserWin(NSApp.keyWindow)) return NSApp.keyWindow;
    if (isBrowserWin(NSApp.mainWindow)) return NSApp.mainWindow;
    for (NSWindow* w in NSApp.orderedWindows) {
        if (isBrowserWin(w)) return w;
    }
    return nil;
}

struct FullscreenHost::Impl {
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    FullscreenHostCallbacks cb;
    __weak NSWindow* browserWindow = nil;

    bool isHTMLFullscreenActive = false;
    bool inWindowFullscreenActive = false;
    bool fullscreenTabSelected = false;
    uint64_t fsTabSlotId = 0;
    uint64_t activeControllerSlotId = 0;
    WebTab* fsTab = nullptr;
    uint64_t animToken = 0;

    SXHTMLVideoFullscreenWindowController* fsController = nil;
    SXHTMLVideoFullscreenTabOverlayView* tabOverlay = nil;
    id tabOverlayOcclusionObserver = nil;
    CALayer* placeholderLayer = nil;
    CALayer* placeholderStillLayer = nil;
    NSTimer* placeholderRemovalTimer = nil;
    uint64_t placeholderTabSlotId = 0;
    WebTab* placeholderTab = nullptr;
    bool placeholderStillBlanked = false;
    bool hasPaintedSignal = false;
    CFTimeInterval windowedPlayerResizeAt = 0.0;
    CFTimeInterval paintedSignalAt = 0.0;

    // Per-tab cached source rect (CSS top-down coords in web page viewport) & aspect ratio.
    struct TimedRect { NSRect rect; CFTimeInterval updatedAt; };
    struct TimedAspect { CGFloat aspect; CFTimeInterval updatedAt; };
    struct TimedStill { id image; bool isHDR; CFTimeInterval at; };
    struct TimedSurface { id ioSurface; CFTimeInterval at; };
    std::unordered_map<uint64_t, TimedRect> lastVideoRectByTab;
    std::unordered_map<uint64_t, TimedAspect> videoAspectByTab;
    std::unordered_map<uint64_t, TimedStill> latestVideoStillByTab;
    std::unordered_map<uint64_t, TimedSurface> preEnterSurfaceByTab;
    std::unordered_set<uint64_t> sourceFillTabs;

    bool hasSavedSourceLocalRect = false;
    NSRect savedSourceLocalRect = NSZeroRect; // AppKit bottom-left in browser contentView

    id enterPlayerStill = nil;
    bool enterPlayerStillIsHDR = false;
    id exitPlayerStill = nil;
    bool exitPlayerStillIsHDR = false;
    bool launchPending = false;
    NSTimer* enterFocusTimer = nil;
    uint64_t enterGateToken = 0;
    uint64_t enterGateSlotId = 0;

    explicit Impl(FullscreenHostCallbacks callbacks) : cb(std::move(callbacks)) {}

    ~Impl() {
        alive->store(false, std::memory_order_release);
        cancelImmediately();
    }

    NSWindow* resolveBrowserWindow() {
        if (cb.ownerWindowHandle) {
            const uintptr_t handle = cb.ownerWindowHandle();
            if (handle != 0) {
                NSWindow* owned = [NSApp windowWithWindowNumber:(NSInteger)handle];
                if (owned && owned.isVisible && ![owned isKindOfClass:[SXHTMLVideoFullscreenWindow class]]) {
                    browserWindow = owned;
                    return owned;
                }
            }
        }
        NSWindow* w = browserWindow;
        if (w && w.isVisible) return w;
        w = findOwningBrowserWindow();
        if (w) browserWindow = w;
        return w;
    }

    // Keep the saved video and framebuffer crops in bottom-left coordinates.
    // GlassMetalView is flipped, so convert only at the NSView boundary.
    static NSRect contentViewRect(NSView* view, NSRect rect) {
        if (view.isFlipped) rect.origin.y = view.bounds.size.height - NSMaxY(rect);
        return NSOffsetRect(rect, NSMinX(view.bounds), NSMinY(view.bounds));
    }

    NSRect webContentAppKitRectInWindow(NSWindow* win) const {
        if (!win || !win.contentView) return NSZeroRect;
        NSRect bounds = NSMakeRect(0, 0, NSWidth(win.contentView.bounds), NSHeight(win.contentView.bounds));
        if (!cb.webBounds) return bounds;
        lg::Rect r = cb.webBounds();
        if (r.w <= 1.0f || r.h <= 1.0f) return bounds;
        return NSMakeRect(r.x, bounds.size.height - (r.y + r.h), r.w, r.h);
    }

    NSRect sourceScreenRectForTab(uint64_t tabSlotId, NSWindow* win) {
        if (!win || !win.contentView) return NSZeroRect;
        NSView* cv = win.contentView;
        const NSRect webLocal = webContentAppKitRectInWindow(win);
        if (hasSavedSourceLocalRect) {
            NSRect clipped = NSIntersectionRect(savedSourceLocalRect, webLocal);
            if (clipped.size.width > 40.0 && clipped.size.height > 40.0) {
                return [win convertRectToScreen:[cv convertRect:contentViewRect(cv, clipped) toView:nil]];
            }
        }
        auto it = lastVideoRectByTab.find(tabSlotId);
        if (it != lastVideoRectByTab.end() && (CACurrentMediaTime() - it->second.updatedAt) < 30.0) {
            const float zoom = cb.pageZoomFactor ? std::max(0.25f, cb.pageZoomFactor()) : 1.0f;
            const NSRect r = it->second.rect;
            const CGFloat w = r.size.width * zoom;
            const CGFloat h = r.size.height * zoom;
            const CGFloat x = webLocal.origin.x + r.origin.x * zoom;
            const CGFloat yAppKit = NSMaxY(webLocal) - (r.origin.y * zoom) - h;
            const NSRect localVideo = NSIntersectionRect(NSMakeRect(x, yAppKit, w, h), webLocal);
            if (localVideo.size.width > 40.0 && localVideo.size.height > 40.0) {
                savedSourceLocalRect = localVideo;
                hasSavedSourceLocalRect = true;
                return [win convertRectToScreen:[cv convertRect:contentViewRect(cv, localVideo) toView:nil]];
            }
        }
        return [win convertRectToScreen:[cv convertRect:contentViewRect(cv, webLocal) toView:nil]];
    }

    void applyPlaceholderVideoStill() {
        if (!placeholderLayer || !hasSavedSourceLocalRect) return;
        if (!exitPlayerStill && !placeholderStillBlanked) return;
        NSWindow* win = resolveBrowserWindow();
        if (!win) return;
        NSView* view = win.contentView;
        if (!view.layer || placeholderLayer.superlayer != view.layer) return;
        const NSRect videoFrame = [view convertRectToLayer:contentViewRect(view, savedSourceLocalRect)];
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (!placeholderStillLayer) {
            placeholderStillLayer = [CALayer layer];
            placeholderStillLayer.actions = @{ @"position": [NSNull null], @"bounds": [NSNull null],
                                               @"contents": [NSNull null], @"opacity": [NSNull null] };
            placeholderStillLayer.contentsGravity = kCAGravityResizeAspectFill;
            placeholderStillLayer.masksToBounds = YES;
            placeholderStillLayer.backgroundColor = NSColor.blackColor.CGColor;
        }
        placeholderStillLayer.contentsFormat = exitPlayerStillIsHDR ? kCAContentsFormatRGBA16Float : kCAContentsFormatRGBA8Uint;
        if (@available(macOS 26.0, *)) {
            placeholderStillLayer.preferredDynamicRange = exitPlayerStillIsHDR ? CADynamicRangeHigh : CADynamicRangeStandard;
        }
        placeholderStillLayer.frame = [placeholderLayer convertRect:videoFrame fromLayer:view.layer];
        placeholderStillLayer.contents = placeholderStillBlanked ? nil : exitPlayerStill;
        if (placeholderStillLayer.superlayer != placeholderLayer) {
            [placeholderLayer addSublayer:placeholderStillLayer];
        }
        [CATransaction commit];
    }

    void installBrowserPlaceholder(uint64_t tabSlotId, WebTab* tab, NSWindow* win) {
        if (!win || !win.contentView || !win.contentView.layer) return;
        if (placeholderLayer && placeholderTabSlotId == tabSlotId && !placeholderRemovalTimer) return;
        enterPlayerStill = nil;
        enterPlayerStillIsHDR = false;
        exitPlayerStill = nil;
        exitPlayerStillIsHDR = false;
        hasSavedSourceLocalRect = false;
        (void)sourceScreenRectForTab(tabSlotId, win);
        [placeholderRemovalTimer invalidate];
        placeholderRemovalTimer = nil;
        if (placeholderLayer) {
            [placeholderLayer removeFromSuperlayer];
            placeholderLayer = nil;
            placeholderStillLayer = nil;
        }
        const NSRect webLocal = webContentAppKitRectInWindow(win);
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        CALayer* ph = [CALayer layer];
        ph.actions = @{ @"position": [NSNull null], @"bounds": [NSNull null],
                        @"opacity": [NSNull null], @"contents": [NSNull null], @"hidden": [NSNull null] };
        ph.frame = [win.contentView convertRectToLayer:contentViewRect(win.contentView, webLocal)];
        ph.contentsGravity = kCAGravityResizeAspectFill;
        ph.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.08 blue:0.08 alpha:1.0].CGColor;
        ph.zPosition = kSXBrowserPlaceholderZ;
        const CFTimeInterval now = CACurrentMediaTime();
        auto sit = preEnterSurfaceByTab.find(tabSlotId);
        const bool haveFreshSurface = (sit != preEnterSurfaceByTab.end() && sit->second.ioSurface != nil &&
                                       (now - sit->second.at) < 3.0);
        if (haveFreshSurface) {
            ph.contents = sit->second.ioSurface;
            const NSRect playerRect = hasSavedSourceLocalRect
                ? NSOffsetRect(savedSourceLocalRect, -NSMinX(webLocal), -NSMinY(webLocal))
                : NSMakeRect(0, 0, NSWidth(webLocal), NSHeight(webLocal));
            enterPlayerStill = CFBridgingRelease(
                SXCropIOSurfaceToCGImage((__bridge IOSurfaceRef)sit->second.ioSurface, webLocal.size, playerRect));
        } else if (tab && !tab->hasNativeChildView()) {
            std::vector<uint8_t> bgra;
            int fw = 0, fh = 0;
            if (tab->copyCurrentFrameBGRA(bgra, fw, fh)) {
                const NSRect playerRect = hasSavedSourceLocalRect
                    ? NSOffsetRect(savedSourceLocalRect, -NSMinX(webLocal), -NSMinY(webLocal))
                    : NSMakeRect(0, 0, NSWidth(webLocal), NSHeight(webLocal));
                enterPlayerStill = CFBridgingRelease(SXCropBGRAToCGImage(bgra.data(), fw, fh, webLocal.size, playerRect));
                CGImageRef pageImg = SXMakeFullCGImageFromBGRA(bgra.data(), fw, fh);
                if (pageImg) {
                    ph.contents = (__bridge id)pageImg;
                    CGImageRelease(pageImg);
                }
            }
        }
        auto vit = latestVideoStillByTab.find(tabSlotId);
        if (vit != latestVideoStillByTab.end() && vit->second.image != nil && (now - vit->second.at) < 2.5) {
            if (!enterPlayerStill || vit->second.isHDR || !enterPlayerStillIsHDR) {
                enterPlayerStill = vit->second.image;
                enterPlayerStillIsHDR = vit->second.isHDR;
            }
            exitPlayerStill = vit->second.image;
            exitPlayerStillIsHDR = vit->second.isHDR;
        }
        [win.contentView.layer addSublayer:ph];
        placeholderLayer = ph;
        placeholderTabSlotId = tabSlotId;
        placeholderTab = tab;
        placeholderStillLayer = nil;
        placeholderStillBlanked = false;
        applyPlaceholderVideoStill();
        if (!haveFreshSurface && tab && tab->hasNativeChildView()) {
            auto aliveFlag = alive;
            const NSSize hostSize = webLocal.size;
            const NSRect playerRect = hasSavedSourceLocalRect
                ? NSOffsetRect(savedSourceLocalRect, -NSMinX(webLocal), -NSMinY(webLocal))
                : NSMakeRect(0, 0, NSWidth(webLocal), NSHeight(webLocal));
            tab->captureLiveFrameFast([this, aliveFlag, tabSlotId, hostSize, playerRect](
                std::shared_ptr<lg::NativeImageSurface> surf, int, int) {
                if (!aliveFlag->load(std::memory_order_acquire) || !surf || !surf->nativeHandle()) return;
                surf->waitReady();
                id ioSurf = (__bridge id)surf->nativeHandle();
                preEnterSurfaceByTab[tabSlotId] = { ioSurf, CACurrentMediaTime() };
                if (placeholderLayer && placeholderTabSlotId == tabSlotId && placeholderLayer.contents == nil) {
                    [CATransaction begin];
                    [CATransaction setDisableActions:YES];
                    placeholderLayer.contents = ioSurf;
                    [CATransaction commit];
                }
                if (!enterPlayerStill) {
                    CGImageRef cropped = SXCropIOSurfaceToCGImage((__bridge IOSurfaceRef)ioSurf, hostSize, playerRect);
                    if (cropped) {
                        receiveCapturedVideoStill(tabSlotId, cropped, false);
                        CGImageRelease(cropped);
                    }
                }
            });
        }
        [CATransaction commit];
        [CATransaction flush];
    }

    void showTabOverlayIfEligible(NSWindow* win) {
        if (!isHTMLFullscreenActive || !fullscreenTabSelected || !fsController || !win.contentView) return;
        const NSRect webLocal = webContentAppKitRectInWindow(win);
        if (!tabOverlay) {
            tabOverlay = [[SXHTMLVideoFullscreenTabOverlayView alloc] initWithFrame:contentViewRect(win.contentView, webLocal)];
            tabOverlay.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            auto aliveFlag = alive;
            tabOverlay.onExitRequested = ^{
                if (!aliveFlag->load(std::memory_order_acquire)) return;
                if (cb.onRequestExitFullscreen) cb.onRequestExitFullscreen();
            };
        }
        tabOverlay.frame = contentViewRect(win.contentView, webLocal);
        if (tabOverlay.superview != win.contentView) {
            hideTabOverlay();
            [win.contentView addSubview:tabOverlay positioned:NSWindowAbove relativeTo:nil];
            // AppKit subview order alone cannot cover the frozen page's elevated CALayer.
            tabOverlay.layer.zPosition = kSXBrowserPlaceholderZ + 1.0;
            auto aliveFlag = alive;
            tabOverlayOcclusionObserver = [NSNotificationCenter.defaultCenter
                addObserverForName:NSWindowDidChangeOcclusionStateNotification object:win queue:nil
                usingBlock:^(NSNotification*) {
                    if (aliveFlag->load(std::memory_order_acquire)) syncTabOverlayBlurStream();
                }];
        }
        if (tabOverlay.isHidden && enterPlayerStill && placeholderTabSlotId == fsTabSlotId) {
            [tabOverlay updateVideoFrame:(__bridge CGImageRef)enterPlayerStill];
        }
        tabOverlay.hidden = NO;
        tabOverlay.alphaValue = 1.0;
        syncTabOverlayBlurStream();
    }

    void onBrowserWindowResized() {
        NSWindow* win = resolveBrowserWindow();
        if (!win || !win.contentView) return;
        const NSRect webLocal = webContentAppKitRectInWindow(win);
        if (tabOverlay && tabOverlay.superview == win.contentView) {
            tabOverlay.frame = contentViewRect(win.contentView, webLocal);
        }
        if (placeholderLayer) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            placeholderLayer.frame = [win.contentView convertRectToLayer:contentViewRect(win.contentView, webLocal)];
            if (placeholderStillLayer) applyPlaceholderVideoStill();
            [CATransaction commit];
        }
    }

    void hideTabOverlay() {
        if (tabOverlayOcclusionObserver) {
            [NSNotificationCenter.defaultCenter removeObserver:tabOverlayOcclusionObserver];
            tabOverlayOcclusionObserver = nil;
        }
        if (!tabOverlay) return;
        const BOOL wasVisible = !tabOverlay.isHidden;
        tabOverlay.hidden = YES;
        tabOverlay.alphaValue = 1.0;
        [tabOverlay clearVideoFrame];
        [tabOverlay removeFromSuperview];
        if (wasVisible) syncTabOverlayBlurStream();
    }

    void syncTabOverlayBlurStream() {
        if (!fsTab) return;
        NSWindow* win = browserWindow;
        const BOOL shouldStream = isHTMLFullscreenActive && fsController != nil &&
                                  tabOverlay != nil && !tabOverlay.isHidden &&
                                  win != nil && win.isVisible &&
                                  ((win.occlusionState & NSWindowOcclusionStateVisible) != 0);
        fsTab->executeJavaScriptInAllFrames(shouldStream
            ? "window.__sxFsBlurPreview && window.__sxFsBlurPreview(true);"
            : "window.__sxFsBlurPreview && window.__sxFsBlurPreview(false);");
    }

    void removeBrowserPlaceholder(bool animated) {
        hideTabOverlay();
        [placeholderRemovalTimer invalidate];
        placeholderRemovalTimer = nil;
        placeholderTab = nullptr;
        preEnterSurfaceByTab.erase(placeholderTabSlotId);
        latestVideoStillByTab.erase(placeholderTabSlotId);
        placeholderTabSlotId = 0;
        CALayer* ph = placeholderLayer;
        enterPlayerStill = nil;
        exitPlayerStill = nil;
        exitPlayerStillIsHDR = false;
        placeholderLayer = nil;
        placeholderStillLayer = nil;
        placeholderStillBlanked = false;
        if (!ph) return;
        if (animated) {
            [CATransaction begin];
            [CATransaction setAnimationDuration:0.14];
            [CATransaction setAnimationTimingFunction:[CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut]];
            [CATransaction setCompletionBlock:^{
                [ph removeFromSuperlayer];
            }];
            CABasicAnimation* fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
            SXPreferFullRefreshRate(fade);
            fade.fromValue = @(1.0f);
            fade.toValue = @(0.0f);
            fade.duration = 0.14;
            fade.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut];
            fade.fillMode = kCAFillModeForwards;
            fade.removedOnCompletion = NO;
            ph.opacity = 0.0f;
            [ph addAnimation:fade forKey:@"sxPlaceholderFade"];
            [CATransaction commit];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.22 * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                if (ph.superlayer) [ph removeFromSuperlayer];
            });
        } else {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            [ph removeAllAnimations];
            [ph removeFromSuperlayer];
            [CATransaction commit];
        }
    }

    void schedulePlaceholderRemoval(uint64_t tabSlotId, WebTab* returnedTab) {
        [placeholderRemovalTimer invalidate];
        placeholderRemovalTimer = nil;
        placeholderTabSlotId = tabSlotId;
        placeholderTab = returnedTab;
        NSWindow* win = resolveBrowserWindow();
        const NSRect webLocal = win ? webContentAppKitRectInWindow(win) : NSZeroRect;
        const CGFloat scale = win ? fmax(1.0, win.backingScaleFactor) : 2.0;
        const int targetWpx = (int)llround(webLocal.size.width * scale);
        const int targetHpx = (int)llround(webLocal.size.height * scale);
        const CFTimeInterval started = CACurrentMediaTime();
        __block BOOL matched = NO;
        const NSRect relVideo = hasSavedSourceLocalRect
            ? NSMakeRect(savedSourceLocalRect.origin.x - webLocal.origin.x,
                         savedSourceLocalRect.origin.y - webLocal.origin.y,
                         savedSourceLocalRect.size.width, savedSourceLocalRect.size.height)
            : NSZeroRect;

        auto aliveFlag = alive;
        placeholderRemovalTimer = [NSTimer timerWithTimeInterval:(1.0 / 60.0) repeats:YES block:^(NSTimer* t) {
            if (!aliveFlag->load(std::memory_order_acquire)) {
                [t invalidate];
                return;
            }
            if (isHTMLFullscreenActive || placeholderTabSlotId != tabSlotId) {
                [t invalidate];
                if (placeholderRemovalTimer == t) placeholderRemovalTimer = nil;
                return;
            }
            const CFTimeInterval now = CACurrentMediaTime();
            bool nonBlank = false;
            WebTab* tab = placeholderTab;
            if (tab) {
                int sw = 0, sh = 0;
                tab->getDisplayedFrameSize(sw, sh);
                if (!matched && abs(sw - targetWpx) <= 4 && abs(sh - targetHpx) <= 4) {
                    matched = YES;
                }
                // Native frame size reflects the requested viewport. Only the
                // renderer can confirm that the windowed layout has painted.
                if (!tab->hasNativeChildView() && matched && (now - started) >= 0.12) {
                    std::vector<uint8_t> bgra;
                    int bw = 0, bh = 0;
                    if (tab->copyCurrentFrameBGRA(bgra, bw, bh) &&
                        !SXFrameLooksUnpainted(bgra.data(), bw, bh, relVideo, webLocal.size)) {
                        nonBlank = true;
                    }
                }
            }
            const bool fsWinGone = (fsController == nil || !fsController.window.isVisible);
            const bool signalled = hasPaintedSignal && ((now - paintedSignalAt) >= 0.017);
            const bool settled = fsWinGone && ((matched && signalled) || nonBlank);
            if (!settled && (now - started) < 2.2) return;
            SXFsLog([NSString stringWithFormat:@"exit placeholder fade painted=%d after %.0fms",
                                               signalled, (now - started) * 1000]);
            [t invalidate];
            if (placeholderRemovalTimer == t) placeholderRemovalTimer = nil;
            WebTab* tabToNotify = placeholderTab;
            removeBrowserPlaceholder(true);
            if (fsController) [fsController hideExitOverlay];
            if (tabToNotify) {
                tabToNotify->executeJavaScriptInAllFrames(
                    "window.__sxFsStillStop && window.__sxFsStillStop(); window.__sxFsStillPeriodic && window.__sxFsStillPeriodic(false);");
            }
        }];
        [[NSRunLoop mainRunLoop] addTimer:placeholderRemovalTimer forMode:NSRunLoopCommonModes];
    }

    void launchDedicatedFullscreen(uint64_t tabSlotId, WebTab* tab, NSWindow* win, NSScreen* screen) {
        if (!tab || !win || !screen) return;
        if (fsController) {
            SXHTMLVideoFullscreenWindowController* oldCtrl = fsController;
            fsController = nil;
            activeControllerSlotId = 0;
            [oldCtrl clearCallbacks];
            [oldCtrl cancelImmediately];
        }
        installBrowserPlaceholder(tabSlotId, tab, win);
        SXHTMLVideoFullscreenWindowController* ctrl = [[SXHTMLVideoFullscreenWindowController alloc] initWithScreen:screen];
        if (cb.tabTitle) {
            std::string title = cb.tabTitle(tabSlotId);
            if (!title.empty()) {
                NSString* nsTitle = [NSString stringWithUTF8String:title.c_str()];
                if (nsTitle.length > 0) ctrl.window.title = nsTitle;
            }
        } else if (win.title.length > 0) {
            ctrl.window.title = win.title;
        }
        ctrl.fillsSourceRect = hasSavedSourceLocalRect && (sourceFillTabs.count(tabSlotId) > 0);
        auto ait = videoAspectByTab.find(tabSlotId);
        if (ait != videoAspectByTab.end() && (CACurrentMediaTime() - ait->second.updatedAt) < 15.0) {
            ctrl.videoAspectRatio = ait->second.aspect;
        }
        ctrl.pageZoomFactor = cb.pageZoomFactor ? cb.pageZoomFactor() : 1.f;
        ctrl.browserWindow = win;
        fsController = ctrl;
        activeControllerSlotId = tabSlotId;

        auto aliveFlag = alive;
        ctrl.onExitStillAnchored = ^{
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            placeholderStillBlanked = true;
            applyPlaceholderVideoStill();
        };
        ctrl.onExitStillLanded = ^{
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            placeholderStillBlanked = false;
            applyPlaceholderVideoStill();
        };
        ctrl.onExitHDRStillCaptured = ^(CGImageRef image, BOOL isHDR) {
            if (!aliveFlag->load(std::memory_order_acquire) || !image) return;
            receiveCapturedVideoStill(tabSlotId, image, isHDR ? true : false);
        };
        ctrl.onRequestFallbackExitStill = ^{
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            if (fsTab) {
                fsTab->executeJavaScriptInAllFrames("window.__sxFsFrameGrab && window.__sxFsFrameGrab(2500);");
            }
        };
        ctrl.copyWindowedPlayerStill = ^id {
            if (!aliveFlag->load(std::memory_order_acquire) || placeholderTabSlotId != tabSlotId ||
                !hasSavedSourceLocalRect || (tab && tab->hasNativeChildView()) ||
                CACurrentMediaTime() - windowedPlayerResizeAt < 0.034) return nil;
            NSWindow* browser = resolveBrowserWindow();
            if (!browser) return nil;
            const NSRect webLocal = webContentAppKitRectInWindow(browser);
            const CGFloat scale = fmax(1.0, browser.backingScaleFactor);
            int width = 0, height = 0;
            tab->getDisplayedFrameSize(width, height);
            if (abs(width - int(lround(NSWidth(webLocal) * scale))) > 4 ||
                abs(height - int(lround(NSHeight(webLocal) * scale))) > 4) return nil;
            std::vector<uint8_t> bgra;
            if (!tab->copyCurrentFrameBGRA(bgra, width, height)) return nil;
            if (abs(width - int(lround(NSWidth(webLocal) * scale))) > 4 ||
                abs(height - int(lround(NSHeight(webLocal) * scale))) > 4) return nil;
            const NSRect player = NSOffsetRect(savedSourceLocalRect, -NSMinX(webLocal), -NSMinY(webLocal));
            SXFsLog(@"captured freshly laid out windowed player");
            return CFBridgingRelease(SXCropBGRAToCGImage(bgra.data(), width, height, webLocal.size, player));
        };
        ctrl.onWindowedPlayerStillCaptured = ^(id image, BOOL isHDR) {
            if (!aliveFlag->load(std::memory_order_acquire) || placeholderTabSlotId != tabSlotId) return;
            exitPlayerStill = image;
            exitPlayerStillIsHDR = isHDR;
            tab->executeJavaScriptInAllFrames("window.__sxRestorePlayerCorners?.();");
        };
        auto vit = latestVideoStillByTab.find(tabSlotId);
        if (vit != latestVideoStillByTab.end() && vit->second.image != nil &&
            (CACurrentMediaTime() - vit->second.at) < 2.5 &&
            (!enterPlayerStill || vit->second.isHDR || !enterPlayerStillIsHDR)) {
            enterPlayerStill = vit->second.image;
            enterPlayerStillIsHDR = vit->second.isHDR;
        }
        ctrl.enterPlayerStill = enterPlayerStill;
        ctrl.enterPlayerStillIsHDR = enterPlayerStillIsHDR;
        if (enterPlayerStill) {
            [ctrl receiveVideoStill:(__bridge CGImageRef)enterPlayerStill isHDR:enterPlayerStillIsHDR];
        }
        ctrl.onWillStartEnterZoom = ^{
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            if (fsTab) fsTab->executeJavaScriptInAllFrames("window.__sxFsStillStop && window.__sxFsStillStop();");
        };
        __weak SXHTMLVideoFullscreenWindowController* weakCtrl = ctrl;
        ctrl.onDidFinishEnter = ^{
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            if (fsTab) {
                fsTab->executeJavaScript("window.__sxFsStillPeriodic && window.__sxFsStillPeriodic(true);");
            }
            if (fsController == weakCtrl) {
                NSWindow* bw = resolveBrowserWindow();
                if (bw) showTabOverlayIfEligible(bw);
            }
        };
        ctrl.onUserInitiatedExit = ^{
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            hideTabOverlay();
            if (fsTab) {
                fsTab->executeJavaScriptInAllFrames("window.__sxFsFrameGrab && window.__sxFsFrameGrab(2500);");
                fsTab->exitHTMLFullscreen();
            }
            isHTMLFullscreenActive = false;
            fsTabSlotId = 0;
        };
        auto requestWindowedPaint = [this](WebTab* returnedTab, CGFloat width) {
            const float zoom = cb.pageZoomFactor ? fmax(.25f, cb.pageZoomFactor()) : 1.f;
            char js[128];
            snprintf(js, sizeof(js), "window.__sxFsNotifyPainted && window.__sxFsNotifyPainted(%d);",
                     (int)lround(width / zoom));
            returnedTab->executeJavaScript(js);
        };
        ctrl.onPrepareTabForWindowedReturn = ^(WebTab* returnedTab) {
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            hideTabOverlay();
            hasPaintedSignal = false;
            windowedPlayerResizeAt = CACurrentMediaTime();
            NSWindow* browser = resolveBrowserWindow();
            const NSRect webLocal = webContentAppKitRectInWindow(browser);
            if (returnedTab && browser && NSWidth(webLocal) > 10.0) {
                if (returnedTab->hasNativeChildView()) {
                    returnedTab->prepareExitNativeFullscreen(false);
                    const float topY = NSHeight(browser.contentView.bounds) - NSMaxY(webLocal);
                    const float inset = (float)returnedTab->nativeTopContentInset();
                    const float clipY = std::max(0.f, topY - inset);
                    const float frameY = topY - inset;
                    const float frameH = NSHeight(webLocal) + inset;
                    const float clipH = NSHeight(webLocal) + (topY - clipY);
                    reattachMacNativeTabContainerToWindow(
                        returnedTab->nativeChildViewHandle(),
                        static_cast<uintptr_t>(browser.windowNumber),
                        NSMinX(webLocal), clipY, NSWidth(webLocal), clipH,
                        NSMinX(webLocal), frameY, NSWidth(webLocal), frameH,
                        fullscreenTabSelected);
                }
                const int width = (int)lround(NSWidth(webLocal));
                returnedTab->resize(width, (int)lround(NSHeight(webLocal)), fmax(1.0, browser.backingScaleFactor));
                // The probe consumes the saved player rect. For native tabs
                // keep it for the probe after the view returns to the browser.
                if (!returnedTab->hasNativeChildView()) requestWindowedPaint(returnedTab, width);
            }
            if (cb.onRestoreWindowedWebSize) cb.onRestoreWindowedWebSize();
        };
        ctrl.onReturnTabToBrowser = ^(WebTab* returnedTab) {
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            hideTabOverlay();
            NSWindow* bw = resolveBrowserWindow();
            const NSRect webLocal = bw ? webContentAppKitRectInWindow(bw) : NSZeroRect;
            if (returnedTab && bw && NSWidth(webLocal) > 10.0 && returnedTab->hasNativeChildView()) {
                returnedTab->prepareExitNativeFullscreen(false);
                const float topY = NSHeight(bw.contentView.bounds) - NSMaxY(webLocal);
                const float inset = (float)returnedTab->nativeTopContentInset();
                const float clipY = std::max(0.f, topY - inset);
                const float frameY = topY - inset;
                const float frameH = NSHeight(webLocal) + inset;
                const float clipH = NSHeight(webLocal) + (topY - clipY);
                reattachMacNativeTabContainerToWindow(
                    returnedTab->nativeChildViewHandle(),
                    static_cast<uintptr_t>(bw.windowNumber),
                    NSMinX(webLocal), clipY, NSWidth(webLocal), clipH,
                    NSMinX(webLocal), frameY, NSWidth(webLocal), frameH,
                    fullscreenTabSelected);
                returnedTab->resize((int)lround(NSWidth(webLocal)), (int)lround(NSHeight(webLocal)),
                                    fmax(1.0, bw.backingScaleFactor));
            }
            if (cb.onRestoreWindowedWebSize) cb.onRestoreWindowedWebSize();
            if (!fullscreenTabSelected) {
                removeBrowserPlaceholder(false);
                return;
            }
            hasPaintedSignal = false;
            if (returnedTab && NSWidth(webLocal) > 10.0) requestWindowedPaint(returnedTab, NSWidth(webLocal));
            schedulePlaceholderRemoval(tabSlotId, returnedTab);
        };
        ctrl.onDidFinishExit = ^{
            if (!aliveFlag->load(std::memory_order_acquire)) return;
            hideTabOverlay();
            if (fsController != weakCtrl) return;
            fsController = nil;
            activeControllerSlotId = 0;
            fsTab = nullptr;
            hasSavedSourceLocalRect = false;
            savedSourceLocalRect = NSZeroRect;
            if (!placeholderRemovalTimer && placeholderLayer) {
                removeBrowserPlaceholder(false);
            }
            NSWindow* bw = resolveBrowserWindow();
            if (bw) [bw makeKeyAndOrderFront:nil];
            if (cb.onDidFinishExit) cb.onDidFinishExit();
        };

        [ctrl beginEnterWithTab:tab
                         screen:screen
            browserWindowNumber:win.windowNumber
       sourceScreenRectProvider:^NSRect {
            if (!aliveFlag->load(std::memory_order_acquire)) return NSZeroRect;
            NSWindow* bw = resolveBrowserWindow();
            return bw ? sourceScreenRectForTab(tabSlotId, bw) : NSZeroRect;
        }];
    }

    void receiveCapturedVideoStill(uint64_t tabSlotId, CGImageRef image, bool isHDR) {
        if (!image) return;
        const CFTimeInterval now = CACurrentMediaTime();
        auto it = latestVideoStillByTab.find(tabSlotId);
        if (it != latestVideoStillByTab.end() && it->second.isHDR && !isHDR && (now - it->second.at) < 2.0) {
            return;
        }
        latestVideoStillByTab[tabSlotId] = { (__bridge id)image, isHDR, now };
        if (placeholderTabSlotId == tabSlotId || fsTabSlotId == tabSlotId || activeControllerSlotId == tabSlotId) {
            if (!enterPlayerStill || isHDR || !enterPlayerStillIsHDR) {
                enterPlayerStill = (__bridge id)image;
                enterPlayerStillIsHDR = isHDR;
            }
            exitPlayerStill = (__bridge id)image;
            exitPlayerStillIsHDR = isHDR;
            if (fsController) [fsController receiveVideoStill:image isHDR:(isHDR ? YES : NO)];
            if (tabOverlay && !tabOverlay.isHidden) [tabOverlay updateVideoFrame:image];
            applyPlaceholderVideoStill();
        }
    }

    void restoreEnterFocus() {
        NSTimer* timer = enterFocusTimer;
        enterFocusTimer = nil;
        [timer fire];
    }

    void focusForFullscreenRequest(WebTab* tab, NSWindow* win) {
        if (!tab->hasNativeChildView() || !win.isKeyWindow) return;
        restoreEnterFocus();
        // Chromium checks native focus when granting fullscreen, even with DOM focus emulation.
        __weak NSResponder* previous = win.firstResponder;
        focusMacNativeTabForFullscreen(*tab);
        __weak NSResponder* temporary = win.firstResponder;
        if (temporary == previous) return;
        __weak NSWindow* browser = win;
        // A rejected request has no OnFullscreenModeChange callback.
        enterFocusTimer = [NSTimer timerWithTimeInterval:1.0 repeats:NO block:^(NSTimer*) {
            NSWindow* window = browser;
            NSResponder* original = previous;
            if (temporary && window.firstResponder == temporary && original) {
                [window makeFirstResponder:original];
                SXFsLog([NSString stringWithFormat:@"restored browser focus=%d", window.firstResponder == original]);
            }
        }];
        [[NSRunLoop mainRunLoop] addTimer:enterFocusTimer forMode:NSRunLoopCommonModes];
    }

    void prepareFullscreenEnter(uint64_t tabSlotId, WebTab* tab) {
        auto release = [this, tabSlotId, tab](NSWindow* browser) {
            if (!isHTMLFullscreenActive && (!cb.isSelectedTab || cb.isSelectedTab(tabSlotId)))
                focusForFullscreenRequest(tab, browser);
            tab->executeJavaScriptInAllFrames("window.__sxProceedEnterFullscreen && window.__sxProceedEnterFullscreen();");
        };
        NSWindow* win = resolveBrowserWindow();
        if (isHTMLFullscreenActive || !win.isVisible || (win.styleMask & NSWindowStyleMaskFullScreen) ||
            (cb.isSelectedTab && !cb.isSelectedTab(tabSlotId))) {
            release(win);
            return;
        }
        auto aliveFlag = alive;
        const uint64_t token = ++enterGateToken;
        enterGateSlotId = tabSlotId;
        preEnterSurfaceByTab.erase(tabSlotId);
        __weak NSWindow* weakWin = win;

        hasSavedSourceLocalRect = false;
        const NSRect screenVideoRect = sourceScreenRectForTab(tabSlotId, win);
        const NSRect webLocal = webContentAppKitRectInWindow(win);
        const NSRect playerRect = hasSavedSourceLocalRect
            ? NSOffsetRect(savedSourceLocalRect, -NSMinX(webLocal), -NSMinY(webLocal))
            : NSMakeRect(0, 0, NSWidth(webLocal), NSHeight(webLocal));

        struct GateState {
            bool released = false;
            bool hdrDone = false;
            bool surfaceDone = false;
            id hdrImage = nil;
        };
        auto state = std::make_shared<GateState>();

        auto finishIfReady = [this, aliveFlag, token, tabSlotId, tab, weakWin, state, release](bool forceTimeout) {
            if (state->released) return;
            if (!forceTimeout && (!state->hdrDone || !state->surfaceDone)) return;
            state->released = true;
            if (!aliveFlag->load(std::memory_order_acquire) || token != enterGateToken) return;
            enterGateSlotId = 0;
            NSWindow* browser = weakWin;
            if (!isHTMLFullscreenActive && browser && browser.isVisible &&
                !(browser.styleMask & NSWindowStyleMaskFullScreen) &&
                (!cb.isSelectedTab || cb.isSelectedTab(tabSlotId))) {
                installBrowserPlaceholder(tabSlotId, tab, browser);
                if (state->hdrImage && placeholderTabSlotId == tabSlotId) {
                    receiveCapturedVideoStill(tabSlotId, (__bridge CGImageRef)state->hdrImage, true);
                }
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.0 * NSEC_PER_SEC)),
                               dispatch_get_main_queue(), ^{
                    if (!aliveFlag->load(std::memory_order_acquire) || token != enterGateToken) return;
                    if (!isHTMLFullscreenActive && !fsController && placeholderTabSlotId == tabSlotId) {
                        removeBrowserPlaceholder(false);
                    }
                });
            }
            release(browser);
        };

        // 1:1 Swift SafariWindowController: capture fresh Viz surface + optional HDR window crop BEFORE Blink enters :fullscreen.
        if (tab && tab->hasNativeChildView()) {
            const NSSize hostSize = webLocal.size;
            tab->captureLiveFrameFast([this, aliveFlag, token, tabSlotId, hostSize, playerRect, state, finishIfReady](
                std::shared_ptr<lg::NativeImageSurface> surf, int, int) {
                if (!aliveFlag->load(std::memory_order_acquire) || token != enterGateToken || state->released) return;
                if (surf && surf->nativeHandle()) {
                    surf->waitReady();
                    id ioSurf = (__bridge id)surf->nativeHandle();
                    preEnterSurfaceByTab[tabSlotId] = { ioSurf, CACurrentMediaTime() };
                    if (placeholderLayer && placeholderTabSlotId == tabSlotId) {
                        [CATransaction begin];
                        [CATransaction setDisableActions:YES];
                        placeholderLayer.contents = ioSurf;
                        [CATransaction commit];
                    }
                    auto vit = latestVideoStillByTab.find(tabSlotId);
                    const bool haveHdr = (state->hdrImage != nil) ||
                        (vit != latestVideoStillByTab.end() && vit->second.isHDR && (CACurrentMediaTime() - vit->second.at) < 2.0);
                    if (!haveHdr) {
                        CGImageRef cropped = SXCropIOSurfaceToCGImage((__bridge IOSurfaceRef)ioSurf, hostSize, playerRect);
                        if (cropped) {
                            receiveCapturedVideoStill(tabSlotId, cropped, false);
                            CGImageRelease(cropped);
                        }
                    }
                }
                state->surfaceDone = true;
                finishIfReady(false);
            });
        } else {
            state->surfaceDone = true;
        }

        if (sourceFillTabs.count(tabSlotId) && hasSavedSourceLocalRect && CGPreflightScreenCaptureAccess()) {
            SXCaptureHDRWindowFrame(win.windowNumber, win.frame, screenVideoRect, win.backingScaleFactor, 0.10,
                                    ^(CGImageRef _Nullable hdrPlayer) {
                if (hdrPlayer) state->hdrImage = (__bridge id)hdrPlayer;
                state->hdrDone = true;
                finishIfReady(false);
            });
        } else {
            state->hdrDone = true;
        }

        finishIfReady(false);
        if (!state->released) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.16 * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                finishIfReady(true);
            });
        }
    }

    void handleNativeVideoEvent(uint64_t tabSlotId, WebTab* tab, const NativeVideoEvent& ev) {
        if (!tab) return;
        if (ev.id == "menu") {
            double rate = 1.0;
            bool showStats = false;
            Json obj;
            if (Json::parse(ev.srcUrl, obj) && obj.isObject()) {
                rate = obj.get("rate").asDouble(1.0);
                showStats = obj.get("showStats").asBool(false);
            }
            showVideoPlayerMenu(tab, rate, showStats, ev.x, ev.y);
            return;
        }
        if (ev.id == "fullscreen-painted") {
            if (ev.srcUrl == "fs") {
                if (fsController) [fsController notePagePaintedAtFullscreenSize];
            } else if (tabSlotId == placeholderTabSlotId && tab == placeholderTab) {
                hasPaintedSignal = true;
                paintedSignalAt = CACurrentMediaTime();
            }
            return;
        }
        if (ev.id == "fullscreen-will-exit") {
            if (fsController) {
                auto aliveFlag = alive;
                const uint64_t expectedSlot = tabSlotId;
                [fsController beginDeferredPageExit:^{
                    if (!aliveFlag->load(std::memory_order_acquire)) return;
                    if (fsTab && (fsTabSlotId == expectedSlot || activeControllerSlotId == expectedSlot)) {
                        fsTab->executeJavaScriptInAllFrames("window.__sxProceedExitFullscreen && window.__sxProceedExitFullscreen();");
                    }
                }];
            } else {
                tab->executeJavaScriptInAllFrames("window.__sxProceedExitFullscreen && window.__sxProceedExitFullscreen();");
            }
            return;
        }
        if (ev.id == "fullscreen-blur-frame") {
            if (isHTMLFullscreenActive && tabOverlay && !tabOverlay.isHidden && tabSlotId == fsTabSlotId) {
                CGImageRef img = SXDecodeDataURLToCGImage(ev.srcUrl);
                if (img) {
                    [tabOverlay updateVideoFrame:img];
                    CGImageRelease(img);
                }
            }
            return;
        }
        if (ev.id == "fullscreen-frame") {
            if (ev.srcUrl == "tainted") {
                if (fsController && (fsTabSlotId == tabSlotId || activeControllerSlotId == tabSlotId)) {
                    [fsController noteFallbackStillTainted];
                }
                if (tab->hasNativeChildView()) {
                    NSWindow* win = resolveBrowserWindow();
                    if (win) {
                        const NSRect webLocal = webContentAppKitRectInWindow(win);
                        if (!hasSavedSourceLocalRect) (void)sourceScreenRectForTab(tabSlotId, win);
                        const NSRect playerRect = hasSavedSourceLocalRect
                            ? NSOffsetRect(savedSourceLocalRect, -NSMinX(webLocal), -NSMinY(webLocal))
                            : NSMakeRect(0, 0, NSWidth(webLocal), NSHeight(webLocal));
                        const NSSize hostSize = webLocal.size;
                        auto aliveFlag = alive;
                        tab->captureLiveFrameFast([this, aliveFlag, tabSlotId, hostSize, playerRect](
                            std::shared_ptr<lg::NativeImageSurface> surf, int, int) {
                            if (!aliveFlag->load(std::memory_order_acquire) || !surf || !surf->nativeHandle()) return;
                            surf->waitReady();
                            id ioSurf = (__bridge id)surf->nativeHandle();
                            preEnterSurfaceByTab[tabSlotId] = { ioSurf, CACurrentMediaTime() };
                            CGImageRef cropped = SXCropIOSurfaceToCGImage((__bridge IOSurfaceRef)ioSurf, hostSize, playerRect);
                            if (cropped) {
                                receiveCapturedVideoStill(tabSlotId, cropped, false);
                                CGImageRelease(cropped);
                            }
                        });
                    }
                }
                return;
            }
            CGImageRef img = SXDecodeDataURLToCGImage(ev.srcUrl);
            if (img) {
                receiveCapturedVideoStill(tabSlotId, img, false);
                CGImageRelease(img);
            }
            return;
        }
        if (ev.id == "fullscreen-enter-failed") {
            if (enterGateSlotId == tabSlotId) {
                ++enterGateToken;
                enterGateSlotId = 0;
            }
            restoreEnterFocus();
            if (!isHTMLFullscreenActive && !fsController && placeholderTabSlotId == tabSlotId) {
                removeBrowserPlaceholder(false);
            }
            return;
        }
        if (ev.id == "fullscreen-aspect") {
            if (ev.w > 1.f && ev.h > 1.f) {
                const CGFloat aspect = (CGFloat)ev.w / (CGFloat)ev.h;
                videoAspectByTab[tabSlotId] = { aspect, CACurrentMediaTime() };
                if (fsController && (fsTabSlotId == tabSlotId || activeControllerSlotId == tabSlotId)) {
                    fsController.videoAspectRatio = aspect;
                }
            }
            return;
        }
        if (ev.id == "fullscreen-tainted") {
            if (tab->hasNativeChildView()) {
                NSWindow* win = resolveBrowserWindow();
                if (win) {
                    const NSRect webLocal = webContentAppKitRectInWindow(win);
                    if (!hasSavedSourceLocalRect) (void)sourceScreenRectForTab(tabSlotId, win);
                    const NSRect playerRect = hasSavedSourceLocalRect
                        ? NSOffsetRect(savedSourceLocalRect, -NSMinX(webLocal), -NSMinY(webLocal))
                        : NSMakeRect(0, 0, NSWidth(webLocal), NSHeight(webLocal));
                    const NSSize hostSize = webLocal.size;
                    auto aliveFlag = alive;
                    tab->captureLiveFrameFast([this, aliveFlag, tabSlotId, hostSize, playerRect](
                        std::shared_ptr<lg::NativeImageSurface> surf, int, int) {
                        if (!aliveFlag->load(std::memory_order_acquire) || !surf || !surf->nativeHandle()) return;
                        surf->waitReady();
                        id ioSurf = (__bridge id)surf->nativeHandle();
                        preEnterSurfaceByTab[tabSlotId] = { ioSurf, CACurrentMediaTime() };
                        CGImageRef cropped = SXCropIOSurfaceToCGImage((__bridge IOSurfaceRef)ioSurf, hostSize, playerRect);
                        if (cropped) {
                            receiveCapturedVideoStill(tabSlotId, cropped, false);
                            CGImageRelease(cropped);
                        }
                    });
                }
            }
            return;
        }
        if (ev.id == "fullscreen-source") {
            if (ev.srcUrl == "document") {
                lastVideoRectByTab.erase(tabSlotId);
                sourceFillTabs.erase(tabSlotId);
                videoAspectByTab.erase(tabSlotId);
                if (!isHTMLFullscreenActive) {
                    hasSavedSourceLocalRect = false;
                    savedSourceLocalRect = NSZeroRect;
                }
                return;
            }
            if (ev.w <= 40.0f || ev.h <= 40.0f) return;
            if (!isHTMLFullscreenActive) hasSavedSourceLocalRect = false;
            lastVideoRectByTab[tabSlotId] = { NSMakeRect(ev.x, ev.y, ev.w, ev.h), CACurrentMediaTime() };
            if (ev.srcUrl == "video") sourceFillTabs.insert(tabSlotId);
            else sourceFillTabs.erase(tabSlotId);

            return;
        }
        if (ev.id == "fullscreen-gate") {
            prepareFullscreenEnter(tabSlotId, tab);
            return;
        }
        // Generic video rect update when not fullscreen.
        if (isHTMLFullscreenActive && fsTabSlotId == tabSlotId) return;
        if (ev.visible && ev.w > 40.0f && ev.h > 40.0f) {
            lastVideoRectByTab[tabSlotId] = { NSMakeRect(ev.x, ev.y, ev.w, ev.h), CACurrentMediaTime() };
        }
    }

    void handleFullscreenModeChange(uint64_t tabSlotId, WebTab* tab, bool fullscreen) {
        if (fullscreen) {
            restoreEnterFocus();
            if (isHTMLFullscreenActive && fsTabSlotId == tabSlotId) return;
            if (cb.onWillEnterFullscreen) cb.onWillEnterFullscreen();
            isHTMLFullscreenActive = true;
            fullscreenTabSelected = true;
            fsTabSlotId = tabSlotId;
            fsTab = tab;
            animToken += 1;
            const uint64_t token = animToken;

            NSWindow* win = resolveBrowserWindow();
            NSScreen* screen = (win && win.screen) ? win.screen : NSScreen.mainScreen;

            // Native macOS Safari video fullscreen: when browser window is NOT already native fullscreen,
            // lift video into dedicated Full Screen Space window and keep browser window intact on Desktop 1.
            if (win && win.isVisible && (win.styleMask & NSWindowStyleMaskFullScreen) == 0 && tab && screen) {
                installBrowserPlaceholder(tabSlotId, tab, win);
                launchPending = true;
                const CFTimeInterval waitStart = CACurrentMediaTime();

                __weak NSWindow* weakWin = win;
                auto aliveFlag = alive;
                auto attemptPtr = std::make_shared<std::function<void()>>();
                *attemptPtr = [this, aliveFlag, tabSlotId, weakWin, screen, token, waitStart, attemptPtr]() {
                    if (!aliveFlag->load(std::memory_order_acquire)) {
                        *attemptPtr = nullptr;
                        return;
                    }
                    NSWindow* bw = weakWin;
                    WebTab* liveTab = (fsTabSlotId == tabSlotId) ? fsTab : nullptr;
                    if (!bw || !liveTab || !launchPending || animToken != token || !isHTMLFullscreenActive) {
                        *attemptPtr = nullptr;
                        return;
                    }
                    const CFTimeInterval now = CACurrentMediaTime();
                    const bool haveStill = enterPlayerStill != nil;
                    auto rit = lastVideoRectByTab.find(tabSlotId);
                    const bool haveRect = (rit != lastVideoRectByTab.end() && (now - rit->second.updatedAt) < 1.0);
                    if (!((haveStill && haveRect) || (now - waitStart) >= 0.12)) {
                        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.005 * NSEC_PER_SEC)),
                                       dispatch_get_main_queue(), ^{
                            if (aliveFlag->load(std::memory_order_acquire) && *attemptPtr) (*attemptPtr)();
                        });
                        return;
                    }
                    launchPending = false;
                    if (!hasSavedSourceLocalRect) (void)sourceScreenRectForTab(tabSlotId, bw);
                    launchDedicatedFullscreen(tabSlotId, liveTab, bw, screen);
                    *attemptPtr = nullptr;
                };
                (*attemptPtr)();
                return;
            }

            // Browser window is ALREADY in macOS native Full Screen: use clean in-window fullscreen
            // (hiding toolbar/chrome so video covers 100% of the screen, restoring chrome on exit).
            removeBrowserPlaceholder(false);
            inWindowFullscreenActive = true;
            if (cb.onInWindowFullscreenChanged) cb.onInWindowFullscreenChanged(true);
            return;
        }

        // Exiting fullscreen:
        if (!isHTMLFullscreenActive) return;
        if (fsTabSlotId != 0 && tabSlotId != 0 && fsTabSlotId != tabSlotId) return;
        isHTMLFullscreenActive = false;
        launchPending = false;
        fsTabSlotId = 0;

        if (fsController) {
            [fsController beginExit];
        } else if (inWindowFullscreenActive) {
            inWindowFullscreenActive = false;
            if (tab) tab->prepareExitNativeFullscreen();
            if (cb.onInWindowFullscreenChanged) cb.onInWindowFullscreenChanged(false);
            if (cb.onRestoreWindowedWebSize) cb.onRestoreWindowedWebSize();
            if (cb.onDidFinishExit) cb.onDidFinishExit();
        } else {
            if (tab) tab->prepareExitNativeFullscreen();
            removeBrowserPlaceholder(false);
            if (cb.onRestoreWindowedWebSize) cb.onRestoreWindowedWebSize();
            if (cb.onDidFinishExit) cb.onDidFinishExit();
        }
    }

    void requestUserExit(WebTab* tab) {
        if (enterGateSlotId != 0) {
            ++enterGateToken;
            enterGateSlotId = 0;
            restoreEnterFocus();
            removeBrowserPlaceholder(false);
            if (tab) {
                tab->executeJavaScriptInAllFrames(
                    "window.__sxCancelEnterFullscreen && window.__sxCancelEnterFullscreen();");
            }
        }
        if (launchPending) {
            launchPending = false;
            animToken += 1;
            removeBrowserPlaceholder(false);
        }
        if (fsController) {
            [fsController userRequestedExit];
            return;
        }
        if (isHTMLFullscreenActive) {
            if (tab) {
                tab->exitHTMLFullscreen();
                tab->prepareExitNativeFullscreen();
            }
            handleFullscreenModeChange(fsTabSlotId, tab, false);
        }
    }

    void cancelImmediately() {
        restoreEnterFocus();
        animToken += 1;
        ++enterGateToken;
        enterGateSlotId = 0;
        launchPending = false;
        isHTMLFullscreenActive = false;
        fsTabSlotId = 0;
        activeControllerSlotId = 0;
        if (tabOverlay) tabOverlay.onExitRequested = nil;
        if (fsController) {
            SXHTMLVideoFullscreenWindowController* ctrl = fsController;
            fsController = nil;
            [ctrl cancelImmediately];
        }
        if (inWindowFullscreenActive) {
            inWindowFullscreenActive = false;
            if (cb.onInWindowFullscreenChanged) cb.onInWindowFullscreenChanged(false);
        }
        removeBrowserPlaceholder(false);
        tabOverlay = nil;
        fsTab = nullptr;
    }

    void showVideoPlayerMenu(WebTab* tab, double rate, bool showStats, float webX, float webY) {
        if (!tab) return;
        const float zoom = cb.pageZoomFactor ? std::max(0.25f, cb.pageZoomFactor()) : 1.0f;
        const float scaledX = webX * zoom;
        const float scaledY = webY * zoom;
        // If this tab is currently inside the dedicated fullscreen window, anchor the NSMenu there!
        if (fsController && fsController.window.isVisible && fsController.liveWebView) {
            NSView* v = fsController.liveWebView;
            NSPoint pt = NSMakePoint(scaledX, v.bounds.size.height - scaledY);
            SXShowNativeVideoMenu(v, pt, tab, rate, showStats);
            return;
        }
        NSWindow* win = resolveBrowserWindow();
        if (win && win.contentView) {
            NSRect webLocal = webContentAppKitRectInWindow(win);
            const CGFloat ptY = win.contentView.isFlipped
                ? (win.contentView.bounds.size.height - NSMaxY(webLocal) + scaledY)
                : (NSMaxY(webLocal) - scaledY);
            NSPoint pt = NSMakePoint(webLocal.origin.x + scaledX, ptY);
            SXShowNativeVideoMenu(win.contentView, pt, tab, rate, showStats);
            return;
        }
        if (cb.onShowVideoMenuFallback) cb.onShowVideoMenuFallback(rate, showStats, scaledX, scaledY);
    }

    bool showNativeContextMenu(const std::vector<FullscreenMenuItem>& items, float webX, float webY,
                               std::function<void(int)> onAction) {
        if (!(fsController && fsController.window.isVisible && fsController.liveWebView)) return false;
        NSView* v = fsController.liveWebView;
        NSMenu* menu = [[NSMenu alloc] initWithTitle:@""];
        menu.autoenablesItems = NO;
        menu.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
        NSMutableArray<SXContextMenuTarget*>* targets = [NSMutableArray array];
        __block bool picked = false;
        auto cbCopy = std::move(onAction);
        SXPopulateContextMenu(menu, items, targets, ^(int actionId) {
            picked = true;
            if (cbCopy) cbCopy(actionId);
        });
        NSPoint pt = NSMakePoint(webX, v.bounds.size.height - webY);
        [menu popUpMenuPositioningItem:nil atLocation:pt inView:v];
        (void)targets;
        if (!picked && cbCopy) cbCopy(0);
        return true;
    }
};

void installBrowserFullscreenToolbarHandling() {
    // The Metal view draws the controls. Hide the empty AppKit toolbar
    // before it moves to a separate window above the fullscreen content.
    NSNotificationCenter* center = NSNotificationCenter.defaultCenter;
    NSHashTable<NSToolbar*>* hidden = [NSHashTable weakObjectsHashTable];
    [center addObserverForName:NSWindowWillEnterFullScreenNotification object:nil queue:nil
                    usingBlock:^(NSNotification* notification) {
        NSWindow* window = notification.object;
        NSToolbar* toolbar = window.toolbar;
        if (![toolbar.identifier isEqualToString:@"UnifiedChromeToolbar"] || !toolbar.visible) return;
        [hidden addObject:toolbar];
        toolbar.visible = NO;
    }];
    [center addObserverForName:NSWindowDidExitFullScreenNotification object:nil queue:nil
                    usingBlock:^(NSNotification* notification) {
        NSWindow* window = notification.object;
        NSToolbar* toolbar = window.toolbar;
        if (!toolbar || ![hidden containsObject:toolbar]) return;
        [hidden removeObject:toolbar];
        toolbar.visible = YES;
    }];
}

FullscreenHost::FullscreenHost(FullscreenHostCallbacks callbacks)
    : impl_(std::make_unique<Impl>(std::move(callbacks))) {}

FullscreenHost::~FullscreenHost() = default;

void FullscreenHost::handleNativeVideoEvent(uint64_t tabSlotId, WebTab* tab, const NativeVideoEvent& ev) {
    impl_->handleNativeVideoEvent(tabSlotId, tab, ev);
}

void FullscreenHost::handleFullscreenModeChange(uint64_t tabSlotId, WebTab* tab, bool fullscreen) {
    impl_->handleFullscreenModeChange(tabSlotId, tab, fullscreen);
}

void FullscreenHost::requestUserExit(WebTab* tab) {
    impl_->requestUserExit(tab);
}

void FullscreenHost::onActiveTabChanged(uint64_t activeSlotId) {
    impl_->restoreEnterFocus();
    if (!impl_->isHTMLFullscreenActive) return;
    if (impl_->fsController) {
        // Dedicated Space fullscreen: keep playing in its own Space, just show/hide the frosted placeholder
        // depending on whether the fullscreen tab is the selected tab in the browser window!
        impl_->fullscreenTabSelected = activeSlotId == impl_->fsTabSlotId;
        impl_->placeholderLayer.hidden = !impl_->fullscreenTabSelected;
        if (impl_->fullscreenTabSelected) {
            NSWindow* win = impl_->resolveBrowserWindow();
            if (win) impl_->showTabOverlayIfEligible(win);
        } else {
            impl_->hideTabOverlay();
        }
        return;
    }
    if (impl_->fsTabSlotId != 0 && impl_->fsTabSlotId != activeSlotId) {
        impl_->requestUserExit(impl_->fsTab);
    }
}

void FullscreenHost::onTabClosing(uint64_t closingSlotId) {
    if (impl_->enterGateSlotId == closingSlotId) {
        ++impl_->enterGateToken;
        impl_->enterGateSlotId = 0;
    }
    impl_->lastVideoRectByTab.erase(closingSlotId);
    impl_->sourceFillTabs.erase(closingSlotId);
    impl_->videoAspectByTab.erase(closingSlotId);
    impl_->latestVideoStillByTab.erase(closingSlotId);
    impl_->preEnterSurfaceByTab.erase(closingSlotId);
    if (impl_->placeholderTabSlotId == closingSlotId) {
        impl_->placeholderTab = nullptr;
        impl_->placeholderTabSlotId = 0;
        impl_->removeBrowserPlaceholder(false);
    }
    if ((impl_->isHTMLFullscreenActive && impl_->fsTabSlotId == closingSlotId) ||
        impl_->activeControllerSlotId == closingSlotId) {
        impl_->animToken += 1;
        impl_->launchPending = false;
        impl_->fsTab = nullptr;
        impl_->cancelImmediately();
    }
}

void FullscreenHost::onBrowserWindowResized() {
    if (impl_) impl_->onBrowserWindowResized();
}

void FullscreenHost::cancelImmediately() {
    if (impl_) impl_->cancelImmediately();
}

bool FullscreenHost::isFullscreenActive() const {
    return impl_ && impl_->isHTMLFullscreenActive;
}

bool FullscreenHost::hasActiveSession() const {
    return impl_ && (impl_->isHTMLFullscreenActive || impl_->launchPending ||
                     impl_->enterGateSlotId != 0 ||
                     impl_->fsController != nil || impl_->inWindowFullscreenActive);
}

bool FullscreenHost::isDedicatedSpaceFullscreen() const {
    return impl_ && impl_->isHTMLFullscreenActive && impl_->fsController != nil;
}

uint64_t FullscreenHost::fullscreenTabSlotId() const {
    return impl_ ? impl_->fsTabSlotId : 0;
}

void FullscreenHost::showVideoPlayerMenu(WebTab* tab, double rate, bool showStats, float webX, float webY) {
    impl_->showVideoPlayerMenu(tab, rate, showStats, webX, webY);
}

bool FullscreenHost::showNativeContextMenu(const std::vector<FullscreenMenuItem>& items, float webX, float webY,
                                           std::function<void(int)> onAction) {
    return impl_ && impl_->showNativeContextMenu(items, webX, webY, std::move(onAction));
}

} // namespace safarium
