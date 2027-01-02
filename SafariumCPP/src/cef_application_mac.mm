#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <Security/Security.h>
#import <UserNotifications/UserNotifications.h>
#import <CommonCrypto/CommonDigest.h>
#import <objc/runtime.h>
#include <algorithm>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <cmath>
#include <cstdlib>
#include <dlfcn.h>
#import <objc/message.h>
#include <mutex>
#include <string>
#include <vector>
#include "cef_surface_mac.hpp"
#include "thumbnail_filter.hpp"
#include "web_engine.hpp"
#include "renderer.hpp"
#include "include/cef_application_mac.h"
#include "include/cef_input_event_utils.h"

static void sxApplyNativeTopInsetRecursive(NSView* root, CGFloat inset) {
    if (!root) return;
    SEL sel = @selector(setSafariumTopContentInset:);
    if ([root respondsToSelector:sel]) {
        ((void (*)(id, SEL, CGFloat))objc_msgSend)(root, sel, inset);
    }
    for (NSView* sub in root.subviews) {
        sxApplyNativeTopInsetRecursive(sub, inset);
    }
}

#if defined(SAFARIUM_HEADLESS_TESTS)
// Let Chromium deliver real child-frame focus in an invisible test window
// without activating the test app or taking focus from the user's window.
@interface SXInlineTestWindow : NSWindow
@end
@implementation SXInlineTestWindow
- (BOOL)isKeyWindow { return YES; }
@end
#endif

@interface SXNativeTabContainerView : NSView
@property (nonatomic, retain) CALayer* navigationCover;
@property (nonatomic, assign) int cefWidthPt;
@property (nonatomic, assign) int cefHeightPt;
@property (nonatomic, assign) int topContentInsetPt;
@property (nonatomic, assign) int appliedTopContentInsetPt;
@property (nonatomic, assign) BOOL hostedInFullscreen;
@property (nonatomic, assign) BOOL fullscreenInsetSuppressed;
@property (nonatomic, assign) BOOL requestingFullscreenFocus;
@property (nonatomic, assign) BOOL wantsWebFocus;
- (void)focusWebResponder:(NSResponder*)responder;
- (void)focusCurrentWebResponderIfNeeded;
- (void)releaseWebFocus;
@property (nonatomic, assign) BOOL hiddenNotified;
@property (nonatomic, assign) BOOL hasCachedBg;
@property (nonatomic, assign) float cachedBgR;
@property (nonatomic, assign) float cachedBgG;
@property (nonatomic, assign) float cachedBgB;
@property (nonatomic, assign) NSUInteger cachedBgSubviewCount;
@end

@implementation SXNativeTabContainerView {
    // Chromium can replace the render widget on navigation.
    NSHashTable<NSResponder*>* _focusedWidget;
}
- (NSView*)currentRenderWidgetView {
    Class rwhvClass = NSClassFromString(@"RenderWidgetHostViewCocoa");
    if (!rwhvClass) return nil;
    NSMutableArray<NSView*>* stack = [NSMutableArray arrayWithArray:self.subviews];
    while (stack.count > 0) {
        NSView* v = stack.lastObject;
        [stack removeLastObject];
        if (v.isHidden) continue;
        if ([v isKindOfClass:rwhvClass]) return v;
        if (v.subviews.count > 0) [stack addObjectsFromArray:v.subviews];
    }
    return nil;
}
- (void)focusCurrentWebResponderIfNeeded {
    if (!_wantsWebFocus || !self.window.isKeyWindow ||
        self.isHiddenOrHasHiddenAncestor) return;
    NSResponder* current = _focusedWidget.anyObject;
    if ([current isKindOfClass:NSView.class]) {
        NSView* currentView = static_cast<NSView*>(current);
        if ([currentView isDescendantOf:self] && !currentView.isHidden) return;
    }
    if (NSView* rwhv = [self currentRenderWidgetView]) [self focusWebResponder:rwhv];
}
- (void)focusWebResponder:(NSResponder*)responder {
    if (!_wantsWebFocus || !self.window.isKeyWindow ||
        self.isHiddenOrHasHiddenAncestor || self.window.firstResponder == responder ||
        _focusedWidget.anyObject == responder) return;
    if (!_focusedWidget) _focusedWidget = [[NSHashTable weakObjectsHashTable] retain];
    [self resignWebResponder];
    [_focusedWidget addObject:responder];
    if (![responder becomeFirstResponder]) [_focusedWidget removeObject:responder];
}
- (void)resignWebResponder {
    NSResponder* current = _focusedWidget.anyObject;
    if (!current) return;
    [_focusedWidget removeAllObjects];
    [current resignFirstResponder];
}
- (void)releaseWebFocus {
    _wantsWebFocus = NO;
    [self resignWebResponder];
}
- (void)viewDidHide {
    [self resignWebResponder];
    [super viewDidHide];
}
- (void)viewWillMoveToWindow:(NSWindow*)window {
    if (window != self.window) [self releaseWebFocus];
    [super viewWillMoveToWindow:window];
}
- (void)dealloc {
    [_focusedWidget release];
    [_navigationCover release];
    [super dealloc];
}
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = YES;
        _cefWidthPt = std::max(1, (int)std::lround(frameRect.size.width));
        _cefHeightPt = std::max(1, (int)std::lround(frameRect.size.height));
        _topContentInsetPt = 0;
        _appliedTopContentInsetPt = 0;
        _hasCachedBg = NO;
        _cachedBgR = _cachedBgG = _cachedBgB = 0.f;
        _cachedBgSubviewCount = 0;
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (void)syncChildSubviews {
    const NSRect b = self.bounds;
    if (b.size.width < 1.0 || b.size.height < 1.0) return;
    bool needsCommit = false;
    for (NSView* sub in self.subviews) {
        if (sub.autoresizingMask != (NSViewWidthSizable | NSViewHeightSizable) ||
            !NSEqualRects(sub.frame, b) || sub.isHidden || sub.alphaValue < 1.0 ||
            (sub.layer && sub.layer.isHidden)) {
            needsCommit = true;
            break;
        }
    }
    if (needsCommit) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        for (NSView* sub in self.subviews) {
            if (sub.autoresizingMask != (NSViewWidthSizable | NSViewHeightSizable))
                sub.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            if (!NSEqualRects(sub.frame, b)) sub.frame = b;
            if (sub.isHidden) sub.hidden = NO;
            if (sub.alphaValue < 1.0) sub.alphaValue = 1.0;
            if (sub.layer && sub.layer.isHidden) sub.layer.hidden = NO;
        }
        [CATransaction commit];
    }
    const int desiredInset = (_hostedInFullscreen || _fullscreenInsetSuppressed) ? 0 : std::max(0, _topContentInsetPt);
    if (desiredInset != 0 || _appliedTopContentInsetPt != 0) {
        sxApplyNativeTopInsetRecursive(self, (CGFloat)desiredInset);
        _appliedTopContentInsetPt = desiredInset;
    }
    [self focusCurrentWebResponderIfNeeded];
}
- (void)didAddSubview:(NSView*)subview {
    [super didAddSubview:subview];
    [self syncChildSubviews];
}
- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [self syncChildSubviews];
}
@end

@interface SXNativePassthroughView : NSView
@end
@implementation SXNativePassthroughView
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
@end

// Persistent, non-interactive sibling of the web underlay. The compositor
// resamples the page even when Safarium has no toolbar frames to submit.
@interface SXNativeCaretOverlayView : NSView
@property (nonatomic, retain) CALayer* caretLayer;
@property (nonatomic, assign) float lastEditStamp;
@property (nonatomic, assign) BOOL wasVisible;
@end

@implementation SXNativeCaretOverlayView
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = YES;
        _caretLayer = [[CALayer layer] retain];
        _caretLayer.cornerRadius = 1.0;
        _caretLayer.anchorPoint = CGPointMake(0.0, 0.0);
        [self.layer addSublayer:_caretLayer];
        _lastEditStamp = -1.0f;
        _wasVisible = NO;
        self.hidden = YES;
    }
    return self;
}
- (void)dealloc {
    [_caretLayer release];
    [super dealloc];
}
- (BOOL)isFlipped { return YES; }
- (NSView*)hitTest:(NSPoint)point {
    (void)point;
    return nil;
}
@end

@interface SXTabPreviewGlassView : SXNativePassthroughView
@property (nonatomic, retain) NSView* lightMaterial;
@property (nonatomic, retain) NSView* darkMaterial;
@property (nonatomic, retain) NSVisualEffectView* fallbackMaterial;
@property (nonatomic, assign) BOOL darkStyle;
- (void)applyDarkStyle:(BOOL)dark;
@end
@implementation SXTabPreviewGlassView
- (void)dealloc {
    [_lightMaterial release];
    [_darkMaterial release];
    [_fallbackMaterial release];
    [super dealloc];
}
- (instancetype)initWithFrame:(NSRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    self.wantsLayer = YES;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
    if (@available(macOS 26.0, *)) {
        NSGlassEffectView* lightGlass = [[[NSGlassEffectView alloc] initWithFrame:self.bounds] autorelease];
        lightGlass.style = NSGlassEffectViewStyleRegular;
        lightGlass.cornerRadius = 18;
        lightGlass.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
        NSView* lightContent = [[[NSView alloc] initWithFrame:self.bounds] autorelease];
        lightContent.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        lightGlass.contentView = lightContent;
        lightGlass.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [self addSubview:lightGlass];
        self.lightMaterial = lightGlass;

        // Use Clear glass with an explicit dark charcoal tint layer so dark
        // previews never wash out under bright video or global Aqua defaults.
        NSGlassEffectView* darkGlass = [[[NSGlassEffectView alloc] initWithFrame:self.bounds] autorelease];
        darkGlass.style = NSGlassEffectViewStyleClear;
        darkGlass.cornerRadius = 18;
        darkGlass.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
        NSView* darkContent = [[[NSView alloc] initWithFrame:self.bounds] autorelease];
        darkContent.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        darkContent.wantsLayer = YES;
        darkContent.layer.backgroundColor = [NSColor colorWithSRGBRed:0.09 green:0.09 blue:0.10 alpha:0.74].CGColor;
        darkContent.layer.cornerRadius = 18;
        darkContent.layer.masksToBounds = YES;
        darkContent.layer.borderWidth = 0.5;
        darkContent.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.14].CGColor;
        darkGlass.contentView = darkContent;
        darkGlass.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        darkGlass.hidden = YES;
        [self addSubview:darkGlass];
        self.darkMaterial = darkGlass;
    }
#endif
    if (!self.lightMaterial) {
        NSVisualEffectView* frost = [[[NSVisualEffectView alloc] initWithFrame:self.bounds] autorelease];
        frost.material = NSVisualEffectMaterialPopover;
        frost.blendingMode = NSVisualEffectBlendingModeWithinWindow;
        frost.state = NSVisualEffectStateActive;
        frost.wantsLayer = YES;
        frost.layer.cornerRadius = 18;
        frost.layer.masksToBounds = YES;
        frost.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [self addSubview:frost];
        self.fallbackMaterial = frost;
    }
    return self;
}
- (void)applyDarkStyle:(BOOL)dark {
    self.darkStyle = dark;
    NSAppearanceName name = dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua;
    if (![self.appearance.name isEqualToString:name]) self.appearance = [NSAppearance appearanceNamed:name];
    if (self.lightMaterial && self.darkMaterial) {
        if (self.lightMaterial.hidden != dark) self.lightMaterial.hidden = dark;
        if (self.darkMaterial.hidden != !dark) self.darkMaterial.hidden = !dark;
    } else if (self.fallbackMaterial) {
        if (![self.fallbackMaterial.appearance.name isEqualToString:name]) {
            self.fallbackMaterial.appearance = [NSAppearance appearanceNamed:name];
        }
    }
}
@end

// Exterior-only shadow overlay positioned above the Metal surface so the
// preview's top drop shadow is never clipped along the toolbar punchout seam.
static constexpr CGFloat kSXPreviewShadowPad = 36.0;

@interface SXTabPreviewShadowView : SXNativePassthroughView
@property (nonatomic, retain) CALayer* shadowCasterLayer;
@property (nonatomic, retain) CAShapeLayer* cutoutMaskLayer;
@property (nonatomic, assign) NSSize lastBoxSize;
@property (nonatomic, assign) BOOL lastDark;
@property (nonatomic, assign) BOOL configured;
- (void)syncBoxSize:(NSSize)boxSize dark:(BOOL)dark;
@end
@implementation SXTabPreviewShadowView
- (void)dealloc {
    [_shadowCasterLayer release];
    [_cutoutMaskLayer release];
    [super dealloc];
}
- (BOOL)isFlipped { return YES; }
- (instancetype)initWithFrame:(NSRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    self.wantsLayer = YES;
    self.layer.masksToBounds = NO;
    CALayer* caster = [CALayer layer];
    caster.shadowColor = NSColor.blackColor.CGColor;
    caster.shadowRadius = 10.0;
    caster.shadowOffset = CGSizeMake(0.0, 4.0);
    [self.layer addSublayer:caster];
    self.shadowCasterLayer = caster;

    CAShapeLayer* mask = [CAShapeLayer layer];
    mask.fillRule = kCAFillRuleEvenOdd;
    self.layer.mask = mask;
    self.cutoutMaskLayer = mask;
    return self;
}
- (void)syncBoxSize:(NSSize)boxSize dark:(BOOL)dark {
    if (self.configured && NSEqualSizes(self.lastBoxSize, boxSize) && self.lastDark == dark) return;
    self.configured = YES;
    self.lastBoxSize = boxSize;
    self.lastDark = dark;

    const NSRect bounds = NSMakeRect(0.0, 0.0, boxSize.width + 2.0 * kSXPreviewShadowPad,
                                     boxSize.height + 2.0 * kSXPreviewShadowPad);
    const CGRect pillRect = CGRectMake(kSXPreviewShadowPad, kSXPreviewShadowPad, boxSize.width, boxSize.height);
    const CGFloat r = std::min<CGFloat>(18.0, 0.5 * std::min(boxSize.width, boxSize.height));
    CGPathRef pillPath = CGPathCreateWithRoundedRect(pillRect, r, r, nullptr);
    CGMutablePathRef maskPath = CGPathCreateMutable();
    CGPathAddRect(maskPath, nullptr, bounds);
    CGPathAddPath(maskPath, nullptr, pillPath);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.shadowCasterLayer.frame = bounds;
    self.shadowCasterLayer.shadowOpacity = dark ? 0.42f : 0.22f;
    self.shadowCasterLayer.shadowPath = pillPath;
    self.cutoutMaskLayer.frame = bounds;
    self.cutoutMaskLayer.path = maskPath;
    [CATransaction commit];

    CGPathRelease(maskPath);
    CGPathRelease(pillPath);
}
@end

@interface SXNativeToolbarBackdropView : NSView
@property(nonatomic) uint64_t slotId;
@property (nonatomic, retain) CALayer* backdropLayer;
@property (nonatomic, retain) SXNativePassthroughView* tintOverlayView;
@property (nonatomic, retain) CAGradientLayer* tintLayer;
@property (nonatomic, retain) SXNativePassthroughView* liquidGlassHost;
@property (nonatomic, retain) NSView* liquidGlassLightView;
@property (nonatomic, retain) NSView* liquidGlassDarkView;
@property (nonatomic, retain) CAGradientLayer* liquidGlassMaskLayer;
@property (nonatomic, retain) CAGradientLayer* backdropFadeMaskLayer;
@property (nonatomic, retain) NSVisualEffectView* fallbackEffectView;
@property (nonatomic, assign) BOOL initialized;
@property (nonatomic, assign) BOOL lastRefractive;
@property (nonatomic, assign) float lastFrost;
@property (nonatomic, assign) BOOL lastDisableHDR;
@property (nonatomic, assign) BOOL lastDarkMode;
@property (nonatomic, assign) BOOL lastHasFixed;
@property (nonatomic, assign) BOOL lastOverlayOpaque;
@property (nonatomic, assign) BOOL lastAtRest;
@property (nonatomic, assign) float lastTopBarH;
@property (nonatomic, assign) float lastR, lastG, lastB;
@property (nonatomic, assign) float lastFixedR, lastFixedG, lastFixedB, lastFixedA;
@property (nonatomic, assign) NSSize builtSize;
@property (nonatomic, assign) NSUInteger glassCrossfadeGen;
- (void)applyParams:(const safarium::MacToolbarBackdropParams&)p;
@end

static double sxQuinticFalloff(double u) {
    double c = std::clamp(u, 0.0, 1.0);
    return 1.0 - c * c * c * (c * (c * 6.0 - 15.0) + 10.0);
}

static NSObject* sxMakeCAFilter(NSString* type) {
    Class filterCls = NSClassFromString(@"CAFilter");
    SEL sel = NSSelectorFromString(@"filterWithType:");
    if (!filterCls || ![filterCls respondsToSelector:sel]) return nil;
    return ((NSObject* (*)(id, SEL, NSString*))objc_msgSend)(filterCls, sel, type);
}

static CGImageRef sxMakeRefractionMapImage(double h, double solidEnd, double fadeEnd) {
    constexpr int rows = 128;
    constexpr int cols = 128;
    const double fadeSpan = std::max(1.0, fadeEnd - solidEnd);
    const double safeSolid = std::max(1.0, solidEnd);
    std::vector<uint8_t> pixels(rows * cols * 4, 128);
    constexpr double kPi = 3.14159265358979323846;
    constexpr double kVerticalCurve = 1.50;
    constexpr double kRippleFreq = 4.8;
    constexpr double kRippleStrength = 0.69;
    for (int row = 0; row < rows; ++row) {
        const double primaryFrac = double(row) / double(rows - 1);
        const double pos = primaryFrac * h;
        const double fade = (pos <= solidEnd) ? 1.0
            : (pos >= fadeEnd) ? 0.0
            : sxQuinticFalloff((pos - solidEnd) / fadeSpan);
        const double t = std::clamp(pos / safeSolid, 0.0, 1.0);
        const double basePrimary = (std::cos(t * kPi) * kVerticalCurve + std::sin(t * kPi * 2.0) * 0.22) * fade;
        for (int col = 0; col < cols; ++col) {
            const double crossFrac = double(col) / double(cols - 1);
            const double edgeCross = std::sin(crossFrac * kPi);
            const double nCross = std::clamp(
                std::sin(crossFrac * kPi * kRippleFreq + t * kPi) * kRippleStrength * edgeCross * fade, -1.0, 1.0);
            const double nPrimary = std::clamp(
                basePrimary + std::cos(crossFrac * kPi * 4.0) * (kRippleStrength * 0.3) * edgeCross * fade, -1.0, 1.0);
            const size_t idx = size_t(row * cols + col) * 4u;
            pixels[idx + 0] = static_cast<uint8_t>(std::clamp(int(std::llround(128.0 + nCross * 127.0)), 0, 255));
            pixels[idx + 1] = static_cast<uint8_t>(std::clamp(int(std::llround(128.0 + nPrimary * 127.0)), 0, 255));
            pixels[idx + 2] = 128;
            pixels[idx + 3] = 255;
        }
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, pixels.data(), static_cast<CFIndex>(pixels.size()));
    if (!data) return nullptr;
    CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
    CFRelease(data);
    if (!provider) return nullptr;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGImageRef img = CGImageCreate(cols, rows, 8, 32, cols * 4, cs,
                                   kCGBitmapByteOrderDefault | kCGImageAlphaPremultipliedLast,
                                   provider, nullptr, true, kCGRenderingIntentDefault);
    CGColorSpaceRelease(cs);
    CGDataProviderRelease(provider);
    return img;
}

static CGImageRef sxMakeBlurMaskImage(double h, double solidEnd, double fadeEnd) {
    constexpr int rows = 128;
    const double fadeSpan = std::max(0.0, fadeEnd - solidEnd);
    std::vector<uint8_t> pixels(rows * 4, 0);
    for (int i = 0; i < rows; ++i) {
        const double pos = double(i) / double(rows - 1) * h;
        const double p = (pos <= solidEnd) ? 1.0
            : (fadeSpan <= 0.5 || pos >= fadeEnd) ? 0.0
            : sxQuinticFalloff((pos - solidEnd) / fadeSpan);
        const uint8_t v = static_cast<uint8_t>(std::clamp(int(std::llround(p * 255.0)), 0, 255));
        pixels[size_t(i) * 4u + 0] = v;
        pixels[size_t(i) * 4u + 1] = v;
        pixels[size_t(i) * 4u + 2] = v;
        pixels[size_t(i) * 4u + 3] = v;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, pixels.data(), static_cast<CFIndex>(pixels.size()));
    if (!data) return nullptr;
    CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
    CFRelease(data);
    if (!provider) return nullptr;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGImageRef img = CGImageCreate(1, rows, 8, 32, 4, cs,
                                   kCGBitmapByteOrderDefault | kCGImageAlphaPremultipliedLast,
                                   provider, nullptr, true, kCGRenderingIntentDefault);
    CGColorSpaceRelease(cs);
    CGDataProviderRelease(provider);
    return img;
}

@implementation SXNativeToolbarBackdropView
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = YES;
        self.hidden = YES;
        _lastFrost = -1.f;
        _builtSize = NSZeroSize;
        [self buildSublayers];
    }
    return self;
}
- (void)dealloc {
    [_backdropLayer release];
    [_tintOverlayView release];
    [_tintLayer release];
    [_liquidGlassHost release];
    [_liquidGlassLightView release];
    [_liquidGlassDarkView release];
    [_liquidGlassMaskLayer release];
    [_backdropFadeMaskLayer release];
    [_fallbackEffectView release];
    [super dealloc];
}
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)mouseDownCanMoveWindow { return NO; }

- (void)buildSublayers {
    _tintLayer = [[CAGradientLayer layer] retain];
    _tintLayer.startPoint = CGPointMake(0.5, 1.0);
    _tintLayer.endPoint = CGPointMake(0.5, 0.0);

    _liquidGlassMaskLayer = [[CAGradientLayer layer] retain];
    _liquidGlassMaskLayer.startPoint = CGPointMake(0.5, 1.0);
    _liquidGlassMaskLayer.endPoint = CGPointMake(0.5, 0.0);

    _backdropFadeMaskLayer = [[CAGradientLayer layer] retain];
    _backdropFadeMaskLayer.startPoint = CGPointMake(0.5, 1.0);
    _backdropFadeMaskLayer.endPoint = CGPointMake(0.5, 0.0);

    Class backdropCls = NSClassFromString(@"CABackdropLayer");
    if (backdropCls && sxMakeCAFilter(@"gaussianBlur")) {
        CALayer* backdrop = [[[backdropCls alloc] init] autorelease];
        if ([backdrop respondsToSelector:NSSelectorFromString(@"setWindowServerAware:")]) {
            [backdrop setValue:@YES forKey:@"windowServerAware"];
        }
        if ([backdrop respondsToSelector:NSSelectorFromString(@"setScale:")]) {
            [backdrop setValue:@0.5 forKey:@"scale"];
        }
        [self.layer addSublayer:backdrop];
        self.backdropLayer = backdrop;
    } else {
        NSVisualEffectView* effect = [[[NSVisualEffectView alloc] initWithFrame:self.bounds] autorelease];
        effect.material = NSVisualEffectMaterialHeaderView;
        effect.blendingMode = NSVisualEffectBlendingModeWithinWindow;
        effect.state = NSVisualEffectStateActive;
        effect.wantsLayer = YES;
        [self addSubview:effect];
        self.fallbackEffectView = effect;
    }

    Class glassCls = NSClassFromString(@"NSGlassEffectView");
    if (glassCls) {
        SXNativePassthroughView* host = [[[SXNativePassthroughView alloc] initWithFrame:self.bounds] autorelease];
        host.wantsLayer = YES;
        host.layer.mask = _liquidGlassMaskLayer;
        host.hidden = YES;

        NSView* lightGV = [[[glassCls alloc] initWithFrame:host.bounds] autorelease];
        NSView* darkGV = [[[glassCls alloc] initWithFrame:host.bounds] autorelease];
        for (NSView* gv in @[lightGV, darkGV]) {
            if ([gv respondsToSelector:NSSelectorFromString(@"setStyle:")]) {
                [gv setValue:@1 forKey:@"style"];
            }
            if ([gv respondsToSelector:NSSelectorFromString(@"setCornerRadius:")]) {
                [gv setValue:@26.0 forKey:@"cornerRadius"];
            }
            gv.wantsLayer = YES;
        }
        lightGV.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
        darkGV.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
        lightGV.layer.opacity = 1.0f;
        darkGV.layer.opacity = 0.0f;
        lightGV.hidden = NO;
        darkGV.hidden = YES;
        [host addSubview:lightGV];
        [host addSubview:darkGV];
        [self addSubview:host];
        self.liquidGlassHost = host;
        self.liquidGlassLightView = lightGV;
        self.liquidGlassDarkView = darkGV;
    }

    SXNativePassthroughView* tintView = [[[SXNativePassthroughView alloc] initWithFrame:self.bounds] autorelease];
    tintView.wantsLayer = YES;
    tintView.layer.masksToBounds = YES;
    [tintView.layer addSublayer:_tintLayer];
    [self addSubview:tintView];
    self.tintOverlayView = tintView;
}

- (void)rebuildFiltersForRefractive:(BOOL)refractive frost:(float)frost disableHDR:(BOOL)disableHDR {
    if (!_backdropLayer) return;
    NSMutableArray* filters = [NSMutableArray array];
    if (refractive) {
        NSObject* disp = sxMakeCAFilter(@"displacementMap");
        if (disp) { [disp setValue:@6.5 forKey:@"inputAmount"]; [filters addObject:disp]; }
        NSObject* chrom = sxMakeCAFilter(@"chromaticAberrationMap");
        if (chrom) { [chrom setValue:@3.98 forKey:@"inputAmount"]; [filters addObject:chrom]; }
        if (frost > 0.05f) {
            NSObject* blur = sxMakeCAFilter(@"variableBlur");
            if (blur) {
                [blur setValue:@((double)frost) forKey:@"inputRadius"];
                [blur setValue:@YES forKey:@"inputNormalizeEdges"];
                [filters addObject:blur];
            }
        }
        NSObject* sat = sxMakeCAFilter(@"colorSaturate");
        if (sat) { [sat setValue:@1.98 forKey:@"inputAmount"]; [filters addObject:sat]; }
        if (disableHDR) {
            NSObject* sdr = sxMakeCAFilter(@"sdrNormalize");
            if (sdr) {
                [sdr setValue:@1.0 forKey:@"inputClamp"];
                [sdr setValue:@YES forKey:@"inputClampPreserveHue"];
                [filters addObject:sdr];
            }
        }
        if ([_backdropLayer respondsToSelector:NSSelectorFromString(@"setReducesCaptureBitDepth:")]) {
            [_backdropLayer setValue:@(disableHDR) forKey:@"reducesCaptureBitDepth"];
        }
        if ([_backdropLayer respondsToSelector:NSSelectorFromString(@"setScale:")]) {
            [_backdropLayer setValue:@1.0 forKey:@"scale"];
        }
        _backdropLayer.mask = _backdropFadeMaskLayer;
    } else {
        if ([_backdropLayer respondsToSelector:NSSelectorFromString(@"setReducesCaptureBitDepth:")]) {
            [_backdropLayer setValue:@NO forKey:@"reducesCaptureBitDepth"];
        }
        NSObject* blur = sxMakeCAFilter(@"gaussianBlur");
        if (blur) {
            // A 6 pt radius gives a roughly 15 pt 10–90% edge transition.
            [blur setValue:@6.0 forKey:@"inputRadius"];
            [blur setValue:@YES forKey:@"inputNormalizeEdges"];
            [filters addObject:blur];
        }
        NSObject* sat = sxMakeCAFilter(@"colorSaturate");
        if (sat) {
            [sat setValue:@1.38 forKey:@"inputAmount"];
            [filters addObject:sat];
        }
        if ([_backdropLayer respondsToSelector:NSSelectorFromString(@"setScale:")]) {
            [_backdropLayer setValue:@0.5 forKey:@"scale"];
        }
        _backdropLayer.mask = nil;
    }
    _backdropLayer.filters = filters;
}

- (void)updateMasksForRefractive:(BOOL)refractive topBarH:(float)topBarH hasFixed:(BOOL)hasFixed frost:(float)frost {
    const double h = std::max(1.0, (double)self.bounds.size.height);
    const double solidEnd = std::clamp((double)topBarH, 0.0, h);
    const double edge = std::max(0.0, h - solidEnd);
    if (refractive && hasFixed) {
        const double seamBefore = std::clamp((solidEnd - 0.02) / h, 0.0, 1.0);
        const double seamAfter = std::clamp((solidEnd + 0.02) / h, 0.0, 1.0);
        _backdropFadeMaskLayer.locations = @[@0.0, @(seamBefore), @(seamAfter), @1.0];
        _backdropFadeMaskLayer.colors = @[
            (id)[NSColor whiteColor].CGColor,
            (id)[NSColor whiteColor].CGColor,
            (id)[NSColor clearColor].CGColor,
            (id)[NSColor clearColor].CGColor,
        ];
        const double seamStop = std::max(0.0, solidEnd - 0.02);
        const double fadeStart = std::max(0.0, seamStop - 16.0);
        NSMutableArray* gLocs = [NSMutableArray arrayWithCapacity:10];
        NSMutableArray* gCols = [NSMutableArray arrayWithCapacity:10];
        [gLocs addObject:@0.0];
        [gCols addObject:(id)[NSColor whiteColor].CGColor];
        for (int i = 0; i < 8; ++i) {
            const double t = double(i) / 7.0;
            const double y = fadeStart + t * (seamStop - fadeStart);
            [gLocs addObject:@(std::clamp(y / h, 0.0, 1.0))];
            [gCols addObject:(id)[NSColor colorWithWhite:1.0 alpha:(CGFloat)sxQuinticFalloff(t)].CGColor];
        }
        [gLocs addObject:@1.0];
        [gCols addObject:(id)[NSColor clearColor].CGColor];
        _liquidGlassMaskLayer.locations = gLocs;
        _liquidGlassMaskLayer.colors = gCols;
    } else {
        NSMutableArray* locs = [NSMutableArray arrayWithCapacity:12];
        NSMutableArray* cols = [NSMutableArray arrayWithCapacity:12];
        for (int i = 0; i < 12; ++i) {
            double loc = (double)i / 11.0;
            double y = loc * h;
            double a = (!refractive || edge <= 0.5 || y <= solidEnd) ? 1.0 : sxQuinticFalloff((y - solidEnd) / edge);
            [locs addObject:@(loc)];
            [cols addObject:(id)[NSColor colorWithWhite:1.0 alpha:(CGFloat)a].CGColor];
        }
        _backdropFadeMaskLayer.locations = locs;
        _backdropFadeMaskLayer.colors = cols;
        _liquidGlassMaskLayer.locations = locs;
        _liquidGlassMaskLayer.colors = cols;
    }

    if (refractive && _backdropLayer) {
        const double lensSolid = hasFixed ? std::max(1.0, solidEnd - 22.0) : solidEnd;
        const double lensFade = hasFixed ? std::max(2.0, solidEnd - 4.0) : h;
        CGImageRef lens = sxMakeRefractionMapImage(h, lensSolid, lensFade);
        if (lens) {
            [_backdropLayer setValue:(id)lens forKeyPath:@"filters.displacementMap.inputMaskImage"];
            [_backdropLayer setValue:(id)lens forKeyPath:@"filters.chromaticAberrationMap.inputMaskImage"];
            CGImageRelease(lens);
        }
        if (frost > 0.05f) {
            const double blurSolid = solidEnd;
            const double blurFade = hasFixed ? std::min(h, solidEnd + 0.5) : h;
            CGImageRef blurMask = sxMakeBlurMaskImage(h, blurSolid, blurFade);
            if (blurMask) {
                [_backdropLayer setValue:(id)blurMask forKeyPath:@"filters.variableBlur.inputMaskImage"];
                CGImageRelease(blurMask);
            }
        }
    }
}

- (void)layoutSublayersWithTopBarH:(float)topBarH refractive:(BOOL)refractive hasFixed:(BOOL)hasFixed frost:(float)frost {
    const NSRect b = self.bounds;
    const CGFloat overhang = 56.0;
    const NSRect glassFrame = NSMakeRect(-overhang, 0.0, b.size.width + overhang * 2.0, b.size.height);
    const NSRect glassBounds = NSMakeRect(0.0, 0.0, glassFrame.size.width, glassFrame.size.height);
    _backdropLayer.frame = b;
    _fallbackEffectView.frame = b;
    _tintOverlayView.frame = b;
    _tintLayer.frame = _tintOverlayView.bounds;
    _liquidGlassHost.frame = glassFrame;
    _liquidGlassLightView.frame = glassBounds;
    _liquidGlassDarkView.frame = glassBounds;
    _liquidGlassMaskLayer.frame = glassBounds;
    _backdropFadeMaskLayer.frame = b;
    [self updateMasksForRefractive:refractive topBarH:topBarH hasFixed:hasFixed frost:frost];
}

- (void)applyParams:(const safarium::MacToolbarBackdropParams&)p {
    const float edgeH = p.refractive ? 26.0f : 0.0f;
    const NSRect nextFrame = NSMakeRect(p.x, p.y, std::max(0.f, p.w), std::max(0.f, p.topBarH + edgeH));
    const BOOL wasHidden = self.isHidden;
    const BOOL filterChanged = !_initialized || _lastRefractive != p.refractive ||
        (p.refractive && std::fabs(_lastFrost - p.frost) > 0.05f) ||
        (p.refractive && _lastDisableHDR != p.disableHDR);
    const BOOL sizeChanged = !NSEqualSizes(_builtSize, nextFrame.size) || std::fabs(_lastTopBarH - p.topBarH) > 0.5f;
    const BOOL tabChanged = self.slotId != p.slotId;
    self.slotId = p.slotId;
    const BOOL visualChanged = tabChanged || !_initialized || filterChanged || sizeChanged ||
        _lastDarkMode != p.darkMode || _lastHasFixed != p.hasFixedHeader ||
        _lastOverlayOpaque != p.overlayOpaque || _lastAtRest != p.atRest ||
        std::fabs(_lastR - p.r) > 0.004f || std::fabs(_lastG - p.g) > 0.004f || std::fabs(_lastB - p.b) > 0.004f ||
        (p.hasFixedHeader && (std::fabs(_lastFixedR - p.fixedR) > 0.004f ||
                              std::fabs(_lastFixedG - p.fixedG) > 0.004f ||
                              std::fabs(_lastFixedB - p.fixedB) > 0.004f ||
                              std::fabs(_lastFixedA - p.fixedA) > 0.01f));

    if (!NSEqualRects(self.frame, nextFrame) || self.isHidden) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (!NSEqualRects(self.frame, nextFrame)) self.frame = nextFrame;
        if (self.isHidden) self.hidden = NO;
        [CATransaction commit];
    }
    if (!visualChanged && !wasHidden) return;

    // Changing the filter and fading the tint independently exposes sharp
    // page text until the tint reaches full opacity. Switch the material in
    // one transaction, retaining color animation within the same material.
    const auto opaque = [](bool overlay, bool refractive, bool fixed, bool rest) {
        return overlay || (!refractive && (fixed || rest));
    };
    const bool solid = opaque(p.overlayOpaque, p.refractive, p.hasFixedHeader, p.atRest);
    const bool materialChanged = solid != opaque(_lastOverlayOpaque, _lastRefractive, _lastHasFixed, _lastAtRest);
    if (tabChanged || materialChanged) {
        [_tintLayer removeAnimationForKey:@"colors"];
        [_tintLayer removeAnimationForKey:@"locations"];
    }
    if (tabChanged) {
        [_liquidGlassLightView.layer removeAnimationForKey:@"opacity"];
        [_liquidGlassDarkView.layer removeAnimationForKey:@"opacity"];
    }
    const BOOL animate = _initialized && !tabChanged && !wasHidden && !p.reducedMotion && !filterChanged && !sizeChanged;
    if (filterChanged) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [self rebuildFiltersForRefractive:p.refractive frost:p.frost disableHDR:p.disableHDR];
        [CATransaction commit];
    }
    if (sizeChanged || filterChanged || !_initialized || (p.refractive && _lastHasFixed != p.hasFixedHeader)) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [self layoutSublayersWithTopBarH:p.topBarH refractive:p.refractive hasFixed:p.hasFixedHeader frost:p.frost];
        [CATransaction commit];
        _builtSize = nextFrame.size;
    }

    const double h = std::max(1.0, (double)nextFrame.size.height);
    const double seamLoc = std::clamp((double)p.topBarH / h, 0.0, 1.0);
    NSMutableArray* locs = [NSMutableArray arrayWithCapacity:12];
    NSMutableArray* cols = [NSMutableArray arrayWithCapacity:12];

    auto makeSRGB = [](float r, float g, float b, float a) -> id {
        return (id)[NSColor colorWithSRGBRed:std::clamp(r, 0.f, 1.f)
                                       green:std::clamp(g, 0.f, 1.f)
                                        blue:std::clamp(b, 0.f, 1.f)
                                       alpha:std::clamp(a, 0.f, 1.f)].CGColor;
    };

    if (p.overlayOpaque) {
        const double afterLoc = std::min(1.0, seamLoc + 0.002);
        const double stops[12] = {0.0, seamLoc * 0.2, seamLoc * 0.4, seamLoc * 0.6, seamLoc * 0.8,
                                  seamLoc * 0.9, seamLoc * 0.95, seamLoc, afterLoc,
                                  std::min(1.0, afterLoc + 0.01), std::min(1.0, afterLoc + 0.02), 1.0};
        const float tailA = p.refractive ? 0.f : 1.f;
        const float alphas[12] = {1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, tailA, tailA, tailA, tailA};
        for (int i = 0; i < 12; ++i) {
            [locs addObject:@(stops[i])];
            [cols addObject:makeSRGB(p.r, p.g, p.b, alphas[i])];
        }
    } else if (p.refractive) {
        if (p.hasFixedHeader) {
            const float targetA = p.fixedA < 0.98f ? std::clamp(p.fixedA, 0.72f, 0.96f) : 1.0f;
            const double endLoc = std::min(1.0, seamLoc + 0.006);
            const double afterLoc = std::min(1.0, seamLoc + 0.014);
            const double stops[12] = {0.0, seamLoc * 0.16, seamLoc * 0.34, seamLoc * 0.52,
                                      seamLoc * 0.68, seamLoc * 0.80, seamLoc * 0.90, seamLoc * 0.95,
                                      seamLoc, endLoc, afterLoc, 1.0};
            const float alphas[12] = {0.f, targetA * 0.04f, targetA * 0.18f, targetA * 0.44f,
                                      targetA * 0.72f, targetA * 0.89f, targetA * 0.97f, targetA,
                                      targetA, targetA, 0.f, 0.f};
            for (int i = 0; i < 12; ++i) {
                [locs addObject:@(stops[i])];
                [cols addObject:makeSRGB(p.fixedR, p.fixedG, p.fixedB, alphas[i])];
            }
        } else {
            const float baseR = p.darkMode ? 0.11f : 0.93f;
            const float baseG = p.darkMode ? 0.11f : 0.93f;
            const float baseB = p.darkMode ? 0.12f : 0.94f;
            const float strength = p.darkMode ? 0.10f : 0.06f;
            for (int i = 0; i < 12; ++i) {
                const double loc = (double)i / 11.0;
                const double y = loc * h;
                const double prof = y <= p.topBarH ? 1.0 : sxQuinticFalloff((y - p.topBarH) / std::max(1.0, h - p.topBarH));
                [locs addObject:@(loc)];
                [cols addObject:makeSRGB(baseR, baseG, baseB, strength * (float)prof)];
            }
        }
    } else {
        // The native inset carries the moving document above pinned
        // rows unless a distinct site masthead owns the toolbar tint.
        const float tr = p.r;
        const float tg = p.g;
        const float tb = p.b;
        const float ta = solid ? 1.0f : 0.84f;
        for (int i = 0; i < 12; ++i) {
            [locs addObject:@((double)i / 11.0)];
            [cols addObject:makeSRGB(tr, tg, tb, ta)];
        }
    }

    if (_fallbackEffectView) {
        const BOOL hideFallback = p.refractive || p.overlayOpaque;
        _fallbackEffectView.appearance = [NSAppearance appearanceNamed:p.darkMode ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
        _fallbackEffectView.alphaValue = hideFallback ? 0.0 : 1.0;
        _fallbackEffectView.hidden = hideFallback;
    }
    if (_liquidGlassHost) {
        const BOOL showGlass = p.refractive && !p.overlayOpaque;
        const BOOL darkTarget = p.darkMode;
        _liquidGlassHost.hidden = !showGlass;
        _liquidGlassHost.alphaValue = showGlass ? 1.0 : 0.0;
        if (!showGlass) {
            self.glassCrossfadeGen += 1;
            [_liquidGlassLightView.layer removeAnimationForKey:@"opacity"];
            [_liquidGlassDarkView.layer removeAnimationForKey:@"opacity"];
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            _liquidGlassLightView.layer.opacity = darkTarget ? 0.0f : 1.0f;
            _liquidGlassDarkView.layer.opacity = darkTarget ? 1.0f : 0.0f;
            _liquidGlassLightView.hidden = YES;
            _liquidGlassDarkView.hidden = YES;
            [CATransaction commit];
        } else if (animate && _lastDarkMode != darkTarget) {
            const NSUInteger gen = ++self.glassCrossfadeGen;
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            _liquidGlassLightView.hidden = NO;
            _liquidGlassDarkView.hidden = NO;
            [CATransaction commit];
            [CATransaction begin];
            [CATransaction setAnimationDuration:0.18];
            [CATransaction setAnimationTimingFunction:[CAMediaTimingFunction functionWithControlPoints:0.25f:0.1f:0.25f:1.0f]];
            [CATransaction setCompletionBlock:^{
                if (self.glassCrossfadeGen == gen) {
                    (darkTarget ? self.liquidGlassLightView : self.liquidGlassDarkView).hidden = YES;
                }
            }];
            _liquidGlassLightView.layer.opacity = darkTarget ? 0.0f : 1.0f;
            _liquidGlassDarkView.layer.opacity = darkTarget ? 1.0f : 0.0f;
            [CATransaction commit];
        } else {
            self.glassCrossfadeGen += 1;
            [_liquidGlassLightView.layer removeAnimationForKey:@"opacity"];
            [_liquidGlassDarkView.layer removeAnimationForKey:@"opacity"];
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            _liquidGlassLightView.hidden = darkTarget ? YES : NO;
            _liquidGlassDarkView.hidden = darkTarget ? NO : YES;
            _liquidGlassLightView.layer.opacity = darkTarget ? 0.0f : 1.0f;
            _liquidGlassDarkView.layer.opacity = darkTarget ? 1.0f : 0.0f;
            [CATransaction commit];
        }
    }

    [CATransaction begin];
    if (animate && !materialChanged) {
        [CATransaction setAnimationDuration:(_lastHasFixed != p.hasFixedHeader || _lastOverlayOpaque != p.overlayOpaque) ? 0.12 : 0.18];
        [CATransaction setAnimationTimingFunction:[CAMediaTimingFunction functionWithControlPoints:0.25f:0.1f:0.25f:1.0f]];
    } else {
        [CATransaction setDisableActions:YES];
    }
    _backdropLayer.hidden = solid;
    _tintLayer.opacity = 1.0f;
    _tintLayer.locations = locs;
    _tintLayer.colors = cols;
    [CATransaction commit];

    _initialized = YES;
    _lastRefractive = p.refractive;
    _lastFrost = p.frost;
    _lastDisableHDR = p.disableHDR;
    _lastDarkMode = p.darkMode;
    _lastHasFixed = p.hasFixedHeader;
    _lastOverlayOpaque = p.overlayOpaque;
    _lastAtRest = p.atRest;
    _lastTopBarH = p.topBarH;
    _lastR = p.r; _lastG = p.g; _lastB = p.b;
    _lastFixedR = p.fixedR; _lastFixedG = p.fixedG; _lastFixedB = p.fixedB; _lastFixedA = p.fixedA;
}
@end

@interface SXNativeWebUnderlayView : NSView
@property (nonatomic) BOOL windowOccluded;
@end

@implementation SXNativeWebUnderlayView
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = YES;
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
@end

static bool sxDragDebugEnabled() {
    static const bool enabled = (std::getenv("SAFARIUM_DRAG_DEBUG") != nullptr);
    return enabled;
}

@interface SXNativeChromeDropView : NSView <NSDraggingDestination>
@end

@implementation SXNativeChromeDropView
- (BOOL)isFlipped { return YES; }
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (BOOL)wantsPeriodicDraggingUpdates { return NO; }

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    NSView* dst = self.superview;
    if (![dst respondsToSelector:@selector(draggingEntered:)]) return NSDragOperationNone;
    const NSDragOperation op = [(id<NSDraggingDestination>)dst draggingEntered:sender];
    if (sxDragDebugEnabled()) {
        const NSPoint loc = sender.draggingLocation;
        NSLog(@"[SXChromeDrop] entered loc=(%.1f,%.1f) op=0x%lx", loc.x, loc.y, (unsigned long)op);
    }
    return op;
}

- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender {
    NSView* dst = self.superview;
    if (![dst respondsToSelector:@selector(draggingUpdated:)]) return NSDragOperationNone;
    const NSDragOperation op = [(id<NSDraggingDestination>)dst draggingUpdated:sender];
    if (sxDragDebugEnabled()) {
        const NSPoint loc = sender.draggingLocation;
        NSLog(@"[SXChromeDrop] updated loc=(%.1f,%.1f) op=0x%lx", loc.x, loc.y, (unsigned long)op);
    }
    return op;
}

- (void)draggingExited:(id<NSDraggingInfo>)sender {
    NSView* dst = self.superview;
    if ([dst respondsToSelector:@selector(draggingExited:)]) {
        [(id<NSDraggingDestination>)dst draggingExited:sender];
    }
}

- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)sender {
    NSView* dst = self.superview;
    if (![dst respondsToSelector:@selector(prepareForDragOperation:)]) return NO;
    return [(id<NSDraggingDestination>)dst prepareForDragOperation:sender];
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    NSView* dst = self.superview;
    if (![dst respondsToSelector:@selector(performDragOperation:)]) return NO;
    const BOOL accepted = [(id<NSDraggingDestination>)dst performDragOperation:sender];
    if (sxDragDebugEnabled()) {
        const NSPoint loc = sender.draggingLocation;
        NSLog(@"[SXChromeDrop] perform loc=(%.1f,%.1f) accepted=%d", loc.x, loc.y, accepted ? 1 : 0);
    }
    return accepted;
}

- (void)concludeDragOperation:(id<NSDraggingInfo>)sender {
    NSView* dst = self.superview;
    if ([dst respondsToSelector:@selector(concludeDragOperation:)]) {
        [(id<NSDraggingDestination>)dst concludeDragOperation:sender];
    }
}

- (void)draggingEnded:(id<NSDraggingInfo>)sender {
    NSView* dst = self.superview;
    if ([dst respondsToSelector:@selector(draggingEnded:)]) {
        [(id<NSDraggingDestination>)dst draggingEnded:sender];
    }
}
@end

namespace safarium {
namespace {
IMP originalWindowMakeFirstResponder = nullptr;

static SXNativeTabContainerView* nativeContainerForResponder(NSResponder* responder) {
    if (![responder isKindOfClass:[NSView class]]) return nil;
    for (NSView* v = static_cast<NSView*>(responder); v != nil; v = v.superview) {
        if ([v isKindOfClass:[SXNativeTabContainerView class]]) return static_cast<SXNativeTabContainerView*>(v);
    }
    return nil;
}

BOOL sxWindowMakeFirstResponder(id self, SEL selector, NSResponder* responder) {
    SXNativeTabContainerView* container = nativeContainerForResponder(responder);
    if (container && !container.requestingFullscreenFocus) {
        // Metal keeps AppKit keyboard routing. Chromium still needs the widget
        // focus callback for out-of-process frames, which do not inherit the
        // main document's DevTools focus emulation.
        if (container.window == self && [responder isKindOfClass:NSClassFromString(@"RenderWidgetHostViewCocoa")])
            [container focusWebResponder:responder];
        return YES;
    }
    return reinterpret_cast<BOOL (*)(id, SEL, NSResponder*)>(originalWindowMakeFirstResponder)(
        self, selector, responder);
}
} // namespace
} // namespace safarium

namespace safarium {
namespace {
BOOL handlingSendEvent = NO;
IMP originalSendEvent = nullptr;

BOOL isHandlingSendEvent(id, SEL) { return handlingSendEvent; }
void setHandlingSendEvent(id, SEL, BOOL value) { handlingSendEvent = value; }
void sendEvent(id self, SEL selector, NSEvent* event) {
    BOOL previous = handlingSendEvent;
    handlingSendEvent = YES;
    @try {
        reinterpret_cast<void (*)(id, SEL, NSEvent*)>(originalSendEvent)(self, selector, event);
    } @finally {
        handlingSendEvent = previous;
    }
}
} // namespace

static void installNowPlayingArtworkHook();

static IMP originalDockTileSetContentView = nullptr;
static bool allowSafariumDockTileContentView = false;

static void sxDockTileSetContentView(id self, SEL selector, NSView* view) {
    // Chromium's DownloadStatusUpdater installs a custom DockTileView on the
    // first download and never removes it, forcing NSDockTile off IconServices
    // and flattening the Dock icon across Dark, Clear, and Tinted icon styles.
    // Safarium displays download progress on the Dock Downloads stack instead.
    if (view && NSApp && self == NSApp.dockTile && !allowSafariumDockTileContentView)
        return;
    if (originalDockTileSetContentView) {
        reinterpret_cast<void (*)(id, SEL, NSView*)>(originalDockTileSetContentView)(self, selector, view);
    }
}

static void installDockTileAppearanceGuard() {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (Method m = class_getInstanceMethod([NSDockTile class], @selector(setContentView:))) {
            originalDockTileSetContentView = method_getImplementation(m);
            if (originalDockTileSetContentView != reinterpret_cast<IMP>(sxDockTileSetContentView))
                method_setImplementation(m, reinterpret_cast<IMP>(sxDockTileSetContentView));
        }
    });
}

// The native Chromium Chrome-runtime window expects these application event
// hooks. SafariumEngineBridge.mm installs the same hooks before CefInitialize.
void installCefApplicationProtocolHooks() {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        [[NSUserDefaults standardUserDefaults] registerDefaults:@{
            @"NSFullScreenMenuItemEverywhere": @NO,
            @"NSWindowTilingMenuEnabled": @NO,
            @"NSDisabledDictationMenuItem": @YES,
            @"NSDisabledCharacterPaletteMenuItem": @YES,
        }];
        Class appClass = [[NSApplication sharedApplication] class];
        if (!class_getInstanceMethod(appClass, @selector(isHandlingSendEvent)))
            class_addMethod(appClass, @selector(isHandlingSendEvent), reinterpret_cast<IMP>(isHandlingSendEvent), "B@:");
        if (!class_getInstanceMethod(appClass, @selector(setHandlingSendEvent:)))
            class_addMethod(appClass, @selector(setHandlingSendEvent:), reinterpret_cast<IMP>(setHandlingSendEvent), "v@:B");
        if (!class_conformsToProtocol(appClass, @protocol(CefAppProtocol))) class_addProtocol(appClass, @protocol(CefAppProtocol));
        if (!class_conformsToProtocol(appClass, @protocol(CrAppProtocol))) class_addProtocol(appClass, @protocol(CrAppProtocol));
        if (Method method = class_getInstanceMethod(appClass, @selector(sendEvent:))) {
            originalSendEvent = method_getImplementation(method);
            if (originalSendEvent != reinterpret_cast<IMP>(sendEvent))
                method_setImplementation(method, reinterpret_cast<IMP>(sendEvent));
        }
        if (Method mfr = class_getInstanceMethod([NSWindow class], @selector(makeFirstResponder:))) {
            originalWindowMakeFirstResponder = method_getImplementation(mfr);
            if (originalWindowMakeFirstResponder != reinterpret_cast<IMP>(sxWindowMakeFirstResponder))
                method_setImplementation(mfr, reinterpret_cast<IMP>(sxWindowMakeFirstResponder));
        }
        installDockTileAppearanceGuard();
        installNowPlayingArtworkHook();
    });
}

// Match the Swift AppBrandManager. The Dock and system menu bar use the
// running application's LaunchServices record, independently of NSMenu.
static bool setRunningDisplayName(NSString* name) {
    using CurrentASN = const void* (*)();
    using SetInfo = OSStatus (*)(int32_t, const void*, CFStringRef, CFTypeRef, CFTypeRef*);
    static void* services = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
    if (!services) return false;
    static auto current = reinterpret_cast<CurrentASN>(dlsym(services, "_LSGetCurrentApplicationASN"));
    static auto setInfo = reinterpret_cast<SetInfo>(dlsym(services, "_LSSetApplicationInformationItem"));
    static auto key = static_cast<const CFStringRef*>(dlsym(services, "_kLSDisplayNameKey"));
    const void* asn = current ? current() : nullptr;
    return asn && setInfo && key && *key && setInfo(-2, asn, *key, (CFStringRef)name, nullptr) == noErr;
}

// Only update a local development build signed with the pinned identity.
// Never downgrade a certificate-signed app to an ad-hoc signature.
static NSString* brandingIdentity(NSBundle* bundle) {
    NSString* bid = bundle.bundleIdentifier;
    if (![bid isEqualToString:@"com.safarium.browser"] &&
        ![bid isEqualToString:@"com.safarium.browser.cpp"]) return nil;
    SecStaticCodeRef code = nullptr;
    if (SecStaticCodeCreateWithPath((CFURLRef)bundle.bundleURL, kSecCSDefaultFlags, &code) != errSecSuccess)
        return nil;
    CFDictionaryRef info = nullptr;
    const auto status = SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info);
    CFRelease(code);
    if (status != errSecSuccess) return nil;
    NSDictionary* signing = [(NSDictionary*)info autorelease];
    if ([signing[(NSString*)kSecCodeInfoFlags] unsignedIntValue] & kSecCodeSignatureAdhoc) return @"-";
    NSArray* certificates = signing[(NSString*)kSecCodeInfoCertificates];
    if (!certificates.count) return nil;
    NSString* file = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/SafariumBuild/signing-identity"];
    NSString* pin = [[NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:nil]
        stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if (pin.length != 40) return nil;
    NSData* leaf = [(NSData*)SecCertificateCopyData((SecCertificateRef)certificates.firstObject) autorelease];
    unsigned char digest[CC_SHA1_DIGEST_LENGTH];
    CC_SHA1(leaf.bytes, (CC_LONG)leaf.length, digest);
    NSMutableString* selector = [NSMutableString string];
    for (auto byte : digest) [selector appendFormat:@"%02X", byte];
    return [selector caseInsensitiveCompare:pin] == NSOrderedSame ? selector : nil;
}

static bool runSigningTool(NSArray<NSString*>* arguments) {
    NSTask* task = [[[NSTask alloc] init] autorelease];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/codesign"];
    task.arguments = arguments;
    if (![task launchAndReturnError:nil]) return false;
    [task waitUntilExit];
    return task.terminationStatus == 0;
}

static NSData* makeICNSData(NSImage* source) {
    if (!source || !source.isValid) return nil;
    struct Entry { const char* tag; NSInteger px; };
    static const Entry kEntries[] = {
        {"ic07", 128},
        {"ic08", 256},
        {"ic09", 512},
        {"ic10", 1024},
    };
    NSMutableData* body = [NSMutableData data];
    for (const auto& e : kEntries) {
        NSBitmapImageRep* rep = [[[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:nullptr
                          pixelsWide:e.px
                          pixelsHigh:e.px
                       bitsPerSample:8
                     samplesPerPixel:4
                            hasAlpha:YES
                            isPlanar:NO
                      colorSpaceName:NSDeviceRGBColorSpace
                         bytesPerRow:0
                        bitsPerPixel:0] autorelease];
        if (!rep) return nil;
        const CGFloat pt = (CGFloat)e.px;
        rep.size = NSMakeSize(pt, pt);
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext* ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
        if (ctx) {
            [NSGraphicsContext setCurrentContext:ctx];
            ctx.imageInterpolation = NSImageInterpolationHigh;
            [source drawInRect:NSMakeRect(0, 0, pt, pt)
                      fromRect:NSZeroRect
                     operation:NSCompositingOperationCopy
                      fraction:1.0];
            [ctx flushGraphics];
        }
        [NSGraphicsContext restoreGraphicsState];
        NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        if (!png) return nil;
        [body appendBytes:e.tag length:4];
        uint32_t chunkLen = CFSwapInt32HostToBig((uint32_t)(8 + png.length));
        [body appendBytes:&chunkLen length:4];
        [body appendData:png];
    }
    NSMutableData* out = [NSMutableData dataWithBytes:"icns" length:4];
    uint32_t totalLen = CFSwapInt32HostToBig((uint32_t)(8 + body.length));
    [out appendBytes:&totalLen length:4];
    [out appendData:body];
    return out;
}

static bool runTool(NSString* launchPath, NSArray<NSString*>* arguments) {
    NSTask* task = [[[NSTask alloc] init] autorelease];
    task.executableURL = [NSURL fileURLWithPath:launchPath];
    task.arguments = arguments;
    task.standardOutput = [NSPipe pipe];
    task.standardError = [NSPipe pipe];
    if (![task launchAndReturnError:nil]) return false;
    [task waitUntilExit];
    return task.terminationStatus == 0;
}

static bool updateDockPersistentLabel(NSString* bundleID, NSString* desiredLabel) {
    CFStringRef domain = CFSTR("com.apple.dock");
    CFStringRef key = CFSTR("persistent-apps");
    CFPreferencesAppSynchronize(domain);
    CFPropertyListRef raw = CFPreferencesCopyAppValue(key, domain);
    if (!raw || CFGetTypeID(raw) != CFArrayGetTypeID()) {
        if (raw) CFRelease(raw);
        return false;
    }
    NSArray* array = (NSArray*)raw;
    NSMutableArray* updated = [NSMutableArray arrayWithCapacity:array.count];
    bool changed = false;
    for (id item in array) {
        if (![item isKindOfClass:NSDictionary.class]) {
            [updated addObject:item];
            continue;
        }
        NSMutableDictionary* entry = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary*)item];
        NSDictionary* tdRaw = entry[@"tile-data"];
        if ([tdRaw isKindOfClass:NSDictionary.class] &&
            [tdRaw[@"bundle-identifier"] isEqualToString:bundleID] &&
            ![tdRaw[@"file-label"] isEqualToString:desiredLabel]) {
            NSMutableDictionary* td = [NSMutableDictionary dictionaryWithDictionary:tdRaw];
            td[@"file-label"] = desiredLabel;
            entry[@"tile-data"] = td;
            changed = true;
        }
        [updated addObject:entry];
    }
    CFRelease(raw);
    if (!changed) return false;
    CFPreferencesSetAppValue(key, (CFPropertyListRef)updated, domain);
    CFPreferencesAppSynchronize(domain);
    return true;
}

// The staged stock catalog contains Safari's actual layered renditions.
// Keep AppKit's normal application icon path when they are available, so
// IconServices (not a flattened NSImage) applies the Dock appearance.
static NSString* stagedStockIconName(NSBundle* bundle) {
    NSURL* resources = bundle.resourceURL;
    if (!resources) return nil;
    NSURL* catalog = [resources URLByAppendingPathComponent:@"SafariAppIcon.car"];
    if (![NSFileManager.defaultManager fileExistsAtPath:catalog.path]) return nil;
    NSURL* marker = [resources URLByAppendingPathComponent:@"SafariAppIconName.txt"];
    NSString* name = [NSString stringWithContentsOfURL:marker encoding:NSUTF8StringEncoding error:nil];
    name = [name stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    return name.length ? name : nil;
}

static void syncDockBranding(NSString* name, bool stockIcon, NSData* stockICNS, NSImage* liveIcon) {
    NSBundle* bundle = NSBundle.mainBundle;
    NSString* identity = brandingIdentity(bundle);
    if (!identity) return;
    NSFileManager* fm = NSFileManager.defaultManager;
    NSString* bundlePath = bundle.bundlePath;
    NSURL* contentsURL = [bundle.bundleURL URLByAppendingPathComponent:@"Contents" isDirectory:YES];
    NSURL* resourcesURL = [contentsURL URLByAppendingPathComponent:@"Resources" isDirectory:YES];
    NSURL* rootStringsURL = [resourcesURL URLByAppendingPathComponent:@"InfoPlist.strings"];
    NSURL* infoStringsURL = [resourcesURL URLByAppendingPathComponent:@"en.lproj/InfoPlist.strings"];
    NSURL* stockIconURL = [resourcesURL URLByAppendingPathComponent:@"SafariAppIcon.icns"];
    NSURL* stagedCatalogURL = [resourcesURL URLByAppendingPathComponent:@"SafariAppIcon.car"];
    NSURL* activeCatalogURL = [resourcesURL URLByAppendingPathComponent:@"Assets.car"];
    NSURL* infoPlistURL = [contentsURL URLByAppendingPathComponent:@"Info.plist"];

    if (!runSigningTool(@[@"--verify", @"--strict", bundlePath])) return;
    bool changed = false;
    NSString* nativeName = stockIcon ? stagedStockIconName(bundle) : nil;
    NSData* stagedCatalog = [NSData dataWithContentsOfURL:stagedCatalogURL];
    NSData* prevCatalog = [NSData dataWithContentsOfURL:activeCatalogURL];
    NSData* prevStockICNS = [NSData dataWithContentsOfURL:stockIconURL];
    bool catalogChanged = false;
    if (nativeName && stagedCatalog.length && ![prevCatalog isEqual:stagedCatalog]) {
        if (![stagedCatalog writeToURL:activeCatalogURL atomically:YES]) return;
        catalogChanged = changed = true;
    } else if (!stockIcon && stagedCatalog.length && [prevCatalog isEqual:stagedCatalog]) {
        if (![fm removeItemAtURL:activeCatalogURL error:nil]) return;
        catalogChanged = changed = true;
    }

    // 1. Update both Resources/InfoPlist.strings and en.lproj/InfoPlist.strings with CFBundleName only.
    //    On macOS 27, unpinned Dock tiles resolve localizedShortNames from InfoPlist.strings
    //    only when CFBundleDisplayName and CFBundleDevelopmentRegion are omitted from Info.plist.
    NSString* desiredStr = [NSString stringWithFormat:@"\"CFBundleName\" = \"%@\";\n", name];
    NSData* desiredStrings = [desiredStr dataUsingEncoding:NSUTF8StringEncoding];
    NSData* prevRootStrings = [NSData dataWithContentsOfURL:rootStringsURL];
    if (!prevRootStrings || ![desiredStrings isEqual:prevRootStrings]) {
        if ([desiredStrings writeToURL:rootStringsURL atomically:YES]) changed = true;
    }
    NSData* prevStrings = [NSData dataWithContentsOfURL:infoStringsURL];
    if (![desiredStrings isEqual:prevStrings]) {
        if ([desiredStrings writeToURL:infoStringsURL atomically:YES]) changed = true;
    }

    // The .icns is a legacy fallback only. Never overwrite the original
    // staged Safari fallback with a rasterized live icon in native mode.
    if (stockIcon && !nativeName && stockICNS.length > 0 &&
        ![prevStockICNS isEqual:stockICNS]) {
        if ([stockICNS writeToURL:stockIconURL atomically:YES]) changed = true;
    }
    NSString* desiredIconFile = stockIcon && [fm fileExistsAtPath:stockIconURL.path] ? @"SafariAppIcon" : @"AppIcon";

    // 3. Sync CFBundleIconFile, CFBundleName, LSHasLocalizedDisplayName, and CFBundleLocalizations.
    //    Remove CFBundleDisplayName and CFBundleDevelopmentRegion so LaunchServices populates
    //    localizedShortNames["en"] and Dock displays the chosen name for unpinned running tiles.
    NSData* prevPlist = [NSData dataWithContentsOfURL:infoPlistURL];
    if (prevPlist) {
        NSMutableDictionary* plist = [NSPropertyListSerialization
            propertyListWithData:prevPlist
                         options:NSPropertyListMutableContainersAndLeaves
                          format:nullptr
                           error:nil];
        if (plist) {
            NSString* curIcon = plist[@"CFBundleIconFile"];
            NSString* curNativeIcon = plist[@"CFBundleIconName"];
            const bool nativeIconChanged = nativeName ? ![curNativeIcon isEqualToString:nativeName] : curNativeIcon != nil;
            NSString* curName = plist[@"CFBundleName"];
            NSString* curDisplay = plist[@"CFBundleDisplayName"];
            NSString* curDevRegion = plist[@"CFBundleDevelopmentRegion"];
            NSNumber* curLocalized = plist[@"LSHasLocalizedDisplayName"];
            NSArray* curLocs = plist[@"CFBundleLocalizations"];
            const bool hasEnLoc = [curLocs isKindOfClass:NSArray.class] && [curLocs containsObject:@"en"];
            if (nativeIconChanged || ![curIcon isEqualToString:desiredIconFile] ||
                ![curName isEqualToString:@"Safarium"] ||
                curDisplay != nil ||
                curDevRegion != nil ||
                !curLocalized.boolValue ||
                !hasEnLoc) {
                plist[@"CFBundleIconFile"] = desiredIconFile;
                if (nativeName) plist[@"CFBundleIconName"] = nativeName;
                else [plist removeObjectForKey:@"CFBundleIconName"];
                plist[@"CFBundleName"] = @"Safarium";
                [plist removeObjectForKey:@"CFBundleDisplayName"];
                [plist removeObjectForKey:@"CFBundleDevelopmentRegion"];
                plist[@"LSHasLocalizedDisplayName"] = @YES;
                plist[@"CFBundleLocalizations"] = @[@"en"];
                NSData* outPlist = [NSPropertyListSerialization
                    dataWithPropertyList:plist
                                  format:NSPropertyListXMLFormat_v1_0
                                 options:0
                                   error:nil];
                if (outPlist && [outPlist writeToURL:infoPlistURL atomically:YES]) changed = true;
            }
        }
    }

    // 4. Remove any legacy Icon\r custom icon detritus.
    NSURL* legacyIconURL = [bundle.bundleURL URLByAppendingPathComponent:@"Icon\r"];
    if ([fm fileExistsAtPath:legacyIconURL.path]) {
        [fm removeItemAtURL:legacyIconURL error:nil];
        runTool(@"/usr/bin/xattr", @[@"-d", @"com.apple.FinderInfo", bundlePath]);
        changed = true;
    }

    if (changed) {
        NSArray* verify = @[@"--verify", @"--strict", bundlePath];
        NSArray* sign = @[@"--force", @"--sign", identity, @"--preserve-metadata=entitlements,flags,requirements", bundlePath];
        if (!runSigningTool(sign) || !runSigningTool(verify)) {
            if (prevRootStrings) [prevRootStrings writeToURL:rootStringsURL atomically:YES];
            if (prevStrings) [prevStrings writeToURL:infoStringsURL atomically:YES];
            if (prevPlist) [prevPlist writeToURL:infoPlistURL atomically:YES];
            if (catalogChanged) {
                if (prevCatalog) [prevCatalog writeToURL:activeCatalogURL atomically:YES];
                else [fm removeItemAtURL:activeCatalogURL error:nil];
            }
            if (prevStockICNS) [prevStockICNS writeToURL:stockIconURL atomically:YES];
            else [fm removeItemAtURL:stockIconURL error:nil];
            runSigningTool(sign);
            NSLog(@"Could not re-sign bundle after updating Dock branding");
            return;
        }
        [fm setAttributes:@{NSFileModificationDate: NSDate.date} ofItemAtPath:bundlePath error:nil];
        runTool(@"/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister",
                @[@"-f", bundlePath]);
    }

    // 5. Sync pinned Dock tile label if pinned (matching Swift AppIconManager).
    const bool dockLabelChanged = updateDockPersistentLabel(bundle.bundleIdentifier ?: @"com.safarium.browser", name);
    if (!changed && !dockLabelChanged) return;

    NSImage* retainedIcon = [liveIcon retain];
    NSString* retainedName = [name retain];
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSWorkspace.sharedWorkspace noteFileSystemChanged:bundlePath];
        [NSProcessInfo processInfo].processName = retainedName;
        setRunningDisplayName(retainedName);
        NSApp.applicationIconImage = retainedIcon;
        if (!retainedIcon) NSApp.dockTile.contentView = nil;
        [NSApp.dockTile display];
        [retainedIcon release];
        [retainedName release];
    });
}

static NSImage* rasterizeAppIcon(NSImage* source, NSAppearance* appearance) {
    if (!source || !source.isValid) return nil;
    const NSInteger pixelSize = 1024;
    const CGFloat pointSize = 512.0;
    NSBitmapImageRep* rep = [[[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:nullptr
                      pixelsWide:pixelSize
                      pixelsHigh:pixelSize
                   bitsPerSample:8
                 samplesPerPixel:4
                        hasAlpha:YES
                        isPlanar:NO
                  colorSpaceName:NSDeviceRGBColorSpace
                     bytesPerRow:0
                    bitsPerPixel:0] autorelease];
    if (!rep) return nil;
    rep.size = NSMakeSize(pointSize, pointSize);
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext* ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
    if (ctx) {
        [NSGraphicsContext setCurrentContext:ctx];
        ctx.imageInterpolation = NSImageInterpolationHigh;
        void (^drawBlock)(void) = ^{
            [source drawInRect:NSMakeRect(0, 0, pointSize, pointSize)
                      fromRect:NSZeroRect
                     operation:NSCompositingOperationCopy
                      fraction:1.0];
        };
        if (appearance) {
            [appearance performAsCurrentDrawingAppearance:drawBlock];
        } else {
            drawBlock();
        }
        [ctx flushGraphics];
    }
    [NSGraphicsContext restoreGraphicsState];
    NSImage* rendered = [[[NSImage alloc] initWithSize:NSMakeSize(pointSize, pointSize)] autorelease];
    [rendered addRepresentation:rep];
    return rendered;
}

static NSImage* resolveStockSafariIcon() {
    NSWorkspace* workspace = [NSWorkspace sharedWorkspace];
    NSMutableArray<NSURL*>* candidates = [NSMutableArray array];
    if (NSURL* byId = [workspace URLForApplicationWithBundleIdentifier:@"com.apple.Safari"])
        [candidates addObject:byId];
    [candidates addObject:[NSURL fileURLWithPath:@"/System/Cryptexes/App/System/Applications/Safari.app"]];
    [candidates addObject:[NSURL fileURLWithPath:@"/Applications/Safari.app"]];
    NSFileManager* fm = NSFileManager.defaultManager;
    for (NSURL* rawUrl in candidates) {
        // Resolve symlinks first (/Applications/Safari.app points to the Cryptex bundle);
        // otherwise NSWorkspace.iconForFile: may return a degraded or alias-badged icon.
        NSURL* resolved = [rawUrl URLByResolvingSymlinksInPath];
        NSString* resolvedPath = resolved.path;
        if (!resolvedPath.length || ![fm fileExistsAtPath:resolvedPath]) continue;
        NSImage* icon = [workspace iconForFile:resolvedPath];
        if (!icon || !icon.isValid) continue;
        if (NSImage* rasterized = rasterizeAppIcon(icon, NSApp.effectiveAppearance))
            return rasterized;
        NSImage* copy = [[icon copy] autorelease];
        copy.size = NSMakeSize(512, 512);
        return copy;
    }
    return nil;
}

static IMP originalSetNowPlayingInfo = nullptr;
static NSString* nowPlayingArtworkKey = nil;
static Class nowPlayingArtworkClass = Nil;
static id nowPlayingFallbackArtwork = nil;
static NSImage* nowPlayingFallbackImage = nil;
static bool nowPlayingUseStockIcon = false;
static bool lastNowPlayingUsedFallback = false;

static NSImage* renderSquareNowPlayingIcon(NSImage* source) {
    if (!source || !source.isValid) return nil;
    const NSSize srcSize = source.size;
    if (srcSize.width < 16.0 || srcSize.height < 16.0) return nil;
    const NSInteger pixelSize = 512;
    const CGFloat pointSize = 256.0;
    NSBitmapImageRep* rep = [[[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:nullptr
                      pixelsWide:pixelSize
                      pixelsHigh:pixelSize
                   bitsPerSample:8
                 samplesPerPixel:4
                        hasAlpha:YES
                        isPlanar:NO
                  colorSpaceName:NSDeviceRGBColorSpace
                     bytesPerRow:0
                    bitsPerPixel:0] autorelease];
    if (!rep) return nil;
    rep.size = NSMakeSize(pointSize, pointSize);
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext* ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
    if (ctx) {
        [NSGraphicsContext setCurrentContext:ctx];
        ctx.imageInterpolation = NSImageInterpolationHigh;
        [[NSColor whiteColor] setFill];
        NSRectFill(NSMakeRect(0, 0, pointSize, pointSize));
        // macOS app icons sit inside a ~10.5% transparent outer margin; crop to
        // the opaque squircle face so Now Playing pills show a full-bleed icon.
        const CGFloat marginX = srcSize.width * 0.105;
        const CGFloat marginY = srcSize.height * 0.105;
        const NSRect crop = NSMakeRect(marginX, marginY, srcSize.width - marginX * 2.0, srcSize.height - marginY * 2.0);
        [source drawInRect:NSMakeRect(0, 0, pointSize, pointSize)
                  fromRect:crop
                 operation:NSCompositingOperationSourceOver
                  fraction:1.0];
        [ctx flushGraphics];
    }
    [NSGraphicsContext restoreGraphicsState];
    NSImage* rendered = [[[NSImage alloc] initWithSize:NSMakeSize(pointSize, pointSize)] autorelease];
    [rendered addRepresentation:rep];
    return rendered;
}

static NSImage* loadBundledSafariumIcon() {
    NSBundle* bundle = [NSBundle mainBundle];
    NSFileManager* fm = [NSFileManager defaultManager];
    NSURL* urls[2] = {
        [bundle URLForResource:@"AppIcon" withExtension:@"icns"],
        [bundle URLForResource:@"AppIcon" withExtension:@"icns" subdirectory:@"Assets"],
    };
    for (NSURL* url : urls) {
        if (url && url.path.length && [fm fileExistsAtPath:url.path]) {
            NSImage* img = [[[NSImage alloc] initWithContentsOfURL:url] autorelease];
            if (img && img.isValid) return img;
        }
    }
    if (NSApp && NSApp.applicationIconImage && NSApp.applicationIconImage.isValid)
        return NSApp.applicationIconImage;
    return nil;
}

static NSImage* currentNowPlayingFallbackImage() {
    if (nowPlayingFallbackImage) return nowPlayingFallbackImage;
    NSImage* source = nil;
    if (nowPlayingUseStockIcon) {
        source = resolveStockSafariIcon();
    } else {
        source = loadBundledSafariumIcon();
    }
    if (!source) source = resolveStockSafariIcon();
    NSImage* rendered = renderSquareNowPlayingIcon(source);
    if (rendered) nowPlayingFallbackImage = [rendered retain];
    return nowPlayingFallbackImage;
}

static id currentNowPlayingFallbackArtwork(bool forceFresh) {
    if (!nowPlayingArtworkClass) return nil;
    if (forceFresh) {
        [nowPlayingFallbackArtwork release];
        nowPlayingFallbackArtwork = nil;
        [nowPlayingFallbackImage release];
        nowPlayingFallbackImage = nil;
    }
    if (nowPlayingFallbackArtwork) return nowPlayingFallbackArtwork;
    if (!currentNowPlayingFallbackImage()) return nil;
    NSImage* (^handler)(CGSize) = ^NSImage*(CGSize) {
        return currentNowPlayingFallbackImage();
    };
    SEL initSel = @selector(initWithBoundsSize:requestHandler:);
    if (![nowPlayingArtworkClass instancesRespondToSelector:initSel]) return nil;
    using InitFn = id (*)(id, SEL, CGSize, NSImage* (^)(CGSize));
    nowPlayingFallbackArtwork = reinterpret_cast<InitFn>(objc_msgSend)(
        [nowPlayingArtworkClass alloc], initSel, CGSizeMake(256.0, 256.0), handler);
    return nowPlayingFallbackArtwork;
}

static bool isChromiumDefaultMediaArtwork(NSImage* image) {
    if (!image || !image.isValid) return false;
    constexpr NSInteger kSize = 64;
    NSBitmapImageRep* rep = [[[NSBitmapImageRep alloc]
        initWithBitmapDataPlanes:nullptr
                      pixelsWide:kSize
                      pixelsHigh:kSize
                   bitsPerSample:8
                 samplesPerPixel:4
                        hasAlpha:YES
                        isPlanar:NO
                  colorSpaceName:NSDeviceRGBColorSpace
                     bytesPerRow:0
                    bitsPerPixel:0] autorelease];
    if (!rep) return false;
    rep.size = NSMakeSize(kSize, kSize);
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext* ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
    if (!ctx) {
        [NSGraphicsContext restoreGraphicsState];
        return false;
    }
    [NSGraphicsContext setCurrentContext:ctx];
    ctx.imageInterpolation = NSImageInterpolationHigh;
    [[NSColor clearColor] setFill];
    NSRectFill(NSMakeRect(0, 0, kSize, kSize));
    [image drawInRect:NSMakeRect(0, 0, kSize, kSize)
             fromRect:NSZeroRect
            operation:NSCompositingOperationCopy
             fraction:1.0];
    [ctx flushGraphics];
    [NSGraphicsContext restoreGraphicsState];

    struct RGBA { int r, g, b, a; };
    auto sample = [&](int x, int y) -> RGBA {
        NSColor* c = [[rep colorAtX:x y:y] colorUsingColorSpace:[NSColorSpace deviceRGBColorSpace]];
        if (!c) return {0, 0, 0, 0};
        return {
            static_cast<int>(std::lround(c.redComponent * 255.0)),
            static_cast<int>(std::lround(c.greenComponent * 255.0)),
            static_cast<int>(std::lround(c.blueComponent * 255.0)),
            static_cast<int>(std::lround(c.alphaComponent * 255.0)),
        };
    };
    auto isBlankCorner = [](RGBA p) {
        return p.a < 32 || (p.r > 238 && p.g > 238 && p.b > 238);
    };
    auto isWhiteRing = [](RGBA p) {
        return p.a > 210 && p.r > 220 && p.g > 220 && p.b > 220;
    };
    // Verify the exact Chromium product logo geometry and 4-shade blue palette:
    // transparent/white corners, #1A73E8 center, white inner ring, and
    // #1967D2 top / #669DF6 bottom-left / #AECBFA right sectors.
    if (!isBlankCorner(sample(1, 1)) || !isBlankCorner(sample(62, 1)) ||
        !isBlankCorner(sample(1, 62)) || !isBlankCorner(sample(62, 62)))
        return false;
    const RGBA center = sample(32, 32);
    if (center.a < 210 || center.r > 70 || center.b < center.r + 140 || center.b < center.g + 65)
        return false;
    if (!isWhiteRing(sample(32, 18)) || !isWhiteRing(sample(32, 46)) ||
        !isWhiteRing(sample(18, 32)) || !isWhiteRing(sample(46, 32)))
        return false;
    const RGBA top = sample(32, 9);
    const RGBA bottomLeft = sample(13, 42);
    const RGBA right = sample(52, 32);
    if (top.a < 210 || top.r > 70 || top.b < top.r + 130 || top.b < top.g + 60) return false;
    if (bottomLeft.a < 210 || bottomLeft.r < 55 || bottomLeft.r > 150 ||
        bottomLeft.b < bottomLeft.r + 95 || bottomLeft.b < bottomLeft.g + 50) return false;
    if (right.a < 210 || right.r < 135 || right.r > 220 || right.g < 165 ||
        right.b < right.r + 40 || right.b < right.g + 20) return false;
    return true;
}

static NSDictionary* sanitizeNowPlayingInfo(NSDictionary* info, bool* usedFallbackOut) {
    if (usedFallbackOut) *usedFallbackOut = false;
    if (!info || !nowPlayingArtworkKey) return info;
    id artwork = info[nowPlayingArtworkKey];
    if (!artwork) return info;
    if (artwork == nowPlayingFallbackArtwork) {
        if (usedFallbackOut) *usedFallbackOut = true;
        return info;
    }
    if (![artwork respondsToSelector:@selector(imageWithSize:)]) return info;
    using ImageWithSizeFn = NSImage* (*)(id, SEL, CGSize);
    NSImage* img = reinterpret_cast<ImageWithSizeFn>(objc_msgSend)(
        artwork, @selector(imageWithSize:), CGSizeMake(64.0, 64.0));
    if (!isChromiumDefaultMediaArtwork(img)) return info;
    id replacement = currentNowPlayingFallbackArtwork(false);
    if (!replacement) return info;
    NSMutableDictionary* updated = [[info mutableCopy] autorelease];
    updated[nowPlayingArtworkKey] = replacement;
    if (usedFallbackOut) *usedFallbackOut = true;
    return updated;
}

static void sxSetNowPlayingInfo(id self, SEL selector, NSDictionary* info) {
    bool usedFallback = false;
    NSDictionary* sanitized = sanitizeNowPlayingInfo(info, &usedFallback);
    lastNowPlayingUsedFallback = usedFallback;
    reinterpret_cast<void (*)(id, SEL, NSDictionary*)>(originalSetNowPlayingInfo)(self, selector, sanitized);
}

static void installNowPlayingArtworkHook() {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void* mp = dlopen("/System/Library/Frameworks/MediaPlayer.framework/MediaPlayer", RTLD_LAZY);
        if (!mp) return;
        Class centerClass = NSClassFromString(@"MPNowPlayingInfoCenter");
        nowPlayingArtworkClass = NSClassFromString(@"MPMediaItemArtwork");
        if (auto* keyPtr = static_cast<NSString* const*>(dlsym(mp, "MPMediaItemPropertyArtwork")))
            nowPlayingArtworkKey = [*keyPtr retain];
        if (!nowPlayingArtworkKey) nowPlayingArtworkKey = @"artwork";
        if (!centerClass || !nowPlayingArtworkClass) return;
        if (Method m = class_getInstanceMethod(centerClass, @selector(setNowPlayingInfo:))) {
            originalSetNowPlayingInfo = method_getImplementation(m);
            if (originalSetNowPlayingInfo != reinterpret_cast<IMP>(sxSetNowPlayingInfo))
                method_setImplementation(m, reinterpret_cast<IMP>(sxSetNowPlayingInfo));
        }
    });
}

static void refreshActiveNowPlayingFallbackArtwork() {
    if (!lastNowPlayingUsedFallback || !nowPlayingArtworkKey) return;
    Class centerClass = NSClassFromString(@"MPNowPlayingInfoCenter");
    if (!centerClass || ![centerClass respondsToSelector:@selector(defaultCenter)]) return;
    id center = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(centerClass, @selector(defaultCenter));
    if (!center || ![center respondsToSelector:@selector(nowPlayingInfo)]) return;
    NSDictionary* current = reinterpret_cast<NSDictionary* (*)(id, SEL)>(objc_msgSend)(
        center, @selector(nowPlayingInfo));
    if (!current) return;
    id replacement = currentNowPlayingFallbackArtwork(true);
    if (!replacement) return;
    NSMutableDictionary* updated = [[current mutableCopy] autorelease];
    updated[nowPlayingArtworkKey] = replacement;
    reinterpret_cast<void (*)(id, SEL, NSDictionary*)>(objc_msgSend)(
        center, @selector(setNowPlayingInfo:), updated);
}

void applyMacAppAppearance(const std::string& name, bool stockIcon) {
    @autoreleasepool {
        installDockTileAppearanceGuard();
        NSString* displayName = [[NSString stringWithUTF8String:name.c_str()] retain];
        [NSProcessInfo processInfo].processName = displayName;
        if (!setRunningDisplayName(displayName))
            NSLog(@"LaunchServices could not update the running application name");
        // A native catalog is used directly by the OS. A runtime image or
        // custom Dock tile would flatten the layered icon and prevent the
        // dark, clear, and tinted appearances from switching.
        const char* profileDir = std::getenv("SAFARIUM_PROFILE_DIR");
        NSString* nativeName = stockIcon ? stagedStockIconName(NSBundle.mainBundle) : nil;
        const bool isolated = profileDir && *profileDir;
        const bool nativeActive = nativeName &&
            (!isolated || [[NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleIconName"] isEqual:nativeName]);
        NSImage* icon = stockIcon && !nativeActive ? resolveStockSafariIcon() : nil;
        if (stockIcon && icon) {
            NSApp.applicationIconImage = icon;
            const NSSize tileSize = NSApp.dockTile.size;
            NSImageView* imageView = [NSApp.dockTile.contentView isKindOfClass:NSImageView.class]
                ? (NSImageView*)NSApp.dockTile.contentView
                : nil;
            if (imageView) {
                imageView.frame = NSMakeRect(0, 0, tileSize.width, tileSize.height);
            } else {
                imageView = [[[NSImageView alloc] initWithFrame:NSMakeRect(0, 0, tileSize.width, tileSize.height)] autorelease];
                imageView.imageScaling = NSImageScaleProportionallyUpOrDown;
                imageView.imageAlignment = NSImageAlignCenter;
                allowSafariumDockTileContentView = true;
                NSApp.dockTile.contentView = imageView;
                allowSafariumDockTileContentView = false;
            }
            imageView.image = icon;
            [NSApp.dockTile display];
        } else {
            NSApp.dockTile.contentView = nil;
            NSApp.applicationIconImage = nil;
            [NSApp.dockTile display];
        }
        nowPlayingUseStockIcon = stockIcon;
        [nowPlayingFallbackImage release];
        nowPlayingFallbackImage = nil;
        [nowPlayingFallbackArtwork release];
        nowPlayingFallbackArtwork = nil;
        refreshActiveNowPlayingFallbackArtwork();
        // Isolated profiles can style their own running instance, but must not
        // re-sign the shared bundle or rename the user's pinned Dock tile.
        if (isolated) {
            [displayName release];
            return;
        }
        NSData* stockICNS = (stockIcon && icon) ? [makeICNSData(icon) retain] : nil;
        NSImage* retainedIcon = [icon retain];
        static dispatch_queue_t queue = dispatch_queue_create("browser.dock-name", DISPATCH_QUEUE_SERIAL);
        dispatch_async(queue, ^{
            @autoreleasepool {
                syncDockBranding(displayName, stockIcon, stockICNS, retainedIcon);
            }
            [displayName release];
            [stockICNS release];
            [retainedIcon release];
        });
    }
}

void showNativeLookUp(const std::string& text, float x, float y) {
    safarium::macShowLookUp(0, text, 0.f, 0.f, 0.f, 0.f, x, y);
}

bool transcodeMacImageFileToPNG(const std::string& path, std::vector<uint8_t>& outPng) {
    outPng.clear();
    if (path.empty()) return false;
    @autoreleasepool {
        NSString* nsPath = [NSString stringWithUTF8String:path.c_str()];
        if (!nsPath.length) return false;
        NSURL* fileURL = [NSURL fileURLWithPath:nsPath];
        CGImageSourceRef source = CGImageSourceCreateWithURL((__bridge CFURLRef)fileURL, nullptr);
        if (!source) return false;
        CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
        CFRelease(source);
        if (!image) return false;
        NSMutableData* data = [NSMutableData data];
        CGImageDestinationRef dest = CGImageDestinationCreateWithData(
            (__bridge CFMutableDataRef)data, CFSTR("public.png"), 1, nullptr);
        if (!dest) {
            CGImageRelease(image);
            return false;
        }
        CGImageDestinationAddImage(dest, image, nullptr);
        const BOOL ok = CGImageDestinationFinalize(dest);
        CFRelease(dest);
        CGImageRelease(image);
        if (!ok || data.length == 0) return false;
        const auto* bytes = static_cast<const uint8_t*>(data.bytes);
        outPng.assign(bytes, bytes + data.length);
        return true;
    }
}

namespace {
id<MTLDevice> sharedCefMetalDevice() {
    if (void* h = lg::sharedMetalDeviceHandle())
        return (__bridge id<MTLDevice>)h;
    static id<MTLDevice> device = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        device = MTLCreateSystemDefaultDevice();
    });
    return device;
}

id<MTLCommandQueue> sharedCefMetalQueue(bool* outOnRendererQueue = nullptr) {
    if (void* q = lg::sharedMetalCommandQueueHandle()) {
        if (outOnRendererQueue) *outOnRendererQueue = true;
        return (__bridge id<MTLCommandQueue>)q;
    }
    if (outOnRendererQueue) *outOnRendererQueue = false;
    static id<MTLCommandQueue> queue = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (id<MTLDevice> dev = sharedCefMetalDevice())
            queue = [dev newCommandQueue];
    });
    return queue;
}

static inline void swapBgraRowToRgba(const uint8_t* src, uint8_t* dst, int width) {
    int x = 0;
#if defined(__aarch64__)
    for (; x + 16 <= width; x += 16) {
        uint8x16x4_t px = vld4q_u8(src + size_t(x) * 4u);
        const uint8x16_t b = px.val[0];
        px.val[0] = px.val[2];
        px.val[2] = b;
        vst4q_u8(dst + size_t(x) * 4u, px);
    }
#endif
    const auto* s32 = reinterpret_cast<const uint32_t*>(src);
    auto* d32 = reinterpret_cast<uint32_t*>(dst);
    for (; x < width; ++x) {
        const uint32_t v = s32[x];
        d32[x] = (v & 0xFF00FF00u) | ((v & 0x00FF0000u) >> 16) | ((v & 0x000000FFu) << 16);
    }
}

class MacIOSurfaceFrame final : public lg::NativeImageSurface {
public:
    std::shared_ptr<const std::vector<uint8_t>> navigationData;
    CefCaptureViewport captureViewport;
    IOSurfaceRef surface = nullptr;
    id<MTLTexture> texture = nil;
    mutable std::mutex blitMu;
    mutable id<MTLCommandBuffer> pendingBlit = nil;
    mutable IOSurfaceRef pendingSrc = nullptr;
    bool onRendererQueue = false;
    int width = 0;
    int height = 0;
    size_t bytesPerRow = 0;

    MacIOSurfaceFrame(IOSurfaceRef s, id<MTLTexture> t, int w, int h, size_t bpr, bool sharedQueue)
        : surface(s), texture(t), onRendererQueue(sharedQueue), width(w), height(h), bytesPerRow(bpr) {
        if (surface) CFRetain(surface);
        if (texture) [texture retain];
    }
    ~MacIOSurfaceFrame() override {
        waitReady();
        if (texture) { [texture release]; texture = nil; }
        if (surface) { CFRelease(surface); surface = nullptr; }
    }

    void releasePendingSrcLocked() const {
        if (pendingSrc) {
            IOSurfaceDecrementUseCount(pendingSrc);
            CFRelease(pendingSrc);
            pendingSrc = nullptr;
        }
    }

    void setPendingBlit(id<MTLCommandBuffer> cb, IOSurfaceRef srcSurf, bool sharedQueue) {
        id<MTLCommandBuffer> oldCb = nil;
        {
            std::lock_guard<std::mutex> lk(blitMu);
            onRendererQueue = sharedQueue;
            oldCb = pendingBlit;
            pendingBlit = cb ? [cb retain] : nil;
            releasePendingSrcLocked();
            if (cb && srcSurf) {
                CFRetain(srcSurf);
                IOSurfaceIncrementUseCount(srcSurf);
                pendingSrc = srcSurf;
            }
        }
        if (oldCb) {
            if (!sharedQueue && oldCb.status < MTLCommandBufferStatusCompleted)
                [oldCb waitUntilCompleted];
            [oldCb release];
        }
    }

    void onBlitCompleted(id<MTLCommandBuffer> completedCb) const {
        id<MTLCommandBuffer> toRelease = nil;
        {
            std::lock_guard<std::mutex> lk(blitMu);
            if (pendingBlit == completedCb) {
                toRelease = pendingBlit;
                pendingBlit = nil;
                releasePendingSrcLocked();
            }
        }
        if (toRelease) [toRelease release];
    }

    bool isBlitComplete() const {
        id<MTLCommandBuffer> toRelease = nil;
        bool done = false;
        {
            std::lock_guard<std::mutex> lk(blitMu);
            if (!pendingBlit) {
                releasePendingSrcLocked();
                return true;
            }
            if (pendingBlit.status >= MTLCommandBufferStatusCompleted) {
                toRelease = pendingBlit;
                pendingBlit = nil;
                releasePendingSrcLocked();
                done = true;
            }
        }
        if (toRelease) [toRelease release];
        return done;
    }

    bool serializedOnRendererQueue() const override { return onRendererQueue; }

    void waitReady() const override {
        id<MTLCommandBuffer> cb = nil;
        {
            std::lock_guard<std::mutex> lk(blitMu);
            releasePendingSrcLocked();
            if (!pendingBlit) return;
            cb = pendingBlit;
            pendingBlit = nil;
        }
        if (cb.status < MTLCommandBufferStatusCompleted)
            [cb waitUntilCompleted];
        [cb release];
    }

    // While the GPU blit into `surface` is still queued behind the renderer on
    // the shared MTLCommandQueue, Chromium's already-rendered `pendingSrc`
    // IOSurface remains pinned in unified memory and can be read directly on
    // the CPU without stalling the main thread on `[cb waitUntilCompleted]`.
    IOSurfaceRef acquireCpuReadSurface(bool& outBorrowedSrc) const {
        outBorrowedSrc = false;
        id<MTLCommandBuffer> completedCb = nil;
        IOSurfaceRef fastSrc = nullptr;
        bool needWait = false;
        {
            std::lock_guard<std::mutex> lk(blitMu);
            if (pendingBlit) {
                if (pendingBlit.status >= MTLCommandBufferStatusCompleted) {
                    completedCb = pendingBlit;
                    pendingBlit = nil;
                    releasePendingSrcLocked();
                } else if (pendingSrc) {
                    CFRetain(pendingSrc);
                    IOSurfaceIncrementUseCount(pendingSrc);
                    fastSrc = pendingSrc;
                } else {
                    needWait = true;
                }
            }
        }
        if (completedCb) [completedCb release];
        if (fastSrc) {
            outBorrowedSrc = true;
            return fastSrc;
        }
        if (needWait) waitReady();
        return surface;
    }

    static void releaseCpuReadSurface(IOSurfaceRef surf, bool borrowedSrc) {
        if (borrowedSrc && surf) {
            IOSurfaceDecrementUseCount(surf);
            CFRelease(surf);
        }
    }

    void* metalTexture() const override { return (void*)texture; }
    void* nativeHandle() const override { return (void*)surface; }

    bool readTopRowsRGBA(int maxRows, std::vector<uint8_t>& outRgba) const override {
        if (!surface || width <= 0 || height <= 0 || maxRows <= 0) return false;
        bool borrowedSrc = false;
        IOSurfaceRef readSurf = acquireCpuReadSurface(borrowedSrc);
        if (!readSurf) return false;
        const int rows = std::min(maxRows, height);
        const size_t dstRow = size_t(width) * 4u;
        outRgba.resize(dstRow * size_t(rows));
        if (IOSurfaceLock(readSurf, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
            releaseCpuReadSurface(readSurf, borrowedSrc);
            return false;
        }
        const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(readSurf));
        const size_t srcStride = IOSurfaceGetBytesPerRow(readSurf);
        const bool valid = (base != nullptr && srcStride >= dstRow &&
                            static_cast<int>(IOSurfaceGetHeight(readSurf)) >= rows);
        if (valid) {
            for (int y = 0; y < rows; ++y)
                swapBgraRowToRgba(base + size_t(y) * srcStride, outRgba.data() + size_t(y) * dstRow, width);
        }
        IOSurfaceUnlock(readSurf, kIOSurfaceLockReadOnly, nullptr);
        releaseCpuReadSurface(readSurf, borrowedSrc);
        return valid;
    }

    bool readPixelsRGBA(std::vector<uint8_t>& outRgba) const override {
        return readTopRowsRGBA(height, outRgba);
    }

    bool sampleMeaningful() const override {
        if (!surface || width < 4 || height < 4) return false;
        bool borrowedSrc = false;
        IOSurfaceRef readSurf = acquireCpuReadSurface(borrowedSrc);
        if (!readSurf) return false;
        if (IOSurfaceLock(readSurf, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
            releaseCpuReadSurface(readSurf, borrowedSrc);
            return false;
        }
        const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(readSurf));
        const size_t srcStride = IOSurfaceGetBytesPerRow(readSurf);
        double sum = 0.0, sumSq = 0.0;
        int count = 0;
        if (base && srcStride >= size_t(width) * 4u &&
            static_cast<int>(IOSurfaceGetHeight(readSurf)) >= height) {
            const int stepX = std::max(1, width / 28);
            const int stepY = std::max(1, height / 28);
            for (int y = 0; y < height; y += stepY) {
                const uint8_t* row = base + size_t(y) * srcStride;
                for (int x = 0; x < width; x += stepX) {
                    const uint8_t* px = row + size_t(x) * 4u;
                    const double luma = 0.114 * px[0] + 0.587 * px[1] + 0.299 * px[2];
                    sum += luma;
                    sumSq += luma * luma;
                    ++count;
                }
            }
        }
        IOSurfaceUnlock(readSurf, kIOSurfaceLockReadOnly, nullptr);
        releaseCpuReadSurface(readSurf, borrowedSrc);
        if (count < 4) return false;
        const double mean = sum / count;
        const double var = std::max(0.0, (sumSq / count) - (mean * mean));
        return std::sqrt(var) > 1.8;
    }
};
} // namespace

struct CefMacSurfacePool::Impl {
    struct CachedSrcTexture {
        IOSurfaceID surfaceId = 0;
        id<MTLTexture> texture = nil;
        uint64_t lastUse = 0;
    };
    std::mutex mu;
    std::vector<std::shared_ptr<MacIOSurfaceFrame>> slots;
    std::vector<CachedSrcTexture> srcCache;
    uint64_t srcTick = 0;
    int width = 0;
    int height = 0;
    size_t bytesPerRow = 0;
    id<MTLCommandQueue> ciQueue = nil;
    CIContext* ciContext = nil;

    void clearSrcCacheLocked() {
        for (auto& e : srcCache) {
            if (e.texture) { [e.texture release]; e.texture = nil; }
        }
        srcCache.clear();
    }
    CIContext* ensureCIContextLocked(id<MTLDevice> dev) {
        if (!ciContext && dev) {
            ciQueue = [dev newCommandQueue];
            if (ciQueue) {
                ciContext = [[CIContext contextWithMTLCommandQueue:ciQueue options:@{
                    kCIContextCacheIntermediates: @NO,
                    kCIContextPriorityRequestLow: @NO
                }] retain];
            }
        }
        return ciContext;
    }
    ~Impl() {
        clearSrcCacheLocked();
        if (ciContext) { [ciContext release]; ciContext = nil; }
        if (ciQueue) { [ciQueue release]; ciQueue = nil; }
    }
};

CefMacSurfacePool::CefMacSurfacePool() : impl_(std::make_unique<Impl>()) {}
CefMacSurfacePool::~CefMacSurfacePool() = default;

void CefMacSurfacePool::clear() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->slots.clear();
    impl_->clearSrcCacheLocked();
    impl_->width = 0;
    impl_->height = 0;
    impl_->bytesPerRow = 0;
}

void CefMacSurfacePool::trimIdle() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    std::erase_if(impl_->slots, [](const std::shared_ptr<MacIOSurfaceFrame>& slot) {
        return !slot || (slot.use_count() == 1 && slot->isBlitComplete());
    });
    impl_->clearSrcCacheLocked();
}

std::shared_ptr<lg::NativeImageSurface> CefMacSurfacePool::copyFromIOSurface(
    void* srcHandle, bool sampleBand, CefSurfaceStats& outStats, bool computeStats) {
    outStats = {};
    if (!srcHandle) return nullptr;
    @autoreleasepool {
        IOSurfaceRef src = static_cast<IOSurfaceRef>(srcHandle);
        const int sw = static_cast<int>(IOSurfaceGetWidth(src));
        const int sh = static_cast<int>(IOSurfaceGetHeight(src));
        const OSType fmt = IOSurfaceGetPixelFormat(src);
        const size_t bpr = IOSurfaceGetBytesPerRow(src);
        if (sw <= 0 || sh <= 0 || bpr < size_t(sw) * 4u || fmt != 'BGRA')
            return nullptr;
        outStats.width = sw;
        outStats.height = sh;

        if (computeStats && IOSurfaceLock(src, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(src));
            if (base) {
                const int stepX = std::max(1, sw / 48);
                const int stepY = std::max(1, sh / 48);
                double sum = 0.0, sumSq = 0.0;
                int cnt = 0;
                for (int y = 0; y < sh; y += stepY) {
                    const uint8_t* row = base + size_t(y) * bpr;
                    for (int x = 0; x < sw; x += stepX) {
                        const uint8_t* px = row + size_t(x) * 4u;
                        const double luma = 0.114 * px[0] + 0.587 * px[1] + 0.299 * px[2];
                        sum += luma;
                        sumSq += luma * luma;
                        ++cnt;
                    }
                }
                if (cnt > 0) {
                    const double mean = sum / cnt;
                    outStats.stdDev = static_cast<float>(std::sqrt(std::max(0.0, (sumSq / cnt) - mean * mean)));
                }
                if (sampleBand) {
                    const int hy0 = std::max(0, static_cast<int>(sh * 0.06));
                    const int hy1 = std::min(sh, static_cast<int>(sh * 0.16));
                    const int hx0 = std::max(0, static_cast<int>(sw * 0.20));
                    const int hx1 = std::min(sw, static_cast<int>(sw * 0.80));
                    double hSum = 0.0;
                    float hMax = 0.0f, hMin = 255.0f;
                    int hCnt = 0;
                    for (int y = hy0; y < hy1; y += 12) {
                        const uint8_t* row = base + size_t(y) * bpr;
                        for (int x = hx0; x < hx1; x += 12) {
                            const uint8_t* px = row + size_t(x) * 4u;
                            const float lum = 0.114f * px[0] + 0.587f * px[1] + 0.299f * px[2];
                            hSum += lum;
                            if (lum > hMax) hMax = lum;
                            if (lum < hMin) hMin = lum;
                            ++hCnt;
                        }
                    }
                    if (hCnt > 0) {
                        outStats.bandMean = static_cast<float>(hSum / hCnt);
                        outStats.bandMax = hMax;
                        outStats.bandMin = hMin;
                        outStats.hasBand = true;
                    }
                }
            }
            IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, nullptr);
        }

        bool onRendererQueue = false;
        id<MTLDevice> dev = sharedCefMetalDevice();
        id<MTLCommandQueue> queue = sharedCefMetalQueue(&onRendererQueue);
        if (!dev || !queue) return nullptr;

        const IOSurfaceID srcId = IOSurfaceGetID(src);
        std::shared_ptr<MacIOSurfaceFrame> dst;
        id<MTLTexture> srcTex = nil;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            if (impl_->width != sw || impl_->height != sh || impl_->bytesPerRow != bpr) {
                impl_->slots.clear();
                impl_->clearSrcCacheLocked();
                impl_->width = sw;
                impl_->height = sh;
                impl_->bytesPerRow = bpr;
            }
            if (srcId != 0) {
                for (auto& e : impl_->srcCache) {
                    if (e.surfaceId == srcId && e.texture != nil) {
                        e.lastUse = ++impl_->srcTick;
                        srcTex = [e.texture retain];
                        break;
                    }
                }
            }
            for (auto& slot : impl_->slots) {
                if (slot && slot.use_count() == 1 && slot->isBlitComplete() && !IOSurfaceIsInUse(slot->surface)) {
                    dst = slot;
                    break;
                }
            }
            if (!dst) {
                NSDictionary* props = @{
                    (id)kIOSurfaceWidth: @(sw),
                    (id)kIOSurfaceHeight: @(sh),
                    (id)kIOSurfaceBytesPerElement: @4,
                    (id)kIOSurfaceBytesPerRow: @(bpr),
                    (id)kIOSurfacePixelFormat: @(fmt)
                };
                IOSurfaceRef owned = IOSurfaceCreate((__bridge CFDictionaryRef)props);
                if (!owned) return nullptr;
                MTLTextureDescriptor* dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:static_cast<NSUInteger>(sw)
                                                                                             height:static_cast<NSUInteger>(sh)
                                                                                          mipmapped:NO];
                dd.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> dstTex = [dev newTextureWithDescriptor:dd iosurface:owned plane:0];
                if (!dstTex) {
                    if (srcTex) [srcTex release];
                    CFRelease(owned);
                    return nullptr;
                }
                dst = std::make_shared<MacIOSurfaceFrame>(owned, dstTex, sw, sh, bpr, onRendererQueue);
                [dstTex release];
                CFRelease(owned);
                if (impl_->slots.size() < 3) impl_->slots.push_back(dst);
            }
        }

        if (!srcTex) {
            MTLTextureDescriptor* sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:static_cast<NSUInteger>(sw)
                                                                                         height:static_cast<NSUInteger>(sh)
                                                                                      mipmapped:NO];
            sd.usage = MTLTextureUsageShaderRead;
            srcTex = [dev newTextureWithDescriptor:sd iosurface:src plane:0];
            if (!srcTex) return nullptr;
            if (srcId != 0) {
                std::lock_guard<std::mutex> lk(impl_->mu);
                if (impl_->width == sw && impl_->height == sh && impl_->bytesPerRow == bpr) {
                    if (impl_->srcCache.size() >= 4) {
                        auto oldest = std::min_element(impl_->srcCache.begin(), impl_->srcCache.end(),
                            [](const auto& a, const auto& b) { return a.lastUse < b.lastUse; });
                        if (oldest->texture) [oldest->texture release];
                        *oldest = {srcId, [srcTex retain], ++impl_->srcTick};
                    } else {
                        impl_->srcCache.push_back({srcId, [srcTex retain], ++impl_->srcTick});
                    }
                }
            }
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!cb) {
            [srcTex release];
            return nullptr;
        }
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:srcTex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(static_cast<NSUInteger>(sw), static_cast<NSUInteger>(sh), 1)
                    toTexture:dst->texture
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];

        static const bool syncMode = [] {
            const char* env = std::getenv("SAFARIUM_SYNC_IOSURFACE");
            return env && env[0] == '1';
        }();
        if (syncMode) {
            dst->setPendingBlit(nil, nullptr, false);
            [cb commit];
            [cb waitUntilCompleted];
        } else {
            CFRetain(src);
            IOSurfaceIncrementUseCount(src);
            std::weak_ptr<MacIOSurfaceFrame> weakDst = dst;
            dst->setPendingBlit(cb, src, onRendererQueue);
            [cb addCompletedHandler:^(id<MTLCommandBuffer> completedCb) {
                if (auto locked = weakDst.lock())
                    locked->onBlitCompleted(completedCb);
                IOSurfaceDecrementUseCount(src);
                CFRelease(src);
            }];
            [cb commit];
        }
        [srcTex release];
        dst->navigationData.reset();
        dst->captureViewport = {};
        return dst;
    }
}

std::shared_ptr<const std::vector<uint8_t>> macNavigationData(const lg::NativeImageSurface& surface) {
    const auto* frame = dynamic_cast<const MacIOSurfaceFrame*>(&surface);
    return frame ? frame->navigationData : nullptr;
}

CefCaptureViewport macCaptureViewport(const lg::NativeImageSurface& surface) {
    const auto* frame = dynamic_cast<const MacIOSurfaceFrame*>(&surface);
    return frame ? frame->captureViewport : CefCaptureViewport{};
}

std::shared_ptr<lg::NativeImageSurface> CefMacSurfacePool::decodeEncodedImageToSurface(
    const uint8_t* bytes, size_t length, bool sampleBand, CefSurfaceStats& outStats,
    std::shared_ptr<const std::vector<uint8_t>> navigationData, CefCaptureViewport viewport) {
    outStats = {};
    if (!bytes || length == 0) return nullptr;
    @autoreleasepool {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)lg::sharedMetalDeviceHandle();
        bool onRendererQueue = (dev != nil);
        if (!dev) dev = [MTLCreateSystemDefaultDevice() autorelease];
        if (!dev) return nullptr;

        NSData* nsData = [NSData dataWithBytesNoCopy:const_cast<uint8_t*>(bytes)
                                              length:length
                                        freeWhenDone:NO];
        CIImage* ciImage = nsData ? [CIImage imageWithData:nsData] : nil;
        CGImageRef img = nullptr;
        int sw = 0, sh = 0;
        const float cropFrac = (viewport.cropTopFraction > 0.0001f && viewport.cropTopFraction < 0.5f)
            ? viewport.cropTopFraction : 0.0f;
        int cropTopPx = 0;
        if (ciImage) {
            const CGRect ext = ciImage.extent;
            sw = static_cast<int>(std::lround(ext.size.width));
            sh = static_cast<int>(std::lround(ext.size.height));
            if (cropFrac > 0.0f && sh > 2) {
                cropTopPx = std::clamp(static_cast<int>(std::lround(double(sh) * double(cropFrac))), 0, sh - 1);
                if (cropTopPx > 0) {
                    const CGRect cropRect = CGRectMake(ext.origin.x, ext.origin.y,
                                                       ext.size.width, ext.size.height - double(cropTopPx));
                    ciImage = [[ciImage imageByCroppingToRect:cropRect]
                        imageByApplyingTransform:CGAffineTransformMakeTranslation(-cropRect.origin.x, -cropRect.origin.y)];
                    sh -= cropTopPx;
                }
            }
        }
        if (sw <= 0 || sh <= 0) {
            ciImage = nil;
            cropTopPx = 0;
            CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, bytes, static_cast<CFIndex>(length), kCFAllocatorNull);
            if (!data) return nullptr;
            NSDictionary* imgOpts = @{
                (id)kCGImageSourceShouldCache: @NO,
                (id)kCGImageSourceShouldCacheImmediately: @NO
            };
            CGImageSourceRef src = CGImageSourceCreateWithData(data, (__bridge CFDictionaryRef)imgOpts);
            CFRelease(data);
            if (!src) return nullptr;
            img = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)imgOpts);
            CFRelease(src);
            if (!img) return nullptr;
            sw = static_cast<int>(CGImageGetWidth(img));
            sh = static_cast<int>(CGImageGetHeight(img));
            if (cropFrac > 0.0f && sh > 2) {
                cropTopPx = std::clamp(static_cast<int>(std::lround(double(sh) * double(cropFrac))), 0, sh - 1);
                if (cropTopPx > 0) {
                    CGImageRef cropped = CGImageCreateWithImageInRect(
                        img, CGRectMake(0, cropTopPx, sw, sh - cropTopPx));
                    if (cropped) {
                        CGImageRelease(img);
                        img = cropped;
                        sh -= cropTopPx;
                    }
                }
            }
            if (sw <= 0 || sh <= 0) {
                CGImageRelease(img);
                return nullptr;
            }
        }
        const size_t bpr = ((size_t(sw) * 4u) + 63u) & ~size_t(63u);
        std::shared_ptr<MacIOSurfaceFrame> dst;
        CIContext* ciCtx = nil;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            if (ciImage) ciCtx = impl_->ensureCIContextLocked(dev);
            if (impl_->width != sw || impl_->height != sh || impl_->bytesPerRow != bpr) {
                impl_->slots.clear();
                impl_->clearSrcCacheLocked();
                impl_->width = sw;
                impl_->height = sh;
                impl_->bytesPerRow = bpr;
            }
            for (auto& slot : impl_->slots) {
                if (slot && slot.use_count() == 1 && slot->isBlitComplete() && !IOSurfaceIsInUse(slot->surface)) {
                    dst = slot;
                    break;
                }
            }
            if (!dst) {
                NSDictionary* props = @{
                    (id)kIOSurfaceWidth: @(sw),
                    (id)kIOSurfaceHeight: @(sh),
                    (id)kIOSurfaceBytesPerElement: @4,
                    (id)kIOSurfaceBytesPerRow: @(bpr),
                    (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')
                };
                IOSurfaceRef owned = IOSurfaceCreate((__bridge CFDictionaryRef)props);
                if (!owned) {
                    if (img) CGImageRelease(img);
                    return nullptr;
                }
                MTLTextureDescriptor* dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:static_cast<NSUInteger>(sw)
                                                                                             height:static_cast<NSUInteger>(sh)
                                                                                          mipmapped:NO];
                dd.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> dstTex = [dev newTextureWithDescriptor:dd iosurface:owned plane:0];
                if (!dstTex) {
                    CFRelease(owned);
                    if (img) CGImageRelease(img);
                    return nullptr;
                }
                dst = std::make_shared<MacIOSurfaceFrame>(owned, dstTex, sw, sh, bpr, onRendererQueue);
                [dstTex release];
                CFRelease(owned);
                if (impl_->slots.size() < 2) impl_->slots.push_back(dst);
            }
        }

        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
        // Core Animation otherwise interprets this sRGB snapshot in the
        // display color space for one frame before Metal takes over.
        if (auto profile = CGColorSpaceCopyPropertyList(cs)) {
            IOSurfaceSetValue(dst->surface, kIOSurfaceColorSpace, profile);
            CFRelease(profile);
        }

        bool decoded = false;
        IOSurfaceLockOptions lockOpts = 0;
        if (ciImage && ciCtx) {
            // Hardware JPEG decode + GPU P3->sRGB color-space conversion directly into IOSurface.
            [ciCtx render:ciImage toIOSurface:dst->surface bounds:ciImage.extent colorSpace:cs];
            decoded = true;
            lockOpts = kIOSurfaceLockReadOnly;
        } else if (!img) {
            CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, bytes, static_cast<CFIndex>(length), kCFAllocatorNull);
            if (data) {
                NSDictionary* imgOpts = @{
                    (id)kCGImageSourceShouldCache: @NO,
                    (id)kCGImageSourceShouldCacheImmediately: @NO
                };
                CGImageSourceRef src = CGImageSourceCreateWithData(data, (__bridge CFDictionaryRef)imgOpts);
                CFRelease(data);
                if (src) {
                    img = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)imgOpts);
                    CFRelease(src);
                    if (img && cropTopPx > 0) {
                        const int rawW = static_cast<int>(CGImageGetWidth(img));
                        const int rawH = static_cast<int>(CGImageGetHeight(img));
                        if (rawW == sw && rawH > cropTopPx) {
                            CGImageRef cropped = CGImageCreateWithImageInRect(
                                img, CGRectMake(0, cropTopPx, rawW, rawH - cropTopPx));
                            if (cropped) {
                                CGImageRelease(img);
                                img = cropped;
                            }
                        }
                    }
                }
            }
        }

        if (IOSurfaceLock(dst->surface, lockOpts, nullptr) != kIOReturnSuccess) {
            CGColorSpaceRelease(cs);
            if (img) CGImageRelease(img);
            return nullptr;
        }
        void* baseAddr = IOSurfaceGetBaseAddress(dst->surface);
        const size_t surfaceBpr = IOSurfaceGetBytesPerRow(dst->surface);
        if (!decoded && img) {
            const CGBitmapInfo bi = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                                    static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
            CGContextRef ctx = CGBitmapContextCreate(baseAddr, size_t(sw), size_t(sh), 8, surfaceBpr, cs, bi);
            if (ctx) {
                CGContextSetBlendMode(ctx, kCGBlendModeCopy);
                CGContextDrawImage(ctx, CGRectMake(0, 0, sw, sh), img);
                CGContextRelease(ctx);
                decoded = true;
            }
        }
        CGColorSpaceRelease(cs);
        if (img) CGImageRelease(img);

        outStats.width = sw;
        outStats.height = sh;
        const auto* base = static_cast<const uint8_t*>(baseAddr);
        if (base && decoded) {
            const int stepX = std::max(1, sw / 48);
            const int stepY = std::max(1, sh / 48);
            double sum = 0.0, sumSq = 0.0;
            int cnt = 0;
            for (int y = 0; y < sh; y += stepY) {
                const uint8_t* row = base + size_t(y) * surfaceBpr;
                for (int x = 0; x < sw; x += stepX) {
                    const uint8_t* p = row + size_t(x) * 4u;
                    const double lum = 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
                    sum += lum;
                    sumSq += lum * lum;
                    ++cnt;
                }
            }
            if (cnt > 1) {
                const double mean = sum / cnt;
                outStats.stdDev = static_cast<float>(std::sqrt(std::max(0.0, (sumSq / cnt) - mean * mean)));
            }
            if (sampleBand) {
                const int y0 = std::clamp(sh / 10, 0, sh - 1);
                const int y1 = std::clamp(sh / 3, y0 + 1, sh);
                const int x0 = std::clamp(sw / 10, 0, sw - 1);
                const int x1 = std::clamp(sw - sw / 10, x0 + 1, sw);
                double bSum = 0.0;
                float bMax = 0.0f, bMin = 255.0f;
                int bCnt = 0;
                for (int y = y0; y < y1; y += std::max(1, (y1 - y0) / 16)) {
                    const uint8_t* row = base + size_t(y) * surfaceBpr;
                    for (int x = x0; x < x1; x += std::max(1, (x1 - x0) / 32)) {
                        const uint8_t* p = row + size_t(x) * 4u;
                        const float lum = 0.114f * p[0] + 0.587f * p[1] + 0.299f * p[2];
                        bSum += lum;
                        bMax = std::max(bMax, lum);
                        bMin = std::min(bMin, lum);
                        ++bCnt;
                    }
                }
                if (bCnt > 0) {
                    outStats.bandMean = static_cast<float>(bSum / bCnt);
                    outStats.bandMax = bMax;
                    outStats.bandMin = bMin;
                    outStats.hasBand = true;
                }
            }
        }
        IOSurfaceUnlock(dst->surface, lockOpts, nullptr);
        dst->setPendingBlit(nil, nullptr, onRendererQueue);
        dst->navigationData = std::move(navigationData);
        dst->captureViewport = viewport;
        return decoded ? dst : nullptr;
    }
}

bool useMacAcceleratedPaint() {
    static const bool enabled = [] {
        const char* env = std::getenv("SAFARIUM_DISABLE_ACCEL_PAINT");
        return !(env && env[0] == '1');
    }();
    return enabled;
}

bool downscaleMacNativeSurfaceRGBA(const lg::NativeImageSurface& surface,
                                   int maxWidth,
                                   std::vector<uint8_t>& outRgba,
                                   int& outWidth,
                                   int& outHeight) {
    outRgba.clear();
    outWidth = outHeight = 0;
    const auto* macFrame = dynamic_cast<const MacIOSurfaceFrame*>(&surface);
    if (!macFrame || !macFrame->surface || macFrame->width <= 0 || macFrame->height <= 0) return false;
    bool borrowedSrc = false;
    IOSurfaceRef readSurf = macFrame->acquireCpuReadSurface(borrowedSrc);
    if (!readSurf) return false;
    if (IOSurfaceLock(readSurf, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        MacIOSurfaceFrame::releaseCpuReadSurface(readSurf, borrowedSrc);
        return false;
    }
    const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(readSurf));
    const size_t srcStride = IOSurfaceGetBytesPerRow(readSurf);
    const int sw = macFrame->width;
    const int sh = macFrame->height;
    const bool valid = (base != nullptr && srcStride >= size_t(sw) * 4u &&
                        static_cast<int>(IOSurfaceGetHeight(readSurf)) >= sh);
    if (valid) {
        maxWidth = std::max(32, maxWidth);
        const int dw = (sw <= maxWidth) ? sw : maxWidth;
        const int dh = (sw <= maxWidth) ? sh : std::max(1, int(std::lround(double(sh) * double(dw) / double(sw))));
        outWidth = dw;
        outHeight = dh;
        outRgba.resize(size_t(dw) * size_t(dh) * 4u);
        if (dw == sw && dh == sh) {
            for (int y = 0; y < dh; ++y)
                swapBgraRowToRgba(base + size_t(y) * srcStride, outRgba.data() + size_t(y) * size_t(dw) * 4u, dw);
        } else {
            downscaleThumbnailPixels(base, srcStride, sw, sh, outRgba.data(), dw, dh, true);
        }
    }
    IOSurfaceUnlock(readSurf, kIOSurfaceLockReadOnly, nullptr);
    MacIOSurfaceFrame::releaseCpuReadSurface(readSurf, borrowedSrc);
    return valid && !outRgba.empty();
}

bool decodeMacEncodedImageToBGRA(const uint8_t* bytes,
                                 size_t length,
                                 std::vector<uint8_t>& outBgra,
                                 CefSurfaceStats& outStats,
                                 float cropTopFraction) {
    outBgra.clear();
    outStats = {};
    if (!bytes || length == 0) return false;
    @autoreleasepool {
        CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, bytes, static_cast<CFIndex>(length), kCFAllocatorNull);
        if (!data) return false;
        NSDictionary* imgOpts = @{
            (id)kCGImageSourceShouldCache: @NO,
            (id)kCGImageSourceShouldCacheImmediately: @NO,
            (id)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (id)kCGImageSourceThumbnailMaxPixelSize: @560
        };
        CGImageSourceRef src = CGImageSourceCreateWithData(data, (__bridge CFDictionaryRef)imgOpts);
        CFRelease(data);
        if (!src) return false;
        CGImageRef img = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)imgOpts);
        CFRelease(src);
        if (!img) return false;
        int sw = static_cast<int>(CGImageGetWidth(img));
        int sh = static_cast<int>(CGImageGetHeight(img));
        if (cropTopFraction > 0.0001f && cropTopFraction < 0.5f && sh > 2) {
            const int cropTopPx = std::clamp(static_cast<int>(std::lround(double(sh) * double(cropTopFraction))), 0, sh - 1);
            if (cropTopPx > 0) {
                CGImageRef cropped = CGImageCreateWithImageInRect(
                    img, CGRectMake(0, cropTopPx, sw, sh - cropTopPx));
                if (cropped) {
                    CGImageRelease(img);
                    img = cropped;
                    sh -= cropTopPx;
                }
            }
        }
        if (sw <= 0 || sh <= 0) {
            CGImageRelease(img);
            return false;
        }
        const size_t bpr = size_t(sw) * 4u;
        outBgra.resize(bpr * size_t(sh));
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
        const CGBitmapInfo bi = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                                static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
        CGContextRef ctx = CGBitmapContextCreate(outBgra.data(), size_t(sw), size_t(sh), 8, bpr, cs, bi);
        CGColorSpaceRelease(cs);
        if (!ctx) {
            CGImageRelease(img);
            outBgra.clear();
            return false;
        }
        CGContextSetBlendMode(ctx, kCGBlendModeCopy);
        CGContextDrawImage(ctx, CGRectMake(0, 0, sw, sh), img);
        CGContextRelease(ctx);
        CGImageRelease(img);

        outStats.width = sw;
        outStats.height = sh;
        const int stepX = std::max(1, sw / 32);
        const int stepY = std::max(1, sh / 32);
        double sum = 0.0, sumSq = 0.0;
        int cnt = 0;
        for (int y = 0; y < sh; y += stepY) {
            const uint8_t* row = outBgra.data() + size_t(y) * bpr;
            for (int x = 0; x < sw; x += stepX) {
                const uint8_t* p = row + size_t(x) * 4u;
                const double lum = 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
                sum += lum;
                sumSq += lum * lum;
                ++cnt;
            }
        }
        if (cnt > 1) {
            const double mean = sum / cnt;
            outStats.stdDev = static_cast<float>(std::sqrt(std::max(0.0, (sumSq / cnt) - mean * mean)));
        }
        return true;
    }
}

static SXNativeWebUnderlayView* ensureUnderlayForWindow(NSWindow* window) {
    if (!window || !window.contentView) return nil;
    NSView* root = window.contentView;
    for (NSView* sub in root.subviews) {
        if ([sub isKindOfClass:[SXNativeWebUnderlayView class]])
            return static_cast<SXNativeWebUnderlayView*>(sub);
    }
    SXNativeWebUnderlayView* underlay = [[[SXNativeWebUnderlayView alloc] initWithFrame:root.bounds] autorelease];
    underlay.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    underlay.hidden = YES;
    NSView* metalSurface = nil;
    for (NSView* sub in root.subviews) {
        if ([NSStringFromClass([sub class]) containsString:@"MetalSurface"]) {
            metalSurface = sub;
            break;
        }
    }
    if (metalSurface) {
        [root addSubview:underlay positioned:NSWindowBelow relativeTo:metalSurface];
    } else {
        [root addSubview:underlay];
    }
    return underlay;
}

uintptr_t createMacNativeTabContainer(int widthPt, int heightPt) {
    SXNativeTabContainerView* v = [[SXNativeTabContainerView alloc]
        initWithFrame:NSMakeRect(0, 0, std::max(1, widthPt), std::max(1, heightPt))];
    return reinterpret_cast<uintptr_t>(v); // +1 retained
}

void destroyMacNativeTabContainer(uintptr_t containerHandle) {
    if (!containerHandle) return;
    auto releaseBlock = ^{
        SXNativeTabContainerView* v = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
        [v removeFromSuperview];
        [v release];
    };
    if ([NSThread isMainThread]) releaseBlock();
    else dispatch_async(dispatch_get_main_queue(), releaseBlock);
}

void* macNativeTabContainerNSView(uintptr_t containerHandle) {
    return reinterpret_cast<void*>(containerHandle);
}

bool macHasWebSelection(uintptr_t containerHandle) {
    if (!containerHandle || !NSThread.isMainThread) return false;
    auto* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    id<NSTextInputClient> widget = (id)[container currentRenderWidgetView];
    if (![widget respondsToSelector:@selector(selectedRange)]) return false;
    const auto range = widget.selectedRange;
    return range.location != NSNotFound && range.length != 0;
}

// The remote Chromium layer can clear a frame before Metal presents its
// opaque cover. Pin the same outgoing IOSurface in the child's own layer
// tree for that handoff. The shell owns the image until it clears the hold.
void setMacNavigationCover(uintptr_t handle, const std::shared_ptr<lg::NativeImageSurface>& surface) {
    auto* container = reinterpret_cast<SXNativeTabContainerView*>(handle);
    if (!container || (!surface && !container.navigationCover)) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [container.navigationCover removeFromSuperlayer];
    container.navigationCover = nil;
    if (surface && surface->nativeHandle() && container.window && !container.isHiddenOrHasHiddenAncestor) {
        surface->waitReady();
        CALayer* cover = [CALayer layer];
        const CGRect b = container.layer.bounds;
        const CGFloat inset = std::max(0, container.topContentInsetPt);
        cover.frame = CGRectMake(b.origin.x, b.origin.y + inset, b.size.width, std::max(0.0, b.size.height - inset));
        cover.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        cover.zPosition = 1;
        cover.contents = (__bridge id)surface->nativeHandle();
        [container.layer addSublayer:cover];
        container.navigationCover = cover;
    }
    [CATransaction commit];
    if (surface) [CATransaction flush];
}

void setMacNativeTabWebFocus(uintptr_t handle, bool focused) {
    auto* container = reinterpret_cast<SXNativeTabContainerView*>(handle);
    if (!container) return;
    if (focused) {
        container.wantsWebFocus = YES;
        [container focusCurrentWebResponderIfNeeded];
    } else {
        [container releaseWebFocus];
    }
}

void syncMacNativeTabWebFocus(uintptr_t handle) {
    auto* container = reinterpret_cast<SXNativeTabContainerView*>(handle);
    if (!container) return;
    [container focusCurrentWebResponderIfNeeded];
}

void focusMacNativeTabForFullscreen(WebTab& tab) {
    auto* container = reinterpret_cast<SXNativeTabContainerView*>(tab.nativeChildViewHandle());
    if (!container.window.isKeyWindow || container.isHiddenOrHasHiddenAncestor) return;
    // Allow only this CEF view to take AppKit focus during the synchronous SetFocus call.
    container.requestingFullscreenFocus = YES;
    @try {
        tab.setFocus(true);
    } @finally {
        container.requestingFullscreenFocus = NO;
    }
}

namespace {
using BeginDraggingSessionIMP = id (*)(id, SEL, NSArray<NSDraggingItem*>*, NSEvent*, id<NSDraggingSource>);
BeginDraggingSessionIMP originalWebContentsBeginDrag = nullptr;
bool webContentsDragHookInstalled = false;

bool isValidDragTriggerEvent(NSEvent* event) {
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

id sxCppWebContentsBeginDraggingSession(NSView* self, SEL _cmd,
                                        NSArray<NSDraggingItem*>* items,
                                        NSEvent* event,
                                        id<NSDraggingSource> source) {
    NSWindow* win = self.window;
    NSView* root = win.contentView;
    NSEvent* trigger = event;
    if (!isValidDragTriggerEvent(trigger)) {
        SEL lastPtrSel = NSSelectorFromString(@"lastPointerEvent");
        if (root && [root respondsToSelector:lastPtrSel]) {
            NSEvent* candidate = ((NSEvent* (*)(id, SEL))objc_msgSend)(root, lastPtrSel);
            if (isValidDragTriggerEvent(candidate)) trigger = candidate;
        }
        if (!isValidDragTriggerEvent(trigger) && win) {
            trigger = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDragged
                                         location:[win mouseLocationOutsideOfEventStream]
                                    modifierFlags:NSEvent.modifierFlags
                                        timestamp:NSProcessInfo.processInfo.systemUptime
                                     windowNumber:win.windowNumber
                                          context:nil
                                      eventNumber:0
                                       clickCount:1
                                         pressure:1.0];
        }
    }
    if (sxDragDebugEnabled()) {
        NSLog(@"[SXWebDrag] begin items=%lu origType=%ld usedType=%ld",
              (unsigned long)items.count,
              event ? (long)event.type : -1L,
              trigger ? (long)trigger.type : -1L);
    }
    id session = originalWebContentsBeginDrag
        ? originalWebContentsBeginDrag(self, _cmd, items, trigger, source)
        : nil;
    if (session && root) {
        SEL cancelSel = NSSelectorFromString(@"cancelNativeDragTracking");
        if ([root respondsToSelector:cancelSel]) {
            ((void (*)(id, SEL))objc_msgSend)(root, cancelSel);
        }
    }
    return session;
}

void installWebContentsDragHookIfNeeded() {
    if (webContentsDragHookInstalled) return;
    Class cls = NSClassFromString(@"WebContentsViewCocoa");
    if (!cls) return;
    SEL sel = @selector(beginDraggingSessionWithItems:event:source:);
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return;
    IMP inherited = method_getImplementation(m);
    if (inherited == reinterpret_cast<IMP>(sxCppWebContentsBeginDraggingSession)) {
        webContentsDragHookInstalled = true;
        return;
    }
    const char* enc = method_getTypeEncoding(m);
    if (class_addMethod(cls, sel, reinterpret_cast<IMP>(sxCppWebContentsBeginDraggingSession), enc)) {
        originalWebContentsBeginDrag = reinterpret_cast<BeginDraggingSessionIMP>(inherited);
    } else {
        originalWebContentsBeginDrag = reinterpret_cast<BeginDraggingSessionIMP>(
            method_setImplementation(m, reinterpret_cast<IMP>(sxCppWebContentsBeginDraggingSession)));
    }
    webContentsDragHookInstalled = true;
}

SXNativeChromeDropView* ensureChromeDropViewForWindow(NSWindow* window, BOOL createIfMissing) {
    installWebContentsDragHookIfNeeded();
    if (!window || !window.contentView) return nil;
    NSView* root = window.contentView;
    SXNativeChromeDropView* dropView = nil;
    NSInteger dropIndex = -1;
    NSInteger lastUnderlayIndex = -1;
    NSArray<NSView*>* subs = root.subviews;
    for (NSUInteger i = 0; i < subs.count; ++i) {
        NSView* sub = subs[i];
        if ([sub isKindOfClass:[SXNativeChromeDropView class]]) {
            dropView = static_cast<SXNativeChromeDropView*>(sub);
            dropIndex = static_cast<NSInteger>(i);
        } else if ([sub isKindOfClass:[SXNativeWebUnderlayView class]]) {
            lastUnderlayIndex = static_cast<NSInteger>(i);
        }
    }
    if (!dropView) {
        if (!createIfMissing) return nil;
        dropView = [[[SXNativeChromeDropView alloc] initWithFrame:NSZeroRect] autorelease];
        dropView.hidden = YES;
        NSArray<NSPasteboardType>* types = root.registeredDraggedTypes;
        if (!types.count) {
            types = @[NSPasteboardTypeFileURL, NSPasteboardTypeURL, NSPasteboardTypeHTML,
                      NSPasteboardTypeString, NSPasteboardTypePNG, NSPasteboardTypeTIFF];
        }
        [dropView registerForDraggedTypes:types];
        [root addSubview:dropView positioned:NSWindowAbove relativeTo:nil];
    } else if (lastUnderlayIndex > dropIndex) {
        [root addSubview:dropView positioned:NSWindowAbove relativeTo:nil];
    }
    return dropView;
}
} // namespace

void syncMacNativeTabChildView(uintptr_t containerHandle) {
    if (!containerHandle) return;
    installWebContentsDragHookIfNeeded();
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    [container syncChildSubviews];
}

void syncMacNativeChromeDropZone(uintptr_t hostWindowNumber,
                                 float x, float y, float w, float h, bool visible) {
    if (!hostWindowNumber) return;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    if (!win || !win.contentView) return;
    const BOOL show = visible && w > 0.5f && h > 0.5f;
    SXNativeChromeDropView* view = ensureChromeDropViewForWindow(win, show);
    if (!view) return;
    if (!show) {
        if (!view.isHidden) view.hidden = YES;
        return;
    }
    NSView* root = win.contentView;
    const CGFloat viewY = root.isFlipped ? y : (root.bounds.size.height - (y + h));
    const NSRect nextFrame = NSMakeRect(x, viewY, w, h);
    if (!NSEqualRects(view.frame, nextFrame)) view.frame = nextFrame;
    if (view.isHidden) view.hidden = NO;
}

void notifyMacNativeTabHidden(uintptr_t containerHandle) {
    if (!containerHandle) return;
    auto block = ^{
        SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
        if (container.hostedInFullscreen) return;
        if (!container.isHidden) {
            container.hidden = YES;
            container.hiddenNotified = YES;
            return;
        }
        if (container.hiddenNotified) return;
        // Views attached to an already-hidden container miss AppKit's visible->hidden
        // transition, leaving Chromium's WebContents stuck VISIBLE until first visit.
        // Toggle once inside a disabled CATransaction so nothing paints on screen.
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        container.hidden = NO;
        container.hidden = YES;
        [CATransaction commit];
        if (!container.superview || ![container.superview isHiddenOrHasHiddenAncestor]) {
            container.hiddenNotified = YES;
        }
    };
    if ([NSThread isMainThread]) block();
    else dispatch_async(dispatch_get_main_queue(), block);
}

void setMacNativeWindowOccluded(uintptr_t hostWindowNumber, bool occluded) {
    if (!hostWindowNumber) return;
    auto block = ^{
        NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
        if (!win || !win.contentView) return;
        SXNativeWebUnderlayView* underlay = nil;
        for (NSView* sub in win.contentView.subviews) {
            if ([sub isKindOfClass:[SXNativeWebUnderlayView class]]) {
                underlay = static_cast<SXNativeWebUnderlayView*>(sub);
                break;
            }
        }
        if (!underlay) return;
        if (occluded) {
            for (NSView* sub in underlay.subviews) {
                if ([sub isKindOfClass:[SXNativeTabContainerView class]] &&
                    static_cast<SXNativeTabContainerView*>(sub).hostedInFullscreen) {
                    return;
                }
            }
        }
        underlay.windowOccluded = occluded ? YES : NO;
        const BOOL wantHidden = occluded ? YES : NO;
        if (underlay.isHidden != wantHidden) {
            if (!wantHidden) {
                bool anyVisibleChild = false;
                for (NSView* sub in underlay.subviews) {
                    if ([sub isKindOfClass:[SXNativeTabContainerView class]] && !sub.isHidden) {
                        anyVisibleChild = true;
                        break;
                    }
                }
                if (!anyVisibleChild) return;
            }
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            underlay.hidden = wantHidden;
            [CATransaction commit];
        }
    };
    if ([NSThread isMainThread]) block();
    else dispatch_async(dispatch_get_main_queue(), block);
}

void attachMacNativeTabContainerForInit(uintptr_t containerHandle, uintptr_t hostWindowNumber, int widthPt, int heightPt) {
    if (!containerHandle || !hostWindowNumber) return;
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    container.cefWidthPt = std::max(1, widthPt);
    container.cefHeightPt = std::max(1, heightPt);
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    SXNativeWebUnderlayView* underlay = ensureUnderlayForWindow(win);
    if (!underlay) return;
    container.frame = NSMakeRect(0, 0, container.cefWidthPt, container.cefHeightPt);
    container.hidden = YES;
    if (container.superview != underlay) [underlay addSubview:container];
}

static SXNativeToolbarBackdropView* ensureToolbarBackdropForWindow(NSWindow* window) {
    if (!window || !window.contentView) return nil;
    NSView* root = window.contentView;
    for (NSView* sub in root.subviews) {
        if ([sub isKindOfClass:[SXNativeToolbarBackdropView class]])
            return static_cast<SXNativeToolbarBackdropView*>(sub);
    }
    SXNativeWebUnderlayView* underlay = ensureUnderlayForWindow(window);
    SXNativeToolbarBackdropView* backdrop = [[[SXNativeToolbarBackdropView alloc] initWithFrame:NSZeroRect] autorelease];
    backdrop.hidden = YES;
    if (underlay) {
        [root addSubview:backdrop positioned:NSWindowAbove relativeTo:underlay];
    } else {
        NSView* metalSurface = nil;
        for (NSView* sub in root.subviews) {
            if ([NSStringFromClass([sub class]) containsString:@"MetalSurface"]) {
                metalSurface = sub;
                break;
            }
        }
        if (metalSurface) [root addSubview:backdrop positioned:NSWindowBelow relativeTo:metalSurface];
        else [root addSubview:backdrop];
    }
    return backdrop;
}

bool macSupportsNativeTopContentInset() {
    // Chromium is loaded after application construction. An early probe
    // must not permanently select the fallback for a patched framework.
    const SEL inset = @selector(setSafariumTopContentInset:);
    return [NSClassFromString(@"WebContentsViewCocoa") instancesRespondToSelector:inset] ||
           [NSClassFromString(@"RenderWidgetHostViewCocoa") instancesRespondToSelector:inset];
}

void setMacNativeTabTopInset(uintptr_t containerHandle, int topInsetPt) {
    if (!containerHandle) return;
    auto block = ^{
        SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
        const int clamped = std::max(0, topInsetPt);
        container.topContentInsetPt = clamped;
        const int applied = (container.hostedInFullscreen || container.fullscreenInsetSuppressed) ? 0 : clamped;
        sxApplyNativeTopInsetRecursive(container, (CGFloat)applied);
        container.appliedTopContentInsetPt = applied;
    };
    if ([NSThread isMainThread]) block();
    else dispatch_async(dispatch_get_main_queue(), block);
}

void setMacNativeTabFullscreenInsetSuppressed(uintptr_t containerHandle, bool suppressed) {
    if (!containerHandle) return;
    auto block = ^{
        SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
        container.fullscreenInsetSuppressed = suppressed ? YES : NO;
        const int applied = (container.hostedInFullscreen || container.fullscreenInsetSuppressed)
            ? 0 : std::max(0, container.topContentInsetPt);
        sxApplyNativeTopInsetRecursive(container, (CGFloat)applied);
        container.appliedTopContentInsetPt = applied;
    };
    if ([NSThread isMainThread]) block();
    else dispatch_async(dispatch_get_main_queue(), block);
}

bool syncMacNativePreviewGlass(uintptr_t hostWindowNumber, lg::Rect box, bool dark) {
    if (!hostWindowNumber) return false;
    NSView* root = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)].contentView;
    NSView* page = nil;
    NSView* toolbar = nil;
    NSView* metalSurface = nil;
    SXTabPreviewGlassView* preview = nil;
    SXTabPreviewShadowView* shadowView = nil;
    for (NSView* child in root.subviews) {
        if ([child isKindOfClass:[SXNativeWebUnderlayView class]]) page = child;
        if ([child isKindOfClass:[SXNativeToolbarBackdropView class]]) toolbar = child;
        if ([NSStringFromClass([child class]) containsString:@"MetalSurface"]) metalSurface = child;
        if ([child isKindOfClass:[SXTabPreviewGlassView class]]) preview = static_cast<SXTabPreviewGlassView*>(child);
        if ([child isKindOfClass:[SXTabPreviewShadowView class]]) shadowView = static_cast<SXTabPreviewShadowView*>(child);
    }
    if (!page || page.hidden || box.w <= 0 || box.h <= 0) {
        if (preview && !preview.hidden) preview.hidden = YES;
        if (shadowView && !shadowView.hidden) shadowView.hidden = YES;
        return false;
    }
    const NSRect frame = NSMakeRect(box.x, root.isFlipped ? box.y : NSHeight(root.bounds) - box.bottom(),
                                    box.w, box.h);
    const NSRect shadowFrame = NSInsetRect(frame, -kSXPreviewShadowPad, -kSXPreviewShadowPad);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (!preview) {
        preview = [[[SXTabPreviewGlassView alloc] initWithFrame:frame] autorelease];
        [root addSubview:preview positioned:NSWindowAbove relativeTo:toolbar ?: page];
    }
    if (!shadowView) {
        shadowView = [[[SXTabPreviewShadowView alloc] initWithFrame:shadowFrame] autorelease];
        [root addSubview:shadowView positioned:NSWindowAbove relativeTo:metalSurface ?: preview];
    }
    [preview applyDarkStyle:dark ? YES : NO];
    if (!NSEqualRects(preview.frame, frame)) preview.frame = frame;
    if (preview.hidden) preview.hidden = NO;
    [shadowView syncBoxSize:frame.size dark:dark ? YES : NO];
    if (!NSEqualRects(shadowView.frame, shadowFrame)) shadowView.frame = shadowFrame;
    if (shadowView.hidden) shadowView.hidden = NO;
    [CATransaction commit];
    return true;
}

void syncMacNativeToolbarBackdrop(uintptr_t hostWindowNumber, const MacToolbarBackdropParams& params) {
    if (!hostWindowNumber) return;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    if (!win) return;
    SXNativeToolbarBackdropView* view = ensureToolbarBackdropForWindow(win);
    if (!view) return;
    if (params.w <= 0.5f || params.topBarH <= 0.5f) {
        view.hidden = YES;
        return;
    }
    [view applyParams:params];
}

static SXNativeCaretOverlayView* ensureCaretOverlayForWindow(NSWindow* window, BOOL createIfMissing) {
    if (!window || !window.contentView) return nil;
    NSView* root = window.contentView;
    for (NSView* sub in root.subviews) {
        if ([sub isKindOfClass:[SXNativeCaretOverlayView class]])
            return static_cast<SXNativeCaretOverlayView*>(sub);
    }
    if (!createIfMissing) return nil;
    SXNativeCaretOverlayView* caretView = [[[SXNativeCaretOverlayView alloc] initWithFrame:NSZeroRect] autorelease];
    NSView* metalSurface = nil;
    for (NSView* sub in root.subviews) {
        if ([NSStringFromClass([sub class]) containsString:@"MetalSurface"]) {
            metalSurface = sub;
            break;
        }
    }
    if (metalSurface) {
        [root addSubview:caretView positioned:NSWindowAbove relativeTo:metalSurface];
    } else {
        [root addSubview:caretView];
    }
    return caretView;
}

void syncMacNativeCaret(uintptr_t hostWindowNumber, const MacNativeCaretState& state) {
    if (!hostWindowNumber) return;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    if (!win || !win.contentView) return;
    const BOOL show = state.visible && state.w > 0.f && state.h > 0.f && state.clipW > 0.f && state.clipH > 0.f;
    SXNativeCaretOverlayView* view = ensureCaretOverlayForWindow(win, show);
    if (!view) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (!show) {
        if (!view.isHidden) view.hidden = YES;
        if (view.wasVisible) {
            [view.caretLayer removeAnimationForKey:@"blink"];
            view.wasVisible = NO;
        }
        [CATransaction commit];
        return;
    }
    NSView* root = win.contentView;
    const CGFloat viewY = root.isFlipped ? state.clipY : (root.bounds.size.height - (state.clipY + state.clipH));
    const NSRect clipFrame = NSMakeRect(state.clipX, viewY, state.clipW, state.clipH);
    if (!NSEqualRects(view.frame, clipFrame)) view.frame = clipFrame;
    const CGRect localRect = CGRectMake(state.x - state.clipX, state.y - state.clipY, state.w, state.h);
    if (!CGRectEqualToRect(view.caretLayer.frame, localRect)) view.caretLayer.frame = localRect;
    view.caretLayer.cornerRadius = 1.0;
    view.caretLayer.backgroundColor = [NSColor colorWithSRGBRed:state.r green:state.g blue:state.b alpha:state.a].CGColor;
    view.caretLayer.opacity = 1.0f;
    if (view.isHidden) view.hidden = NO;
    const BOOL restartBlink = !view.wasVisible || std::fabs(state.editStamp - view.lastEditStamp) > 1e-4f;
    if (restartBlink) {
        [view.caretLayer removeAnimationForKey:@"blink"];
        CAKeyframeAnimation* blink = [CAKeyframeAnimation animationWithKeyPath:@"opacity"];
        blink.values = @[@1.0, @0.0];
        blink.keyTimes = @[@0.0, @0.55];
        blink.duration = 1.0;
        blink.calculationMode = kCAAnimationDiscrete;
        blink.repeatCount = HUGE_VALF;
        blink.removedOnCompletion = NO;
        [view.caretLayer addAnimation:blink forKey:@"blink"];
        view.lastEditStamp = state.editStamp;
        view.wasVisible = YES;
    }
    [CATransaction commit];
}

void hideMacNativeToolbarBackdrop(uintptr_t hostWindowNumber) {
    if (!hostWindowNumber) return;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    if (!win || !win.contentView) return;
    for (NSView* sub in win.contentView.subviews) {
        if ([sub isKindOfClass:[SXNativeToolbarBackdropView class]]) {
            if (!sub.isHidden) sub.hidden = YES;
        }
    }
}

void syncMacNativeViewsForResize(uintptr_t hostWindowNumber,
                                 float clipX, float clipY, float clipW, float clipH,
                                 float toolbarX, float toolbarW, float toolbarTopBarH) {
    if (!hostWindowNumber) return;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    if (!win || !win.contentView) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    for (NSView* sub in win.contentView.subviews) {
        if ([sub isKindOfClass:[SXNativeWebUnderlayView class]] && !sub.isHidden) {
            if (clipW > 0.5f && clipH > 0.5f) {
                const NSRect clipRect = NSMakeRect(clipX, clipY, clipW, clipH);
                if (!NSEqualRects(sub.frame, clipRect)) sub.frame = clipRect;
            }
        } else if ([sub isKindOfClass:[SXNativeToolbarBackdropView class]] && !sub.isHidden) {
            SXNativeToolbarBackdropView* backdrop = static_cast<SXNativeToolbarBackdropView*>(sub);
            if (toolbarW > 0.5f && toolbarTopBarH > 0.5f && backdrop.initialized) {
                const float edgeH = backdrop.lastRefractive ? 26.0f : 0.0f;
                const NSRect nextFrame = NSMakeRect(toolbarX, 0.f, toolbarW, toolbarTopBarH + edgeH);
                if (!NSEqualRects(backdrop.frame, nextFrame)) {
                    backdrop.frame = nextFrame;
                    [backdrop layoutSublayersWithTopBarH:toolbarTopBarH
                                              refractive:backdrop.lastRefractive
                                                hasFixed:backdrop.lastHasFixed
                                                   frost:backdrop.lastFrost];
                    backdrop.builtSize = nextFrame.size;
                }
            }
        } else if ([sub isKindOfClass:[SXNativeChromeDropView class]] && !sub.isHidden) {
            const CGFloat rootW = win.contentView.bounds.size.width;
            const CGFloat targetH = std::max<CGFloat>(sub.frame.size.height, toolbarTopBarH);
            const NSRect nextFrame = NSMakeRect(sub.frame.origin.x, sub.frame.origin.y, rootW, targetH);
            if (!NSEqualRects(sub.frame, nextFrame)) sub.frame = nextFrame;
        }
    }
    [CATransaction commit];
}

void resizeMacNativeTabContainer(uintptr_t containerHandle, int widthPt, int heightPt) {
    if (!containerHandle) return;
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    const int w = std::max(1, widthPt);
    const int h = std::max(1, heightPt);
    container.cefWidthPt = w;
    container.cefHeightPt = h;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (container.hostedInFullscreen && container.superview) {
        if (!NSEqualRects(container.frame, container.superview.bounds))
            container.frame = container.superview.bounds;
    } else {
        const NSRect cur = container.frame;
        const NSRect next = NSMakeRect(cur.origin.x, cur.origin.y, w, h);
        if (!NSEqualRects(cur, next)) container.frame = next;
    }
    [CATransaction commit];
    syncMacNativeTabChildView(containerHandle);
}

bool syncMacNativeTabContainer(uintptr_t containerHandle, uintptr_t hostWindowNumber,
                               float clipX, float clipY, float clipW, float clipH,
                               float frameX, float frameY, float frameW, float frameH,
                               bool visible,
                               float bgR, float bgG, float bgB, float presentationScale) {
    if (!containerHandle || !hostWindowNumber) return false;
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    if (container.hostedInFullscreen) return false;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    SXNativeWebUnderlayView* underlay = ensureUnderlayForWindow(win);
    if (!underlay) return false;
    if (!visible || clipW <= 0.5f || clipH <= 0.5f || frameW <= 0.5f || frameH <= 0.5f) {
        container.hidden = YES;
        return false;
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    const bool reparenting = container.superview != underlay;
    if (reparenting) [underlay addSubview:container];
    for (NSView* sibling in underlay.subviews) {
        if (sibling != container && !sibling.isHidden) sibling.hidden = YES;
    }
    const float clampedR = std::clamp(bgR, 0.f, 1.f);
    const float clampedG = std::clamp(bgG, 0.f, 1.f);
    const float clampedB = std::clamp(bgB, 0.f, 1.f);
    const NSUInteger subCount = container.subviews.count;
    // The color cache is per tab, but the layer exposed by overscroll is
    // shared by the window. Restore it before showing a previously used tab.
    const bool bgChanged = reparenting || container.isHidden || !container.hasCachedBg ||
                           std::fabs(container.cachedBgR - clampedR) > 0.001f ||
                           std::fabs(container.cachedBgG - clampedG) > 0.001f ||
                           std::fabs(container.cachedBgB - clampedB) > 0.001f ||
                           container.cachedBgSubviewCount != subCount;
    if (bgChanged) {
        NSColor* nsBg = [NSColor colorWithSRGBRed:clampedR green:clampedG blue:clampedB alpha:1.0];
        CGColorRef cgBg = nsBg.CGColor;
        if (underlay.layer) underlay.layer.backgroundColor = cgBg;
        if (container.layer) container.layer.backgroundColor = cgBg;
        for (NSView* sub in container.subviews) {
            if (sub.layer) sub.layer.backgroundColor = cgBg;
        }
        if (win.opaque && (!win.backgroundColor || ![win.backgroundColor isEqual:nsBg])) {
            win.backgroundColor = nsBg;
        }
        container.hasCachedBg = YES;
        container.cachedBgR = clampedR;
        container.cachedBgG = clampedG;
        container.cachedBgB = clampedB;
        container.cachedBgSubviewCount = subCount;
    }
    const NSRect clipRect = NSMakeRect(clipX, clipY, clipW, clipH);
    if (!NSEqualRects(underlay.frame, clipRect)) underlay.frame = clipRect;
    // Keep Chromium at its layout size. Pinch overshoot is a visual transform,
    // otherwise each animation tick fires a resize and can move scroll anchors.
    const NSRect localFrame = NSMakeRect(frameX - clipX, frameY - clipY, frameW, frameH);
    if (!NSEqualRects(container.frame, localFrame)) container.frame = localFrame;
    CALayer* layer = container.layer;
    CATransform3D transform = CATransform3DMakeScale(presentationScale, presentationScale, 1);
    // frameX/Y already include the gesture anchor. Scale around the top left.
    transform.m41 = (presentationScale - 1) * layer.anchorPoint.x * frameW;
    transform.m42 = (presentationScale - 1) * layer.anchorPoint.y * frameH;
    if (!CATransform3DEqualToTransform(layer.sublayerTransform, transform)) {
        layer.sublayerTransform = transform;
    }
    // Hide siblings and reveal the selected child in one transaction.
    syncMacNativeTabChildView(containerHandle);
    container.hiddenNotified = NO;
    if (container.isHidden) container.hidden = NO;
    if (underlay.isHidden && !underlay.windowOccluded) underlay.hidden = NO;
    [CATransaction commit];
    [container focusCurrentWebResponderIfNeeded];
    return true;
}

void hideMacNativeWebUnderlay(uintptr_t hostWindowNumber) {
    if (!hostWindowNumber) return;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    if (!win || !win.contentView) return;
    for (NSView* sub in win.contentView.subviews) {
        if ([sub isKindOfClass:[SXNativeWebUnderlayView class]] ||
            [sub isKindOfClass:[SXTabPreviewGlassView class]] ||
            [sub isKindOfClass:[SXTabPreviewShadowView class]]) {
            if (!sub.isHidden) sub.hidden = YES;
        } else if ([sub isKindOfClass:[SXNativeToolbarBackdropView class]]) {
            if (!sub.isHidden) sub.hidden = YES;
        }
    }
}

float macWindowBackingScaleFactor(uintptr_t hostWindowNumber) {
    if (!hostWindowNumber) return 2.f;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    if (!win) return 2.f;
    const CGFloat scale = win.backingScaleFactor;
    return scale >= 1.0 ? static_cast<float>(scale) : 2.f;
}

void attachMacNativeTabContainerToFullscreenView(uintptr_t containerHandle, void* nsFullscreenView) {
    if (!containerHandle || !nsFullscreenView) return;
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    NSView* host = static_cast<NSView*>(nsFullscreenView);
    container.layer.sublayerTransform = CATransform3DIdentity;
    container.hostedInFullscreen = YES;
    container.fullscreenInsetSuppressed = YES;
    sxApplyNativeTopInsetRecursive(container, 0.0);
    container.appliedTopContentInsetPt = 0;
    if (container.superview != host) {
        [container removeFromSuperview];
        [host addSubview:container];
    }
    container.frame = host.bounds;
    container.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    container.cefWidthPt = std::max(1, (int)std::lround(host.bounds.size.width));
    container.cefHeightPt = std::max(1, (int)std::lround(host.bounds.size.height));
    container.hidden = NO;
    syncMacNativeTabChildView(containerHandle);
    container.wantsWebFocus = YES;
    [container focusCurrentWebResponderIfNeeded];
}

void detachMacNativeTabContainerFromFullscreenView(uintptr_t containerHandle, void* nsFullscreenView) {
    if (!containerHandle) return;
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    NSView* host = static_cast<NSView*>(nsFullscreenView);
    if (!host || container.superview == host) {
        [container removeFromSuperview];
    }
    container.autoresizingMask = NSViewNotSizable;
    container.hostedInFullscreen = NO;
    container.fullscreenInsetSuppressed = NO;
    if (container.window != nil) {
        const int restored = std::max(0, container.topContentInsetPt);
        sxApplyNativeTopInsetRecursive(container, (CGFloat)restored);
        container.appliedTopContentInsetPt = restored;
    }
}

void reattachMacNativeTabContainerToWindow(uintptr_t containerHandle, uintptr_t hostWindowNumber,
                                           float clipX, float clipY, float clipW, float clipH,
                                           float frameX, float frameY, float frameW, float frameH,
                                           bool visible) {
    if (!containerHandle || !hostWindowNumber) return;
    auto block = ^{
        SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
        NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
        SXNativeWebUnderlayView* underlay = ensureUnderlayForWindow(win);
        if (!underlay) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (clipW > 0.5f && clipH > 0.5f) {
            const NSRect clipRect = NSMakeRect(clipX, clipY, clipW, clipH);
            if (!NSEqualRects(underlay.frame, clipRect)) underlay.frame = clipRect;
        }
        container.autoresizingMask = NSViewNotSizable;
        container.fullscreenInsetSuppressed = YES;
        container.layer.sublayerTransform = CATransform3DIdentity;
        if (frameW > 0.5f && frameH > 0.5f) {
            const NSRect localFrame = NSMakeRect(frameX - clipX, frameY - clipY, frameW, frameH);
            if (!NSEqualRects(container.frame, localFrame)) container.frame = localFrame;
            container.cefWidthPt = std::max(1, (int)std::lround(frameW));
            container.cefHeightPt = std::max(1, (int)std::lround(frameH));
        }
        [container syncChildSubviews];
        if (container.superview != underlay) {
            [container removeFromSuperview];
            [underlay addSubview:container];
        }
        container.hostedInFullscreen = NO;
        container.fullscreenInsetSuppressed = NO;
        const int restored = std::max(0, container.topContentInsetPt);
        sxApplyNativeTopInsetRecursive(container, (CGFloat)restored);
        container.appliedTopContentInsetPt = restored;
        syncMacNativeTabChildView(containerHandle);
        container.hidden = visible ? NO : YES;
        if (visible) {
            container.hiddenNotified = NO;
            underlay.windowOccluded = NO;
            underlay.hidden = NO;
        }
        [CATransaction commit];
    };
    if ([NSThread isMainThread]) block();
    else dispatch_async(dispatch_get_main_queue(), block);
}

bool detachMacNativeTabContainerFromWindow(uintptr_t containerHandle, void* cefWindowHandle) {
    __block bool stillAttached = false;
    auto block = ^{
        NSView* cefView = static_cast<NSView*>(cefWindowHandle);
        SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
        if (cefView && [cefView superview]) {
            [cefView removeFromSuperview];
        }
        if (container && [container superview]) {
            [container removeFromSuperview];
        }
        stillAttached = (cefView && cefView.window != nil) || (container && container.window != nil);
    };
    if ([NSThread isMainThread]) block();
    else dispatch_sync(dispatch_get_main_queue(), block);
    return stillAttached;
}

void macFinishWebContextPress(uintptr_t hostWindowNumber) {
    // We forward a complete click to Chromium on mouse-down. Its native menu
    // may consume the physical up, leaving the original view tracking a press.
    // Balance only the initiating responder, without posting another OS click.
    NSEvent* down = NSApp.currentEvent;
    const bool right = down.type == NSEventTypeRightMouseDown;
    if (!right && !(down.type == NSEventTypeLeftMouseDown &&
                    (down.modifierFlags & NSEventModifierFlagControl))) return;
    NSWindow* window = down.window;
    if (!hostWindowNumber || window.windowNumber != static_cast<NSInteger>(hostWindowNumber)) return;
    NSResponder* target = window.firstResponder;
    if (![target isKindOfClass:NSView.class] || [(NSView*)target window] != window) return;
    NSEvent* up = [NSEvent mouseEventWithType:right ? NSEventTypeRightMouseUp : NSEventTypeLeftMouseUp
        location:down.locationInWindow modifierFlags:down.modifierFlags timestamp:down.timestamp
        windowNumber:down.windowNumber context:nil eventNumber:down.eventNumber clickCount:down.clickCount pressure:0];
    if (right) [target rightMouseUp:up];
    else [target mouseUp:up];
}

void macScreenPointForBrowserPoint(uintptr_t containerHandle, int x, int y, float& outScreenX, float& outScreenY) {
    outScreenX = static_cast<float>(x);
    outScreenY = static_cast<float>(y);
    if (!containerHandle) return;
    auto block = ^(float* sx, float* sy) {
        SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
        NSWindow* win = container ? container.window : nil;
        if (!win) return;
        NSPoint winPt = [container convertPoint:NSMakePoint(x, y) toView:nil];
        NSPoint appKitScreen = [win convertPointToScreen:winPt];
        CGFloat primaryH = 0.0;
        NSArray<NSScreen*>* screens = [NSScreen screens];
        if (screens.count > 0) primaryH = screens.firstObject.frame.size.height;
        *sx = static_cast<float>(appKitScreen.x);
        *sy = static_cast<float>(primaryH > 0.0 ? (primaryH - appKitScreen.y) : appKitScreen.y);
    };
    if ([NSThread isMainThread]) {
        block(&outScreenX, &outScreenY);
    } else {
        __block float sx = outScreenX;
        __block float sy = outScreenY;
        dispatch_sync(dispatch_get_main_queue(), ^{ block(&sx, &sy); });
        outScreenX = sx;
        outScreenY = sy;
    }
}

static int canonicalMacKeyCodeForWindowsVk(int vk) {
    switch (vk) {
        case 'A': return 0;  case 'S': return 1;  case 'D': return 2;  case 'F': return 3;
        case 'H': return 4;  case 'G': return 5;  case 'Z': return 6;  case 'X': return 7;
        case 'C': return 8;  case 'V': return 9;  case 'B': return 11; case 'Q': return 12;
        case 'W': return 13; case 'E': return 14; case 'R': return 15; case 'Y': return 16;
        case 'T': return 17; case '1': return 18; case '2': return 19; case '3': return 20;
        case '4': return 21; case '6': return 22; case '5': return 23; case '9': return 25;
        case '7': return 26; case '8': return 28; case '0': return 29; case 'O': return 31;
        case 'U': return 32; case 'I': return 34; case 'P': return 35; case 'L': return 37;
        case 'J': return 38; case 'K': return 40; case 'N': return 45; case 'M': return 46;
        case 0x08: return 51;  // Backspace
        case 0x09: return 48;  // Tab
        case 0x0D: return 36;  // Return
        case 0x1B: return 53;  // Escape
        case 0x20: return 49;  // Space
        case 0x21: return 116; // PageUp
        case 0x22: return 121; // PageDown
        case 0x23: return 119; // End
        case 0x24: return 115; // Home
        case 0x25: return 123; // Left
        case 0x26: return 126; // Up
        case 0x27: return 124; // Right
        case 0x28: return 125; // Down
        case 0x2E: return 117; // ForwardDelete
        case 0xBA: return 41;  case 0xBB: return 24; case 0xBC: return 43; case 0xBD: return 27;
        case 0xBE: return 47;  case 0xBF: return 44; case 0xC0: return 50; case 0xDB: return 33;
        case 0xDC: return 42;  case 0xDD: return 30; case 0xDE: return 39;
        default: return -1;
    }
}

bool buildMacCefKeyboardEvent(int windowsVk, uint32_t charCode, uint32_t cefMods,
                              int nativeKeyCode, bool isDown, void* outCefKeyboardInputEvent) {
    if (!outCefKeyboardInputEvent) return false;
    auto* outEv = static_cast<CefKeyboardInputEvent*>(outCefKeyboardInputEvent);
    __block bool ok = false;
    auto block = ^{
        @autoreleasepool {
            NSEvent* cur = [NSApp currentEvent];
            if (cur && (cur.type == NSEventTypeKeyDown || cur.type == NSEventTypeKeyUp) &&
                static_cast<int>(cur.keyCode) == nativeKeyCode) {
                if (CefKeyboardInputEventFromMacEvent(cur, *outEv)) {
                    outEv->type = isDown ? CEF_KEY_EVENT_RAWKEYDOWN : CEF_KEY_EVENT_KEYUP;
                    if (!isDown) outEv->modifiers &= ~static_cast<uint32_t>(CEF_EVENTFLAG_IS_REPEAT);
                    if (outEv->windows_key_code == 0 && windowsVk > 0) outEv->windows_key_code = windowsVk;
                    ok = true;
                    return;
                }
            }
            int macKc = nativeKeyCode;
            const int mapped = canonicalMacKeyCodeForWindowsVk(windowsVk);
            if (mapped >= 0 && (macKc < 0 || macKc > 126 ||
                (windowsVk >= '0' && macKc == windowsVk) ||
                (charCode >= 'a' && charCode <= 'z' && macKc == static_cast<int>(charCode)))) {
                macKc = mapped;
            }
            if (macKc < 0 || macKc > 127) macKc = (mapped >= 0) ? mapped : 0;
            NSEventModifierFlags nsMods = 0;
            if (cefMods & CEF_EVENTFLAG_SHIFT_DOWN)   nsMods |= NSEventModifierFlagShift;
            if (cefMods & CEF_EVENTFLAG_CONTROL_DOWN) nsMods |= NSEventModifierFlagControl;
            if (cefMods & CEF_EVENTFLAG_ALT_DOWN)     nsMods |= NSEventModifierFlagOption;
            if (cefMods & CEF_EVENTFLAG_COMMAND_DOWN) nsMods |= NSEventModifierFlagCommand;
            if (cefMods & CEF_EVENTFLAG_CAPS_LOCK_ON) nsMods |= NSEventModifierFlagCapsLock;
            unichar u = (charCode > 0 && charCode <= 0xFFFFu) ? static_cast<unichar>(charCode) : 0;
            if (u == 0 && windowsVk >= 'A' && windowsVk <= 'Z') {
                u = static_cast<unichar>((cefMods & CEF_EVENTFLAG_SHIFT_DOWN) ? windowsVk : (windowsVk + 32));
            }
            NSString* chars = (u != 0) ? [NSString stringWithCharacters:&u length:1] : @"";
            unichar unmodU = u;
            if (windowsVk >= 'A' && windowsVk <= 'Z') {
                unmodU = static_cast<unichar>((cefMods & CEF_EVENTFLAG_SHIFT_DOWN) ? windowsVk : (windowsVk + 32));
            }
            NSString* unmodChars = (unmodU != 0) ? [NSString stringWithCharacters:&unmodU length:1] : chars;
            NSEvent* synth = [NSEvent keyEventWithType:(isDown ? NSEventTypeKeyDown : NSEventTypeKeyUp)
                                              location:NSZeroPoint
                                         modifierFlags:nsMods
                                             timestamp:[NSProcessInfo processInfo].systemUptime
                                          windowNumber:0
                                               context:nil
                                            characters:chars
                           charactersIgnoringModifiers:unmodChars
                                             isARepeat:NO
                                               keyCode:static_cast<unsigned short>(macKc)];
            if (synth && CefKeyboardInputEventFromMacEvent(synth, *outEv)) {
                outEv->type = isDown ? CEF_KEY_EVENT_RAWKEYDOWN : CEF_KEY_EVENT_KEYUP;
                if (!isDown) outEv->modifiers &= ~static_cast<uint32_t>(CEF_EVENTFLAG_IS_REPEAT);
                if (outEv->windows_key_code == 0 && windowsVk > 0) outEv->windows_key_code = windowsVk;
                ok = true;
            }
        }
    };
    if ([NSThread isMainThread]) block();
    else dispatch_sync(dispatch_get_main_queue(), block);
    return ok;
}

#ifdef SAFARIUM_HEADLESS_TESTS
// The Metal render target is transparent over live web content. Inspect
// the actual native tint layer and backdrop in the offscreen test window.
MacTestToolbar macToolbarForTesting(uintptr_t windowNumber) {
    NSView* root = [NSApp windowWithWindowNumber:static_cast<NSInteger>(windowNumber)].contentView;
    for (NSView* child in root.subviews) {
        if (![child isKindOfClass:[SXNativeToolbarBackdropView class]] || child.hidden) continue;
        auto* view = static_cast<SXNativeToolbarBackdropView*>(child);
        CAGradientLayer* tint = view.tintLayer;
        CGColorRef color = (CGColorRef)tint.colors.firstObject;
        if (!color) return {};
        auto* rgb = [[NSColor colorWithCGColor:color] colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
        id filter = view.backdropLayer.filters.firstObject;
        const float radius = filter && !view.lastRefractive ? [[filter valueForKey:@"inputRadius"] floatValue] : 0.f;
        return {float(rgb.redComponent), float(rgb.greenComponent), float(rgb.blueComponent),
                float(rgb.alphaComponent), view.backdropLayer && !view.backdropLayer.hidden &&
                view.backdropLayer.filters.count > 0, radius, [tint animationForKey:@"colors"] != nil};
    }
    return {};
}

bool macUnderlayMatchesPageForTesting(uintptr_t windowNumber) {
    NSView* root = [NSApp windowWithWindowNumber:static_cast<NSInteger>(windowNumber)].contentView;
    for (NSView* underlay in root.subviews) {
        if (![underlay isKindOfClass:[SXNativeWebUnderlayView class]] || underlay.hidden) continue;
        for (NSView* tab in underlay.subviews) {
            if (![tab isKindOfClass:[SXNativeTabContainerView class]] || tab.hidden) continue;
            return underlay.layer.backgroundColor && tab.layer.backgroundColor &&
                   CGColorEqualToColor(underlay.layer.backgroundColor, tab.layer.backgroundColor);
        }
    }
    return false;
}

uintptr_t visibleMacPreviewForTesting(uintptr_t windowNumber, lg::Rect& box, bool* dark) {
    NSView* root = [NSApp windowWithWindowNumber:static_cast<NSInteger>(windowNumber)].contentView;
    SXTabPreviewGlassView* preview = nil;
    SXTabPreviewShadowView* shadowView = nil;
    for (NSView* child in root.subviews) {
        if ([child isKindOfClass:[SXTabPreviewGlassView class]] && !child.hidden)
            preview = static_cast<SXTabPreviewGlassView*>(child);
        if ([child isKindOfClass:[SXTabPreviewShadowView class]] && !child.hidden)
            shadowView = static_cast<SXTabPreviewShadowView*>(child);
    }
    if (!preview) {
        // The exterior shadow must always hide whenever the preview hides.
        if (shadowView) return reinterpret_cast<uintptr_t>(shadowView);
        return 0;
    }
    if (!shadowView) return 0;
    if ([preview hitTest:NSMakePoint(NSMidX(preview.frame), NSMidY(preview.frame))]) return 0;
    if ([shadowView hitTest:NSMakePoint(NSMidX(shadowView.frame), NSMidY(shadowView.frame))]) return 0;
    if (!NSContainsRect(shadowView.frame, NSInsetRect(preview.frame, -1.0, -1.0))) return 0;
    const bool isDark = [preview.appearance.name isEqualToString:NSAppearanceNameDarkAqua];
    if (preview.lightMaterial && preview.darkMaterial) {
        if (preview.lightMaterial.hidden != (isDark ? YES : NO)) return 0;
        if (preview.darkMaterial.hidden != (isDark ? NO : YES)) return 0;
    }
    if (dark) *dark = isDark;
    NSRect r = preview.frame;
    box = {float(NSMinX(r)), float(root.isFlipped ? NSMinY(r) : NSHeight(root.bounds) - NSMaxY(r)),
           float(NSWidth(r)), float(NSHeight(r))};
    return reinterpret_cast<uintptr_t>(preview);
}

// The headless harness has no NSApplication event loop to drain retained
// views. Release them before the test asks CEF to finish closing browsers.
int runMacWindowTest(const std::function<int()>& test) {
    @autoreleasepool { return test(); }
}
#endif

static NSMutableDictionary<NSNumber*, NSWindow*>* testWindowsByNumber() {
    static NSMutableDictionary<NSNumber*, NSWindow*>* dict = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ dict = [[NSMutableDictionary alloc] init]; });
    return dict;
}

uintptr_t createMacOffscreenTestWindow(int widthPt, int heightPt, bool simulateKey) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSRect screenRect = NSScreen.mainScreen ? NSScreen.mainScreen.visibleFrame : NSMakeRect(0.0, 0.0, 1440.0, 900.0);
        NSRect rect = NSMakeRect(screenRect.origin.x + 40.0, screenRect.origin.y + 40.0,
                                 std::max(200, widthPt), std::max(200, heightPt));
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        Class windowClass = NSWindow.class;
#if defined(SAFARIUM_HEADLESS_TESTS)
        if (simulateKey) windowClass = SXInlineTestWindow.class;
#endif
        NSWindow* win = [[windowClass alloc] initWithContentRect:rect
                                                    styleMask:style
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        win.releasedWhenClosed = NO;
        win.alphaValue = 0.0;
        win.ignoresMouseEvents = YES;
        win.animationBehavior = NSWindowAnimationBehaviorNone;
        [win orderBack:nil];
        NSInteger num = win.windowNumber;
        if (num > 0) testWindowsByNumber()[@(num)] = win;
        [win release];
        return num > 0 ? static_cast<uintptr_t>(num) : 0;
    }
}

void destroyMacOffscreenTestWindow(uintptr_t windowNumber) {
    if (!windowNumber) return;
    @autoreleasepool {
        NSNumber* key = @(static_cast<NSInteger>(windowNumber));
        NSWindow* win = testWindowsByNumber()[key];
        if (win) {
            [win orderOut:nil];
            [win close];
            [testWindowsByNumber() removeObjectForKey:key];
        }
    }
}

void setMacOffscreenTestWindowTitle(uintptr_t windowNumber, const std::string& title) {
    if (!windowNumber) return;
    @autoreleasepool {
        NSWindow* win = testWindowsByNumber()[@(static_cast<NSInteger>(windowNumber))];
        if (!win) win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(windowNumber)];
        if (win) win.title = [NSString stringWithUTF8String:title.c_str()] ?: @"";
    }
}

std::string macOffscreenTestWindowTitle(uintptr_t windowNumber) {
    if (!windowNumber) return {};
    @autoreleasepool {
        NSWindow* win = testWindowsByNumber()[@(static_cast<NSInteger>(windowNumber))];
        if (!win) win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(windowNumber)];
        if (!win || !win.title) return {};
        return std::string(win.title.UTF8String);
    }
}

MacTestWindowMetrics queryMacTestWindowMetrics(uintptr_t windowNumber) {
    MacTestWindowMetrics m{};
    if (!windowNumber) return m;
    @autoreleasepool {
        NSWindow* win = testWindowsByNumber()[@(static_cast<NSInteger>(windowNumber))];
        if (!win) win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(windowNumber)];
        if (!win) return m;
        m.visible = win.isVisible ? true : false;
        m.zoomed = win.isZoomed ? true : false;
        NSRect f = win.frame;
        m.x = static_cast<float>(f.origin.x);
        m.y = static_cast<float>(f.origin.y);
        m.w = static_cast<float>(f.size.width);
        m.h = static_cast<float>(f.size.height);
        m.alpha = static_cast<float>(win.alphaValue);
    }
    return m;
}

bool macProbeMenuAndWindowKeyEquivalent(uintptr_t windowNumber, unsigned short macKeyCode,
                                        char asciiChar, bool shift, bool cmd) {
    @autoreleasepool {
        NSWindow* win = testWindowsByNumber()[@(static_cast<NSInteger>(windowNumber))];
        if (!win) win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(windowNumber)];
        NSEventModifierFlags flags = 0;
        if (shift) flags |= NSEventModifierFlagShift;
        if (cmd) flags |= NSEventModifierFlagCommand;
        NSString* chars = asciiChar ? [NSString stringWithFormat:@"%c", asciiChar] : @"";
        NSString* unmod = asciiChar ? [NSString stringWithFormat:@"%c", shift ? std::toupper((unsigned char)asciiChar) : std::tolower((unsigned char)asciiChar)] : @"";
        NSEvent* ev = [NSEvent keyEventWithType:NSEventTypeKeyDown
                                       location:NSZeroPoint
                                  modifierFlags:flags
                                      timestamp:[NSProcessInfo processInfo].systemUptime
                                   windowNumber:(win ? win.windowNumber : 0)
                                        context:nil
                                     characters:chars
                    charactersIgnoringModifiers:unmod
                                      isARepeat:NO
                                        keyCode:macKeyCode];
        if (!ev) return false;
        BOOL handled = NO;
        if (win) handled = [win performKeyEquivalent:ev];
        if (!handled && NSApp.mainMenu) {
            [NSApp.mainMenu update];
            handled = [NSApp.mainMenu performKeyEquivalent:ev];
        }
        return handled ? true : false;
    }
}

bool macVerifyReopenMenuItemShortcut(std::string& outTitle, std::string& outKeyEq,
                                     bool& outHasShiftCmd, bool& outEnabled) {
    outTitle.clear();
    outKeyEq.clear();
    outHasShiftCmd = false;
    outEnabled = false;
    @autoreleasepool {
        NSMenu* main = NSApp.mainMenu;
        if (!main) return false;
        [main update];
        for (NSMenuItem* top in main.itemArray) {
            NSMenu* sub = top.submenu;
            if (!sub) continue;
            [sub update];
            if ([sub.delegate respondsToSelector:@selector(menuNeedsUpdate:)])
                [sub.delegate menuNeedsUpdate:sub];
            for (NSMenuItem* item in sub.itemArray) {
                if ([item.title hasPrefix:@"Reopen Last Closed"]) {
                    outTitle = item.title.UTF8String ? item.title.UTF8String : "";
                    outKeyEq = item.keyEquivalent.UTF8String ? item.keyEquivalent.UTF8String : "";
                    const NSEventModifierFlags mask = item.keyEquivalentModifierMask;
                    outHasShiftCmd = ((mask & NSEventModifierFlagCommand) != 0) &&
                                     ((mask & NSEventModifierFlagShift) != 0);
                    outEnabled = item.isEnabled ? true : false;
                    return true;
                }
            }
        }
    }
    return false;
}

bool macWindowDisplaySupportsHDR(uintptr_t hostWindowNumber) {
    NSScreen* screen = nil;
    if (hostWindowNumber) {
        if (NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)])
            screen = win.screen;
    }
    if (!screen) screen = [NSScreen mainScreen];
    if (!screen) return false;
    return screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1.02;
}

bool macSystemTextSelectionColor(bool darkMode, float& outR, float& outG, float& outB) {
    @autoreleasepool {
        NSAppearance* app = [NSAppearance appearanceNamed:(darkMode ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua)];
        if (!app) return false;
        __block bool ok = false;
        __block float r = 0.f, g = 0.f, b = 0.f;
        [app performAsCurrentDrawingAppearance:^{
            NSColor* srgb = [[NSColor selectedTextBackgroundColor] colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
            if (srgb) {
                r = static_cast<float>(srgb.redComponent);
                g = static_cast<float>(srgb.greenComponent);
                b = static_cast<float>(srgb.blueComponent);
                ok = true;
            }
        }];
        if (!ok) return false;
        outR = r;
        outG = g;
        outB = b;
        return true;
    }
}

bool macSystemAccentColor(bool darkMode, float& outR, float& outG, float& outB) {
    struct AccentCacheEntry {
        bool valid = false;
        bool ok = false;
        float r = 0.f, g = 0.f, b = 0.f;
    };
    static AccentCacheEntry cache[2];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        auto invalidate = ^(NSNotification*) {
            cache[0].valid = false;
            cache[1].valid = false;
        };
        [NSNotificationCenter.defaultCenter addObserverForName:NSSystemColorsDidChangeNotification
                                                        object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
        [NSDistributedNotificationCenter.defaultCenter addObserverForName:@"AppleInterfaceThemeChangedNotification"
                                                                   object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
        [NSDistributedNotificationCenter.defaultCenter addObserverForName:@"AppleColorPreferencesChangedNotification"
                                                                   object:nil queue:NSOperationQueue.mainQueue usingBlock:invalidate];
    });
    const int idx = darkMode ? 1 : 0;
    if (cache[idx].valid) {
        if (!cache[idx].ok) return false;
        outR = cache[idx].r;
        outG = cache[idx].g;
        outB = cache[idx].b;
        return true;
    }
    @autoreleasepool {
        NSAppearance* app = [NSAppearance appearanceNamed:(darkMode ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua)];
        if (!app) return false;
        __block bool ok = false;
        __block float r = 0.f, g = 0.f, b = 0.f;
        [app performAsCurrentDrawingAppearance:^{
            NSColor* srgb = [[NSColor controlAccentColor] colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
            if (srgb) {
                r = static_cast<float>(srgb.redComponent);
                g = static_cast<float>(srgb.greenComponent);
                b = static_cast<float>(srgb.blueComponent);
                ok = true;
            }
        }];
        cache[idx] = {true, ok, r, g, b};
        if (!ok) return false;
        outR = r;
        outG = g;
        outB = b;
        return true;
    }
}

std::vector<uint8_t> macRenderProfilePatternBackdropRGBA(const std::string& symbol,
                                                         int widthPt, int heightPt, float scale,
                                                         float bgR, float bgG, float bgB, bool darkMode,
                                                         int& outW, int& outH) {
    outW = outH = 0;
    if (widthPt < 8 || heightPt < 8) return {};
    const float sc = std::clamp(scale, 1.f, 2.f);
    const int wPx = std::max(8, int(std::ceil(float(widthPt) * sc)));
    const int hPx = std::max(8, int(std::ceil(float(heightPt) * sc)));
    @autoreleasepool {
        std::vector<uint8_t> rgba(size_t(wPx) * size_t(hPx) * 4u, 0);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(
            rgba.data(), size_t(wPx), size_t(hPx), 8, size_t(wPx) * 4u, cs,
            uint32_t(kCGBitmapByteOrder32Big) | uint32_t(kCGImageAlphaPremultipliedLast));
        if (!ctx) {
            CGColorSpaceRelease(cs);
            return {};
        }

        // Fill solid profile background in sRGB.
        CGContextSetRGBFillColor(ctx, std::clamp(bgR, 0.f, 1.f),
                                 std::clamp(bgG, 0.f, 1.f),
                                 std::clamp(bgB, 0.f, 1.f), 1.0);
        CGContextFillRect(ctx, CGRectMake(0, 0, wPx, hPx));

        // Render the selected SF Symbol once into a crisp offscreen CGImage.
        std::string sym = symbol;
        if (sym.rfind("sf:", 0) == 0) sym.erase(0, 3);
        if (sym.empty() || sym == "person.text.rectangle.fill" || sym == "lanyardcard.fill")
            sym = "person.crop.artframe";
        NSString* nsSym = [NSString stringWithUTF8String:sym.c_str()];
        NSImage* baseImg = nsSym ? [NSImage imageWithSystemSymbolName:nsSym accessibilityDescription:nil] : nil;
        if (!baseImg) {
            baseImg = [NSImage imageWithSystemSymbolName:@"person.fill" accessibilityDescription:nil];
        }
        if (baseImg) {
            NSImageSymbolConfiguration* sizeCfg =
                [NSImageSymbolConfiguration configurationWithPointSize:32.0 weight:NSFontWeightRegular];
            const CGFloat markAlpha = darkMode ? 0.095 : 0.21;
            NSColor* markColor = [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:markAlpha];
            NSImageSymbolConfiguration* colorCfg =
                [NSImageSymbolConfiguration configurationWithHierarchicalColor:markColor];
            NSImageSymbolConfiguration* fullCfg = [sizeCfg configurationByApplyingConfiguration:colorCfg];
            NSImage* styled = [baseImg imageWithSymbolConfiguration:fullCfg] ?: baseImg;

            const NSSize imgSz = styled.size;
            const CGFloat glyphW = std::max<CGFloat>(16.0, imgSz.width);
            const CGFloat glyphH = std::max<CGFloat>(16.0, imgSz.height);
            const int gPxW = std::max(8, int(std::ceil(glyphW * sc)));
            const int gPxH = std::max(8, int(std::ceil(glyphH * sc)));
            std::vector<uint8_t> glyphBuf(size_t(gPxW) * size_t(gPxH) * 4u, 0);
            CGContextRef gCtx = CGBitmapContextCreate(
                glyphBuf.data(), size_t(gPxW), size_t(gPxH), 8, size_t(gPxW) * 4u, cs,
                uint32_t(kCGBitmapByteOrder32Big) | uint32_t(kCGImageAlphaPremultipliedLast));
            if (gCtx) {
                NSGraphicsContext* prev = [NSGraphicsContext currentContext];
                NSGraphicsContext* nsGCtx = [NSGraphicsContext graphicsContextWithCGContext:gCtx flipped:NO];
                [NSGraphicsContext setCurrentContext:nsGCtx];
                [styled drawInRect:NSMakeRect(0, 0, gPxW, gPxH)
                          fromRect:NSZeroRect
                         operation:NSCompositingOperationSourceOver
                          fraction:1.0];
                [NSGraphicsContext setCurrentContext:prev];
                CGImageRef glyphImg = CGBitmapContextCreateImage(gCtx);
                CGContextRelease(gCtx);
                if (glyphImg) {
                    // Tile staggered brick grid matching Safari's profile Start Page.
                    const CGFloat stepX = 114.0 * sc;
                    const CGFloat stepY = 82.0 * sc;
                    const int cols = int(std::ceil(CGFloat(wPx) / stepX)) + 2;
                    const int rows = int(std::ceil(CGFloat(hPx) / stepY)) + 2;
                    for (int r = 0; r < rows; ++r) {
                        // Top-down Y converted to CGContext bottom-up Y.
                        const CGFloat topY = 20.0 * sc + CGFloat(r) * stepY;
                        const CGFloat cgCenterY = CGFloat(hPx) - topY;
                        const CGFloat xOff = (r & 1) ? (stepX * 0.5) : 0.0;
                        for (int c = -1; c < cols; ++c) {
                            const CGFloat cx = 32.0 * sc + xOff + CGFloat(c) * stepX;
                            const CGRect dst = CGRectMake(
                                std::floor(cx - CGFloat(gPxW) * 0.5),
                                std::floor(cgCenterY - CGFloat(gPxH) * 0.5),
                                CGFloat(gPxW), CGFloat(gPxH));
                            if (CGRectGetMaxX(dst) < 0 || CGRectGetMinX(dst) > wPx ||
                                CGRectGetMaxY(dst) < 0 || CGRectGetMinY(dst) > hPx) continue;
                            CGContextDrawImage(ctx, dst, glyphImg);
                        }
                    }
                    CGImageRelease(glyphImg);
                }
            }
        }
        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
        outW = wPx;
        outH = hPx;
        return rgba;
    }
}

std::vector<uint8_t> macRenderThinMonogramRGBA(const std::string& text, int sizePx) {
    if (text.empty() || sizePx <= 4) return {};
    @autoreleasepool {
        std::vector<uint8_t> rgba(size_t(sizePx) * size_t(sizePx) * 4u, 0);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        if (!cs) return {};
        CGContextRef ctx = CGBitmapContextCreate(
            rgba.data(), sizePx, sizePx, 8, sizePx * 4, cs,
            static_cast<uint32_t>(kCGImageAlphaPremultipliedLast) | static_cast<uint32_t>(kCGBitmapByteOrder32Big));
        if (!ctx) {
            CGColorSpaceRelease(cs);
            return {};
        }
        CGContextSetAllowsAntialiasing(ctx, true);
        CGContextSetShouldAntialias(ctx, true);
        CGContextSetAllowsFontSmoothing(ctx, true);
        CGContextSetShouldSmoothFonts(ctx, false);
        const CGFloat fontPx = static_cast<CGFloat>(sizePx) * (text.size() > 1 ? 0.44 : 0.605);
        // Calibrated to macOS Safari Favorites monogram stroke width (6px @ 145px icon = 4.14%).
        NSFont* font = [NSFont systemFontOfSize:fontPx weight:-0.36];
        NSString* str = [NSString stringWithUTF8String:text.c_str()];
        if (font && str) {
            NSDictionary* attrs = @{
                NSFontAttributeName: font,
                NSForegroundColorAttributeName: NSColor.whiteColor,
            };
            NSAttributedString* astr = [[NSAttributedString alloc] initWithString:str attributes:attrs];
            CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)astr);
            if (line) {
                CGRect bounds = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
                const CGFloat x = (static_cast<CGFloat>(sizePx) - bounds.size.width) * 0.5 - bounds.origin.x;
                const CGFloat y = (static_cast<CGFloat>(sizePx) - bounds.size.height) * 0.5 - bounds.origin.y;
                CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
                CGContextSetTextPosition(ctx, x, y);
                CTLineDraw(line, ctx);
                CFRelease(line);
            }
        }
        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
        return rgba;
    }
}

bool copyImagePngToMacPasteboard(const uint8_t* pngData, size_t pngSize) {
    if (!pngData || pngSize == 0) return false;
    @autoreleasepool {
        NSData* data = [NSData dataWithBytes:pngData length:pngSize];
        if (!data) return false;
        NSImage* img = [[[NSImage alloc] initWithData:data] autorelease];
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        NSPasteboardItem* item = [[[NSPasteboardItem alloc] init] autorelease];
        [item setData:data forType:NSPasteboardTypePNG];
        if (img) {
            if (NSData* tiff = [img TIFFRepresentation]) {
                [item setData:tiff forType:NSPasteboardTypeTIFF];
            }
        }
        return [pb writeObjects:@[item]] == YES;
    }
}

namespace {
struct OptionFlagsState {
    std::vector<std::pair<void*, std::function<void(bool)>>> callbacks;
    id flagsMonitor = nil;
    id resignObserver = nil;
};

OptionFlagsState& optionFlagsState() {
    static OptionFlagsState state;
    return state;
}

void notifyOptionFlags(bool held) {
    auto& state = optionFlagsState();
    auto snapshot = state.callbacks;
    for (auto& [token, cb] : snapshot) {
        if (cb) cb(held);
    }
}
} // namespace

void macRegisterOptionFlagsCallback(void* token, std::function<void(bool)> callback) {
    if (!token || !callback) return;
    auto& state = optionFlagsState();
    for (auto& entry : state.callbacks) {
        if (entry.first == token) {
            entry.second = std::move(callback);
            return;
        }
    }
    state.callbacks.emplace_back(token, std::move(callback));
    if (!state.flagsMonitor) {
        state.flagsMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskFlagsChanged
            handler:^NSEvent*(NSEvent* event) {
                const bool held = ([event modifierFlags] & NSEventModifierFlagOption) != 0;
                notifyOptionFlags(held);
                return event;
            }];
    }
    if (!state.resignObserver) {
        state.resignObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationDidResignActiveNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification*) {
                        notifyOptionFlags(false);
                    }];
    }
}

void macUnregisterOptionFlagsCallback(void* token) {
    if (!token) return;
    auto& state = optionFlagsState();
    std::erase_if(state.callbacks, [token](const auto& entry) { return entry.first == token; });
    if (state.callbacks.empty()) {
        if (state.flagsMonitor) {
            [NSEvent removeMonitor:state.flagsMonitor];
            state.flagsMonitor = nil;
        }
        if (state.resignObserver) {
            [[NSNotificationCenter defaultCenter] removeObserver:state.resignObserver];
            state.resignObserver = nil;
        }
    }
}

} // namespace safarium

@interface SXCppLookUpHighlightView : NSView
- (instancetype)initWithWordRect:(NSRect)word textLuma:(float)textLuma bgLuma:(float)bgLuma;
- (instancetype)initWithWordRect:(NSRect)word;
- (void)setPressProgress:(CGFloat)progress;
- (void)commit;
- (void)fadeOutAndRemove;
@end

// QuartzCore's CAFilter("colorMatrix") validates the exact ObjC struct type encoding name "CAColorMatrix".
struct CAColorMatrix {
    float m11, m12, m13, m14, m15;
    float m21, m22, m23, m24, m25;
    float m31, m32, m33, m34, m35;
    float m41, m42, m43, m44, m45;
};

@implementation SXCppLookUpHighlightView {
    CALayer* _fill;
    CALayer* _rim;
    CGFloat _pressTint;
    CGFloat _commitTint;
    BOOL _committed;
    BOOL _removing;
}

static const CGFloat kSXCppLookUpPressTint = 0.52;
static const CGFloat kSXCppLookUpCommitTint = 0.75;
static const CGFloat kSXCppLookUpDarkPressTint = 0.72;
static const CGFloat kSXCppLookUpDarkCommitTint = 0.98;
static const CGFloat kSXCppLookUpRimOpacity = 0.30;

- (instancetype)initWithWordRect:(NSRect)word {
    return [self initWithWordRect:word textLuma:-1.f bgLuma:-1.f];
}

- (instancetype)initWithWordRect:(NSRect)word textLuma:(float)textLuma bgLuma:(float)bgLuma {
    // Safari's force-click highlight: 3pt horizontal, 1.5pt vertical margins + 4pt rim room.
    NSRect box = NSInsetRect(word, -3.0, -1.5);
    NSRect frame = NSInsetRect(box, -4.0, -4.0);
    self = [super initWithFrame:frame];
    if (!self) return nil;
    self.wantsLayer = YES;
    self.layer.masksToBounds = NO;
    NSRect local = NSInsetRect(self.bounds, 4.0, 4.0);
    CGFloat radius = MIN(3.0, NSHeight(local) / 2.0);

    _rim = [CALayer layer];
    _rim.frame = self.bounds;
    CGPathRef boxPath = CGPathCreateWithRoundedRect(NSRectToCGRect(local), radius, radius, NULL);
    _rim.shadowPath = boxPath;
    _rim.shadowColor = NSColor.blackColor.CGColor;
    _rim.shadowRadius = 1.5;
    _rim.shadowOffset = CGSizeZero;
    _rim.shadowOpacity = 0.0;
    CAShapeLayer* outside = [CAShapeLayer layer];
    CGMutablePathRef cut = CGPathCreateMutable();
    CGPathAddRect(cut, NULL, NSRectToCGRect(self.bounds));
    CGPathAddPath(cut, NULL, boxPath);
    outside.path = cut;
    outside.fillRule = kCAFillRuleEvenOdd;
    _rim.mask = outside;
    CGPathRelease(cut);
    CGPathRelease(boxPath);

    _pressTint = kSXCppLookUpPressTint;
    _commitTint = kSXCppLookUpCommitTint;

    // On dark or mid-tone backgrounds (especially light text on dark pages), multiplyBlendMode
    // leaves the background dark and tints the text yellow instead of highlighting behind it.
    // Remap the live backdrop through CABackdropLayer + CAFilter(colorMatrix) so the background
    // becomes bright Safari yellow and the text renders in crisp dark ink in its exact webfont.
    const bool useBackdropRemap = (bgLuma >= 0.f && textLuma >= 0.f) &&
                                  (textLuma > bgLuma + 0.05f || bgLuma < 0.55f);
    Class backdropCls = useBackdropRemap ? NSClassFromString(@"CABackdropLayer") : Nil;
    Class caFilterCls = useBackdropRemap ? NSClassFromString(@"CAFilter") : Nil;
    SEL filterWithType = NSSelectorFromString(@"filterWithType:");
    if (backdropCls && caFilterCls && [caFilterCls respondsToSelector:filterWithType]) {
        const float bg = std::clamp(bgLuma, 0.f, 1.f);
        const float tx = std::clamp(textLuma, 0.f, 1.f);
        float slope = 0.f, bias = 0.f;
        if (tx > bg + 0.05f) {
            const float span = std::max(0.28f, tx - bg);
            slope = -1.f / span;
            bias = 1.f - slope * bg;
        } else {
            const float span = std::max(0.25f, bg - tx);
            slope = 1.f / span;
            bias = -slope * tx;
        }
        // Map bg -> Safari Look Up yellow (1.00, 0.94, 0.22), text -> crisp dark ink (0.06, 0.06, 0.04).
        const float rS = 0.94f * slope, gS = 0.88f * slope, bS = 0.18f * slope;
        CAColorMatrix m = {
            0.2126f * rS, 0.7152f * rS, 0.0722f * rS, 0.f, 0.06f + 0.94f * bias,
            0.2126f * gS, 0.7152f * gS, 0.0722f * gS, 0.f, 0.06f + 0.88f * bias,
            0.2126f * bS, 0.7152f * bS, 0.0722f * bS, 0.f, 0.04f + 0.18f * bias,
            0.f,          0.f,          0.f,          1.f, 0.f
        };
        id filter = ((id (*)(id, SEL, id))objc_msgSend)(caFilterCls, filterWithType, @"colorMatrix");
        if (filter) {
            [filter setValue:[NSValue valueWithBytes:&m objCType:@encode(CAColorMatrix)] forKey:@"inputColorMatrix"];
            CALayer* bd = [[[backdropCls alloc] init] autorelease];
            if ([bd respondsToSelector:NSSelectorFromString(@"setWindowServerAware:")]) {
                [bd setValue:@YES forKey:@"windowServerAware"];
            }
            if ([bd respondsToSelector:NSSelectorFromString(@"setScale:")]) {
                [bd setValue:@1.0 forKey:@"scale"];
            }
            bd.frame = NSRectToCGRect(local);
            bd.cornerRadius = radius;
            bd.masksToBounds = YES;
            bd.filters = @[filter];
            bd.opacity = 0.0;
            _fill = bd;
            _pressTint = kSXCppLookUpDarkPressTint;
            _commitTint = kSXCppLookUpDarkCommitTint;
        }
    }
    if (!_fill) {
        _fill = [CALayer layer];
        _fill.frame = NSRectToCGRect(local);
        _fill.cornerRadius = radius;
        _fill.backgroundColor = [NSColor colorWithSRGBRed:1.0 green:1.0 blue:0.0 alpha:1.0].CGColor;
        _fill.compositingFilter = @"multiplyBlendMode";
        _fill.opacity = 0.0;
    }

    [self.layer addSublayer:_rim];
    [self.layer addSublayer:_fill];
    return self;
}

- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)isFlipped { return NO; }

- (void)applyTint:(CGFloat)tint duration:(CFTimeInterval)duration {
    [CATransaction begin];
    if (duration <= 0) {
        [CATransaction setDisableActions:YES];
    } else {
        [CATransaction setAnimationDuration:duration];
        [CATransaction setAnimationTimingFunction:[CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut]];
    }
    _fill.opacity = (float)tint;
    _rim.shadowOpacity = (float)(kSXCppLookUpRimOpacity * tint / _commitTint);
    [CATransaction commit];
}

- (void)setPressProgress:(CGFloat)progress {
    if (_committed || _removing) return;
    [self applyTint:_pressTint * MAX(0.0, MIN(1.0, progress)) duration:0];
}

- (void)commit {
    if (_committed || _removing) return;
    _committed = YES;
    [self applyTint:_commitTint duration:0.12];
}

- (void)fadeOutAndRemove {
    if (_removing) return;
    _removing = YES;
    SXCppLookUpHighlightView* retained = [self retain];
    [CATransaction begin];
    [CATransaction setCompletionBlock:^{
        [retained removeFromSuperview];
        [retained release];
    }];
    [self applyTint:0 duration:0.30];
    [CATransaction commit];
}
@end

@class NSImmediateActionGestureRecognizer;
@protocol NSImmediateActionGestureRecognizerDelegate <NSGestureRecognizerDelegate>
@optional
- (void)immediateActionRecognizerWillPrepare:(NSImmediateActionGestureRecognizer*)immediateActionRecognizer;
- (void)immediateActionRecognizerWillBeginAnimation:(NSImmediateActionGestureRecognizer*)immediateActionRecognizer;
- (void)immediateActionRecognizerDidUpdateAnimation:(NSImmediateActionGestureRecognizer*)immediateActionRecognizer;
- (void)immediateActionRecognizerDidCompleteAnimation:(NSImmediateActionGestureRecognizer*)immediateActionRecognizer;
- (void)immediateActionRecognizerDidCancelAnimation:(NSImmediateActionGestureRecognizer*)immediateActionRecognizer;
@end

@interface NSImmediateActionGestureRecognizer : NSGestureRecognizer
@property(nullable, weak) id<NSImmediateActionGestureRecognizerDelegate> delegate;
@property(nullable, strong) NSViewController* animationController;
@property(readonly) CGFloat animationProgress;
@end

@interface SXCppRevealLinkHighlight : NSObject
@property(nonatomic) NSRect linkRect;
@property(nonatomic, retain) id presenter;
@property(nonatomic, retain) id presentingContext;
@property(nonatomic, copy) void (^onStop)(void);
@end

namespace safarium {
namespace {

template <typename T>
struct ObjCRef {
    T ptr = nil;
    ObjCRef() = default;
    explicit ObjCRef(T p) : ptr([p retain]) {}
    ObjCRef(const ObjCRef& o) : ptr([o.ptr retain]) {}
    ObjCRef(ObjCRef&& o) noexcept : ptr(o.ptr) { o.ptr = nil; }
    ObjCRef& operator=(const ObjCRef& o) {
        if (this != &o) {
            T next = [o.ptr retain];
            [ptr release];
            ptr = next;
        }
        return *this;
    }
    ObjCRef& operator=(ObjCRef&& o) noexcept {
        if (this != &o) {
            [ptr release];
            ptr = o.ptr;
            o.ptr = nil;
        }
        return *this;
    }
    ~ObjCRef() { [ptr release]; }
};

static SXCppLookUpHighlightView* gActiveLookUpHighlight = nil;
static SXCppRevealLinkHighlight* gActiveRevealHighlight = nil;
static BOOL gOwnLookUpCall = NO;

void setActiveLookUpHighlight(SXCppLookUpHighlightView* next) {
    if (gActiveLookUpHighlight == next) return;
    if (gActiveLookUpHighlight) {
        [gActiveLookUpHighlight fadeOutAndRemove];
        [gActiveLookUpHighlight release];
    }
    gActiveLookUpHighlight = [next retain];
}

void dismissActiveLookUpInternal() {
    if (gActiveRevealHighlight) {
        SXCppRevealLinkHighlight* reveal = gActiveRevealHighlight;
        gActiveRevealHighlight = nil;
        reveal.onStop = nil;
        id presenter = reveal.presenter;
        SEL contentChanged = NSSelectorFromString(@"contentChanged");
        if (presenter && [presenter respondsToSelector:contentChanged]) {
            ((void (*)(id, SEL))objc_msgSend)(presenter, contentChanged);
        }
        [reveal release];
    }
    setActiveLookUpHighlight(nil);
}

NSDictionary* lookUpOptionsWithoutTermIndicator() {
    static NSDictionary* options = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void* handle = dlopen("/System/Library/PrivateFrameworks/Lookup.framework/Lookup", RTLD_LAZY);
        NSString* __strong* key = handle ? (NSString* __strong*)dlsym(handle, "LUTermOptionDisableSearchTermIndicator") : NULL;
        options = (key && *key) ? [@{ *key: @YES } retain] : [@{} retain];
        void* closeSym = handle ? dlsym(handle, "LUNotificationPopoverWillClose") : NULL;
        NSString* closeName = closeSym ? *(NSString* __strong*)closeSym : nil;
        if (closeName.length) {
            [NSNotificationCenter.defaultCenter addObserverForName:closeName
                                                            object:nil
                                                             queue:NSOperationQueue.mainQueue
                                                        usingBlock:^(NSNotification*) {
                setActiveLookUpHighlight(nil);
            }];
        }
    });
    return options;
}

Class lookUpDefinitionModuleClass() {
    static Class cls = Nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dlopen("/System/Library/PrivateFrameworks/Lookup.framework/Lookup", RTLD_LAZY);
        cls = NSClassFromString(@"LULookupDefinitionModule");
    });
    return cls;
}

Class revealClass(NSString* name) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dlopen("/System/Library/PrivateFrameworks/Reveal.framework/Reveal", RTLD_LAZY);
    });
    return NSClassFromString(name);
}

NSURL* urlFromLinkString(const std::string& raw) {
    if (raw.empty()) return nil;
    NSString* linkStr = [NSString stringWithUTF8String:raw.c_str()];
    if (!linkStr || linkStr.length == 0) return nil;
    if (NSURL* u = [NSURL URLWithString:linkStr]) return u;
    NSString* encoded = [linkStr stringByAddingPercentEncodingWithAllowedCharacters:
                         [NSCharacterSet URLFragmentAllowedCharacterSet]];
    return encoded ? [NSURL URLWithString:encoded] : nil;
}

struct QuickLookEntry {
    void* token = nullptr;
    std::function<uintptr_t()> windowNumberProvider;
    std::function<void(float, float)> quickLookCallback;
    std::function<void(float, float, std::function<void(MacLookUpHit)>)> forcePrepareCallback;
    std::function<void(bool)> suppressPageClickCallback;
};

struct QuickLookState {
    std::vector<QuickLookEntry> entries;
    IMP originalQuickLookIMP = nullptr;
    IMP originalShowDefinitionIMP = nullptr;
    IMP originalMouseDownIMP = nullptr;
    IMP originalMouseDraggedIMP = nullptr;
    IMP originalMouseUpIMP = nullptr;
    bool swizzled = false;
    id eventMonitor = nil;
    bool forceLookUpOwnsPress = false;
    CFTimeInterval forceLookUpOwnsPressAt = 0.0;
    bool suppressingMouse = false;
    bool swallowNextMouseUp = false;
    uint64_t quickLookGeneration = 0;
};

QuickLookState& quickLookState() {
    static QuickLookState state;
    return state;
}

void suppressPageClickForWindow(NSWindow* win, bool suppress) {
    if (!win) return;
    const uintptr_t winNum = static_cast<uintptr_t>(win.windowNumber);
    auto snapshot = quickLookState().entries;
    for (auto& entry : snapshot) {
        if (entry.windowNumberProvider && entry.windowNumberProvider() == winNum &&
            entry.suppressPageClickCallback) {
            entry.suppressPageClickCallback(suppress);
            return;
        }
    }
}

NSView* findRWHVAtContentPoint(NSWindow* win, NSPoint contentPt) {
    if (!win || !win.contentView) return nil;
    Class rwhvCls = NSClassFromString(@"RenderWidgetHostViewCocoa");
    if (!rwhvCls) return nil;
    NSView* content = win.contentView;
    NSView* hit = [content hitTest:contentPt];
    for (NSView* v = hit; v != nil; v = v.superview) {
        if ([v isKindOfClass:rwhvCls]) return v;
    }
    NSView* found = nil;
    std::function<void(NSView*)> walk = [&](NSView* v) {
        if (!v || v.isHidden || found) return;
        if ([v isKindOfClass:rwhvCls]) {
            NSPoint p = [v convertPoint:contentPt fromView:content];
            if (NSPointInRect(p, v.bounds)) {
                found = v;
                return;
            }
        }
        for (NSView* sub in v.subviews) walk(sub);
    };
    walk(content);
    return found;
}

void cancelOpenMouseDownInWidget(NSView* widget) {
    auto& state = quickLookState();
    if (!widget || !widget.window || !state.originalMouseUpIMP) return;
    Class rwhvCls = NSClassFromString(@"RenderWidgetHostViewCocoa");
    if (!rwhvCls || ![widget isKindOfClass:rwhvCls]) return;
    Ivar iv = class_getInstanceVariable([widget class], "_hasOpenMouseDown");
    BOOL openDown = iv ? *reinterpret_cast<BOOL*>(reinterpret_cast<uint8_t*>((void*)widget) + ivar_getOffset(iv)) : NO;
    if (!openDown) return;
    // End Chromium's open mouse-down at an off-bounds point so Blink clears mouse_pressed_
    // immediately without clicking the link or wedging Chromium's cursor updates.
    NSEvent* cancelUp = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp
                                           location:NSMakePoint(-10000.0, -10000.0)
                                      modifierFlags:0
                                          timestamp:NSProcessInfo.processInfo.systemUptime
                                       windowNumber:widget.window.windowNumber
                                            context:nil
                                        eventNumber:0
                                         clickCount:1
                                           pressure:0.0];
    if (cancelUp) {
        ((void (*)(id, SEL, NSEvent*))state.originalMouseUpIMP)(widget, @selector(mouseUp:), cancelUp);
        state.swallowNextMouseUp = true;
    }
}

bool dispatchQuickLookEvent(NSWindow* win, NSEvent* event) {
    if (!win) return false;
    auto& state = quickLookState();
    if (state.forceLookUpOwnsPress) {
        state.forceLookUpOwnsPress = false;
        if (CACurrentMediaTime() - state.forceLookUpOwnsPressAt < 3.0) {
            return true;
        }
    }
    NSPoint winPt = (event && event.window == win && !NSEqualPoints(event.locationInWindow, NSZeroPoint))
        ? event.locationInWindow
        : [win convertPointFromScreen:NSEvent.mouseLocation];
    NSView* content = win.contentView;
    if (!content) return false;
    NSPoint cPt = [content convertPoint:winPt fromView:nil];
    const float topX = static_cast<float>(cPt.x);
    const float topY = static_cast<float>(content.isFlipped ? cPt.y : (NSHeight(content.bounds) - cPt.y));
    const uintptr_t winNum = static_cast<uintptr_t>(win.windowNumber);
    const BOOL pressed = (NSEvent.pressedMouseButtons & 1) != 0;
    auto snapshot = state.entries;
    for (auto& entry : snapshot) {
        if (entry.windowNumberProvider && entry.windowNumberProvider() == winNum && entry.quickLookCallback) {
            ++state.quickLookGeneration;
            if (pressed) {
                state.suppressingMouse = true;
                suppressPageClickForWindow(win, true);
            }
            entry.quickLookCallback(topX, topY);
            return true;
        }
    }
    return false;
}

void sxCppRWHVQuickLook(NSView* self, SEL _cmd, NSEvent* event) {
    if (dispatchQuickLookEvent(self.window, event)) return;
    auto& state = quickLookState();
    if (state.originalQuickLookIMP) {
        ((void (*)(id, SEL, NSEvent*))state.originalQuickLookIMP)(self, _cmd, event);
    }
}

void sxCppRWHVShowDefinition(NSView* self, SEL _cmd, NSAttributedString* string, NSPoint point) {
    auto& state = quickLookState();
    if (!gOwnLookUpCall) {
        if (state.forceLookUpOwnsPress && (CACurrentMediaTime() - state.forceLookUpOwnsPressAt < 3.0)) {
            return;
        }
    }
    if (state.originalShowDefinitionIMP) {
        ((void (*)(id, SEL, NSAttributedString*, NSPoint))state.originalShowDefinitionIMP)(self, _cmd, string, point);
    }
}

void sxCppRWHVMouseDown(NSView* self, SEL _cmd, NSEvent* event) {
    auto& state = quickLookState();
    state.suppressingMouse = false;
    state.swallowNextMouseUp = false;
    if (state.originalMouseDownIMP) {
        ((void (*)(id, SEL, NSEvent*))state.originalMouseDownIMP)(self, _cmd, event);
    }
}

void sxCppRWHVMouseDragged(NSView* self, SEL _cmd, NSEvent* event) {
    auto& state = quickLookState();
    if (state.suppressingMouse) return;
    if (state.originalMouseDraggedIMP) {
        ((void (*)(id, SEL, NSEvent*))state.originalMouseDraggedIMP)(self, _cmd, event);
    }
}

void sxCppRWHVMouseUp(NSView* self, SEL _cmd, NSEvent* event) {
    auto& state = quickLookState();
    if (state.swallowNextMouseUp) {
        state.suppressingMouse = false;
        state.swallowNextMouseUp = false;
        return;
    }
    state.suppressingMouse = false;
    if (state.originalMouseUpIMP) {
        ((void (*)(id, SEL, NSEvent*))state.originalMouseUpIMP)(self, _cmd, event);
    }
}

void installQuickLookSwizzleIfNeeded() {
    auto& state = quickLookState();
    if (state.swizzled) return;
    Class cls = NSClassFromString(@"RenderWidgetHostViewCocoa");
    if (!cls) return;
    if (Method m = class_getInstanceMethod(cls, @selector(quickLookWithEvent:))) {
        state.originalQuickLookIMP = method_getImplementation(m);
        class_replaceMethod(cls, @selector(quickLookWithEvent:), (IMP)sxCppRWHVQuickLook, method_getTypeEncoding(m));
    }
    if (Method m = class_getInstanceMethod(cls, @selector(showDefinitionForAttributedString:atPoint:))) {
        state.originalShowDefinitionIMP = method_getImplementation(m);
        class_replaceMethod(cls, @selector(showDefinitionForAttributedString:atPoint:),
                            (IMP)sxCppRWHVShowDefinition, method_getTypeEncoding(m));
    }
    if (Method m = class_getInstanceMethod(cls, @selector(mouseDown:))) {
        state.originalMouseDownIMP = method_getImplementation(m);
        class_replaceMethod(cls, @selector(mouseDown:), (IMP)sxCppRWHVMouseDown, method_getTypeEncoding(m));
    }
    if (Method m = class_getInstanceMethod(cls, @selector(mouseDragged:))) {
        state.originalMouseDraggedIMP = method_getImplementation(m);
        class_replaceMethod(cls, @selector(mouseDragged:), (IMP)sxCppRWHVMouseDragged, method_getTypeEncoding(m));
    }
    if (Method m = class_getInstanceMethod(cls, @selector(mouseUp:))) {
        state.originalMouseUpIMP = method_getImplementation(m);
        class_replaceMethod(cls, @selector(mouseUp:), (IMP)sxCppRWHVMouseUp, method_getTypeEncoding(m));
    }
    state.swizzled = true;
}

NSWindow* findWindowByNumber(uintptr_t hostWindowNumber) {
    if (hostWindowNumber != 0) {
        for (NSWindow* w in [NSApp windows]) {
            if (static_cast<uintptr_t>(w.windowNumber) == hostWindowNumber) return w;
        }
    }
    return [NSApp keyWindow] ?: [NSApp mainWindow];
}

} // namespace
} // namespace safarium

@implementation SXCppRevealLinkHighlight
+ (void)initialize {
    if (self != SXCppRevealLinkHighlight.class) return;
    safarium::revealClass(@"RVPresenter");
    Protocol* proto = objc_getProtocol("RVPresenterHighlightDelegate");
    if (proto) class_addProtocol(self, proto);
}
- (void)dealloc {
    [_presenter release];
    [_presentingContext release];
    [_onStop release];
    [super dealloc];
}
- (NSArray<NSValue*>*)revealContext:(id)context rectsForItem:(id)item {
    (void)context; (void)item;
    return @[ [NSValue valueWithRect:self.linkRect] ];
}
- (BOOL)revealContext:(id)context shouldUseDefaultHighlightForItem:(id)item { (void)context; (void)item; return NO; }
- (void)revealContext:(id)context drawRectsForItem:(id)item { (void)context; (void)item; }
- (void)revealContext:(id)context startHighlightingItem:(id)item { (void)context; (void)item; }
- (void)revealContext:(id)context highlightItem:(id)item withProgress:(CGFloat)progress { (void)context; (void)item; (void)progress; }
- (void)revealContext:(id)context completeHighlightingItem:(id)item { (void)context; (void)item; }
- (void)revealContext:(id)context stopHighlightingItem:(id)item {
    (void)context; (void)item;
    if (self.onStop) self.onStop();
}
@end

namespace safarium {
namespace {

SXCppRevealLinkHighlight* makeRevealLink(NSURL* url, NSRect rect, NSPoint pointer,
                                         NSURL* documentURL, NSView* view,
                                         id* outItem, id* outDocContext) {
    Class presenterCls = revealClass(@"RVPresenter");
    Class itemCls = revealClass(@"RVItem");
    Class contextCls = revealClass(@"RVPresentingContext");
    SEL initItem = NSSelectorFromString(@"initWithURL:rangeInContext:");
    SEL initContext = NSSelectorFromString(@"initWithPointerLocationInView:inView:highlightDelegate:");
    if (!presenterCls || ![itemCls instancesRespondToSelector:initItem] ||
        ![contextCls instancesRespondToSelector:initContext]) return nil;
    SXCppRevealLinkHighlight* hl = [[[SXCppRevealLinkHighlight alloc] init] autorelease];
    hl.linkRect = rect;
    NSString* str = url.absoluteString ?: @"";
    id item = [((id (*)(id, SEL, NSURL*, NSRange))objc_msgSend)([itemCls alloc], initItem, url, NSMakeRange(0, str.length)) autorelease];
    NSPoint clamped = NSIsEmptyRect(rect)
        ? pointer
        : NSMakePoint(fmax(NSMinX(rect), fmin(NSMaxX(rect), pointer.x)),
                      fmax(NSMinY(rect), fmin(NSMaxY(rect), pointer.y)));
    hl.presentingContext = [((id (*)(id, SEL, NSPoint, NSView*, id))objc_msgSend)([contextCls alloc], initContext, clamped, view, hl) autorelease];
    hl.presenter = [[[presenterCls alloc] init] autorelease];
    if (!item || !hl.presentingContext || !hl.presenter) return nil;
    *outItem = item;
    if (outDocContext) {
        *outDocContext = nil;
        if (documentURL) {
            Class docCls = revealClass(@"RVDocumentContext");
            SEL setURL = NSSelectorFromString(@"setDocumentURL:");
            if (docCls) {
                id doc = [[[docCls alloc] init] autorelease];
                if (doc && [doc respondsToSelector:setURL]) {
                    ((void (*)(id, SEL, NSURL*))objc_msgSend)(doc, setURL, documentURL);
                    *outDocContext = doc;
                }
            }
        }
    }
    return hl;
}
} // namespace
} // namespace safarium

@interface SXCppForceTouchLookUpDelegate : NSObject <NSImmediateActionGestureRecognizerDelegate>
@end

@implementation SXCppForceTouchLookUpDelegate {
    NSInteger _token;
    BOOL _hitTestPending;
    BOOL _hasRect;
    NSRect _pendingRectInContent;
    float _pendingTextLuma;
    float _pendingBgLuma;
    BOOL _committed;
    SXCppLookUpHighlightView* _pressHighlight;
    SXCppRevealLinkHighlight* _pendingReveal;
}

- (void)dealloc {
    [_pressHighlight release];
    [_pendingReveal release];
    [super dealloc];
}

- (void)immediateActionRecognizerWillPrepare:(NSImmediateActionGestureRecognizer*)recognizer {
    NSView* view = recognizer.view;
    NSWindow* win = view ? view.window : nil;
    NSView* content = win ? win.contentView : nil;
    if (!win || !content) return;

    NSPoint locInView = [recognizer locationInView:view];
    NSPoint cPt = (view == content) ? locInView : [content convertPoint:locInView fromView:view];

    if (const char* e = std::getenv("SAFARIUM_LOOKUP_DEBUG"); e && e[0] == '1') {
        std::fprintf(stderr, "[lk-del] willPrepare state=%ld loc=(%.1f,%.1f) view=%s\n",
                     (long)recognizer.state, locInView.x, locInView.y, NSStringFromClass([view class]).UTF8String);
    }
    auto& state = safarium::quickLookState();
    state.forceLookUpOwnsPress = false;
    NSInteger tok = ++_token;
    const uint64_t qlGen = state.quickLookGeneration;
    recognizer.animationController = nil;
    _hasRect = NO;
    _committed = NO;
    [_pendingReveal release];
    _pendingReveal = nil;
    if (_pressHighlight) {
        [_pressHighlight fadeOutAndRemove];
        [_pressHighlight release];
        _pressHighlight = nil;
    }
    _hitTestPending = YES;

    const float topX = static_cast<float>(cPt.x);
    const float topY = static_cast<float>(content.isFlipped ? cPt.y : (NSHeight(content.bounds) - cPt.y));
    const uintptr_t winNum = static_cast<uintptr_t>(win.windowNumber);
    auto snapshot = state.entries;
    bool dispatched = false;
    for (auto& entry : snapshot) {
        if (entry.windowNumberProvider && entry.windowNumberProvider() == winNum && entry.forcePrepareCallback) {
            dispatched = true;
            safarium::ObjCRef<SXCppForceTouchLookUpDelegate*> selfRef(self);
            safarium::ObjCRef<NSImmediateActionGestureRecognizer*> recRef(recognizer);
            safarium::ObjCRef<NSView*> viewRef(view);
            safarium::ObjCRef<NSView*> contentRef(content);
            entry.forcePrepareCallback(topX, topY, [selfRef, recRef, viewRef, contentRef, locInView, tok, qlGen](safarium::MacLookUpHit hit) {
                SXCppForceTouchLookUpDelegate* del = selfRef.ptr;
                NSImmediateActionGestureRecognizer* rec = recRef.ptr;
                NSView* v = viewRef.ptr;
                NSView* cont = contentRef.ptr;
                const bool dbg = [] { const char* e = std::getenv("SAFARIUM_LOOKUP_DEBUG"); return e && e[0] == '1'; }();
                if (dbg) {
                    std::fprintf(stderr, "[lk-del-cb] tok=%ld/%ld state=%ld link=%s term=%s rect=(%.1f,%.1f,%.1f,%.1f)\n",
                                 (long)tok, (long)(del ? del->_token : -1), (long)(rec ? rec.state : -1),
                                 hit.linkUrl.c_str(), hit.term.c_str(), hit.rectX, hit.rectY, hit.rectW, hit.rectH);
                }
                if (!del || tok != del->_token) return;
                del->_hitTestPending = NO;
                if (qlGen != safarium::quickLookState().quickLookGeneration) return;
                if (!rec || !v || !cont || !v.window) return;
                if (hit.rectW <= 1.f || hit.rectH <= 1.f) return;
                if (rec.state == NSGestureRecognizerStateCancelled ||
                    rec.state == NSGestureRecognizerStateFailed) return;

                NSRect rectInContent = NSMakeRect(
                    hit.rectX,
                    cont.isFlipped ? hit.rectY : (NSHeight(cont.bounds) - (hit.rectY + hit.rectH)),
                    hit.rectW, hit.rectH);
                NSRect rectInView = (v == cont) ? rectInContent : [v convertRect:rectInContent fromView:cont];

                if (!hit.linkUrl.empty()) {
                    NSURL* url = safarium::urlFromLinkString(hit.linkUrl);
                    NSURL* docUrl = safarium::urlFromLinkString(hit.documentUrl);
                    id item = nil, docCtx = nil;
                    SXCppRevealLinkHighlight* reveal = url ? safarium::makeRevealLink(url, rectInView, locInView, docUrl, v, &item, &docCtx) : nil;
                    SEL makeSel = NSSelectorFromString(@"animationControllerForItem:documentContext:presentingContext:options:");
                    if (!reveal || ![reveal.presenter respondsToSelector:makeSel]) {
                        if (dbg) std::fprintf(stderr, "[lk-del-cb] reveal nil or no makeSel\n");
                        return;
                    }
                    id controller = ((id (*)(id, SEL, id, id, id, NSDictionary*))objc_msgSend)(
                        reveal.presenter, makeSel, item, docCtx, reveal.presentingContext, @{});
                    if (dbg) std::fprintf(stderr, "[lk-del-cb] link controller=%s\n", controller ? NSStringFromClass([controller class]).UTF8String : "nil");
                    if (!controller) return;
                    [del->_pendingReveal release];
                    del->_pendingReveal = [reveal retain];
                    del->_pendingRectInContent = rectInContent;
                    del->_pendingTextLuma = hit.textLuma;
                    del->_pendingBgLuma = hit.bgLuma;
                    del->_hasRect = YES;
                    rec.animationController = controller;
                    return;
                }
                if (hit.term.empty()) return;
                NSString* str = [NSString stringWithUTF8String:hit.term.c_str()];
                if (!str || str.length == 0) return;
                Class lookup = safarium::lookUpDefinitionModuleClass();
                SEL sel = NSSelectorFromString(@"lookupAnimationControllerForTerm:relativeToRect:ofView:options:");
                if (!lookup || ![lookup respondsToSelector:sel]) return;
                NSDictionary* attrs = @{ NSFontAttributeName: [NSFont systemFontOfSize:15.0] };
                NSAttributedString* attr = [[[NSAttributedString alloc] initWithString:str attributes:attrs] autorelease];
                id controller = ((id (*)(id, SEL, NSAttributedString*, NSRect, NSView*, NSDictionary*))objc_msgSend)(
                    lookup, sel, attr, rectInView, v, safarium::lookUpOptionsWithoutTermIndicator());
                if (dbg) std::fprintf(stderr, "[lk-del-cb] word controller=%s\n", controller ? NSStringFromClass([controller class]).UTF8String : "nil");
                if (!controller) return;
                [del->_pendingReveal release];
                del->_pendingReveal = nil;
                del->_pendingRectInContent = rectInContent;
                del->_pendingTextLuma = hit.textLuma;
                del->_pendingBgLuma = hit.bgLuma;
                del->_hasRect = YES;
                rec.animationController = controller;
            });
            break;
        }
    }
    if (!dispatched) _hitTestPending = NO;
}

- (void)immediateActionRecognizerWillBeginAnimation:(NSImmediateActionGestureRecognizer*)recognizer {
    const bool dbg = [] { const char* e = std::getenv("SAFARIUM_LOOKUP_DEBUG"); return e && e[0] == '1'; }();
    if (dbg) std::fprintf(stderr, "[lk-del] willBegin pending=%d ctrl=%d\n", (int)_hitTestPending, (int)(recognizer.animationController != nil));
    if (_hitTestPending) {
        NSDate* deadline = [NSDate dateWithTimeIntervalSinceNow:0.25];
        while (_hitTestPending && [deadline timeIntervalSinceNow] > 0) {
            safarium::WebEngine::shared().pumpMessageLoop();
            [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.004]];
        }
    }
    if (dbg) std::fprintf(stderr, "[lk-del] willBegin afterWait pending=%d ctrl=%d hasRect=%d\n", (int)_hitTestPending, (int)(recognizer.animationController != nil), (int)_hasRect);
    if (!recognizer.animationController || !_hasRect) return;
    NSWindow* win = recognizer.view.window;
    NSView* content = win ? win.contentView : nil;
    if (!win || !content) return;

    SXCppRevealLinkHighlight* pendingReveal = _pendingReveal;
    _pendingReveal = nil;
    NSRect highlightRect = _pendingRectInContent;
    _hasRect = NO;

    safarium::dismissActiveLookUpInternal();

    auto& state = safarium::quickLookState();
    state.forceLookUpOwnsPress = true;
    state.forceLookUpOwnsPressAt = CACurrentMediaTime();
    state.suppressingMouse = true;
    state.swallowNextMouseUp = false;
    safarium::suppressPageClickForWindow(win, true);

    SXCppLookUpHighlightView* hl = [[SXCppLookUpHighlightView alloc] initWithWordRect:highlightRect
                                                                             textLuma:_pendingTextLuma
                                                                               bgLuma:_pendingBgLuma];
    [content addSubview:hl positioned:NSWindowAbove relativeTo:nil];
    [_pressHighlight release];
    _pressHighlight = [hl retain];
    safarium::setActiveLookUpHighlight(hl);
    [hl release];

    if (pendingReveal) {
        safarium::gActiveRevealHighlight = pendingReveal; // transfer retained ownership
        SXCppLookUpHighlightView* targetHl = _pressHighlight;
        SXCppRevealLinkHighlight* targetReveal = pendingReveal;
        pendingReveal.onStop = ^{
            if (safarium::gActiveLookUpHighlight == targetHl) {
                safarium::setActiveLookUpHighlight(nil);
            }
            if (safarium::gActiveRevealHighlight == targetReveal) {
                safarium::gActiveRevealHighlight = nil;
                [targetReveal release];
            }
        };
    }
}

- (void)immediateActionRecognizerDidUpdateAnimation:(NSImmediateActionGestureRecognizer*)recognizer {
    if (_pressHighlight) [_pressHighlight setPressProgress:recognizer.animationProgress];
}

- (void)immediateActionRecognizerDidCompleteAnimation:(NSImmediateActionGestureRecognizer*)recognizer {
    _committed = YES;
    if (_pressHighlight) {
        [_pressHighlight commit];
        [_pressHighlight release];
        _pressHighlight = nil;
    }
    NSWindow* win = recognizer.view.window;
    safarium::suppressPageClickForWindow(win, true);
    safarium::cancelOpenMouseDownInWidget(recognizer.view);
}

- (void)immediateActionRecognizerDidCancelAnimation:(NSImmediateActionGestureRecognizer*)recognizer {
    NSWindow* win = recognizer.view.window;
    [_pendingReveal release];
    _pendingReveal = nil;
    _hasRect = NO;
    auto& state = safarium::quickLookState();
    if (!_committed) {
        state.forceLookUpOwnsPress = false;
        state.suppressingMouse = false;
        state.swallowNextMouseUp = false;
        safarium::suppressPageClickForWindow(win, false);
        safarium::dismissActiveLookUpInternal();
        if (_pressHighlight) {
            [_pressHighlight fadeOutAndRemove];
            [_pressHighlight release];
            _pressHighlight = nil;
        }
    } else if (!(NSEvent.pressedMouseButtons & 1)) {
        state.suppressingMouse = false;
        state.swallowNextMouseUp = false;
    }
}
@end

namespace safarium {
namespace {
static const void* kSXCppForceTouchRecognizerKey = &kSXCppForceTouchRecognizerKey;
static const void* kSXCppForceTouchDelegateKey = &kSXCppForceTouchDelegateKey;

void installForceTouchRecognizerOnView(NSView* view) {
    if (!view || objc_getAssociatedObject(view, kSXCppForceTouchRecognizerKey)) return;
    Class recognizerCls = NSClassFromString(@"NSImmediateActionGestureRecognizer");
    if (!recognizerCls) return;
    SXCppForceTouchLookUpDelegate* del = [[[SXCppForceTouchLookUpDelegate alloc] init] autorelease];
    NSImmediateActionGestureRecognizer* rec = [[[recognizerCls alloc] init] autorelease];
    rec.delegate = del;
    rec.delaysPrimaryMouseButtonEvents = NO;
    [view addGestureRecognizer:rec];
    objc_setAssociatedObject(view, kSXCppForceTouchDelegateKey, del, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    objc_setAssociatedObject(view, kSXCppForceTouchRecognizerKey, rec, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

void installForceTouchRecognizersForWindow(NSWindow* win) {
    if (!win || !win.contentView) return;
    installQuickLookSwizzleIfNeeded();
    // In SafariumCPP, SXNativeWebUnderlayView returns nil from hitTest:, so all AppKit
    // mouse & Force Touch gestures land on win.contentView (GlassMetalView). Install
    // exactly one recognizer there so two recognizers never race on the same press.
    installForceTouchRecognizerOnView(win.contentView);
}
} // namespace

void macDismissLookUp() {
    @autoreleasepool {
        dismissActiveLookUpInternal();
    }
}

void macClearLookUpMouseSuppression(uintptr_t hostWindowNumber) {
    @autoreleasepool {
        auto& state = quickLookState();
        state.suppressingMouse = false;
        state.swallowNextMouseUp = false;
        if (NSWindow* win = findWindowByNumber(hostWindowNumber)) {
            suppressPageClickForWindow(win, false);
        }
    }
}

void macShowLookUp(uintptr_t hostWindowNumber, const std::string& text,
                   float rectX, float rectY, float rectW, float rectH,
                   float fallbackX, float fallbackY,
                   float textLuma, float bgLuma) {
    if (text.empty()) {
        macClearLookUpMouseSuppression(hostWindowNumber);
        return;
    }
    @autoreleasepool {
        installQuickLookSwizzleIfNeeded();
        NSString* str = [NSString stringWithUTF8String:text.c_str()];
        if (!str || str.length == 0) {
            macClearLookUpMouseSuppression(hostWindowNumber);
            return;
        }
        NSWindow* win = findWindowByNumber(hostWindowNumber);
        NSView* content = win ? win.contentView : nil;
        if (!content) return;
        dismissActiveLookUpInternal();

        NSPoint cPt = NSMakePoint(fallbackX,
                                  content.isFlipped ? fallbackY : (NSHeight(content.bounds) - fallbackY));
        if ((NSEvent.pressedMouseButtons & 1) != 0) {
            suppressPageClickForWindow(win, true);
            if (NSView* rwhv = findRWHVAtContentPoint(win, cPt)) cancelOpenMouseDownInWidget(rwhv);
        }
        NSView* targetView = content;
        NSDictionary* attrs = @{ NSFontAttributeName: [NSFont systemFontOfSize:15.0] };
        NSAttributedString* attr = [[[NSAttributedString alloc] initWithString:str attributes:attrs] autorelease];

        Class lookup = lookUpDefinitionModuleClass();
        SEL showSel = NSSelectorFromString(@"showDefinitionForTerm:relativeToRect:ofView:options:");
        if (rectW > 1.f && rectH > 1.f && lookup && [lookup respondsToSelector:showSel]) {
            NSRect rectInContent = NSMakeRect(rectX,
                                              content.isFlipped ? rectY : (NSHeight(content.bounds) - (rectY + rectH)),
                                              rectW, rectH);
            SXCppLookUpHighlightView* highlight = [[[SXCppLookUpHighlightView alloc] initWithWordRect:rectInContent
                                                                                             textLuma:textLuma
                                                                                               bgLuma:bgLuma] autorelease];
            [content addSubview:highlight positioned:NSWindowAbove relativeTo:nil];
            setActiveLookUpHighlight(highlight);
            [highlight commit];
            ((void (*)(id, SEL, NSAttributedString*, NSRect, NSView*, NSDictionary*))objc_msgSend)(
                lookup, showSel, attr, rectInContent, targetView, lookUpOptionsWithoutTermIndicator());
            return;
        }
        gOwnLookUpCall = YES;
        [targetView showDefinitionForAttributedString:attr atPoint:cPt];
        gOwnLookUpCall = NO;
    }
}

void macShowLookUpLink(uintptr_t hostWindowNumber, const std::string& linkUrl,
                       const std::string& documentUrl,
                       float rectX, float rectY, float rectW, float rectH,
                       float pointerX, float pointerY,
                       float textLuma, float bgLuma) {
    if (linkUrl.empty() || rectW <= 1.f || rectH <= 1.f) {
        macClearLookUpMouseSuppression(hostWindowNumber);
        return;
    }
    @autoreleasepool {
        installQuickLookSwizzleIfNeeded();
        NSWindow* win = findWindowByNumber(hostWindowNumber);
        NSView* content = win ? win.contentView : nil;
        if (!content) return;
        NSURL* url = urlFromLinkString(linkUrl);
        if (!url) {
            macClearLookUpMouseSuppression(hostWindowNumber);
            return;
        }
        NSURL* docUrl = urlFromLinkString(documentUrl);
        NSRect rectInContent = NSMakeRect(rectX,
                                          content.isFlipped ? rectY : (NSHeight(content.bounds) - (rectY + rectH)),
                                          rectW, rectH);
        NSPoint ptInContent = NSMakePoint(pointerX,
                                          content.isFlipped ? pointerY : (NSHeight(content.bounds) - pointerY));

        id item = nil, docCtx = nil;
        SXCppRevealLinkHighlight* reveal = makeRevealLink(url, rectInContent, ptInContent, docUrl, content, &item, &docCtx);
        SEL showSel = NSSelectorFromString(@"revealItem:documentContext:presentingContext:options:");
        if (!reveal || ![reveal.presenter respondsToSelector:showSel]) {
            macClearLookUpMouseSuppression(hostWindowNumber);
            return;
        }

        dismissActiveLookUpInternal();
        if ((NSEvent.pressedMouseButtons & 1) != 0) {
            suppressPageClickForWindow(win, true);
            if (NSView* rwhv = findRWHVAtContentPoint(win, ptInContent)) cancelOpenMouseDownInWidget(rwhv);
        }

        gActiveRevealHighlight = [reveal retain];
        SXCppLookUpHighlightView* hl = [[[SXCppLookUpHighlightView alloc] initWithWordRect:rectInContent
                                                                                  textLuma:textLuma
                                                                                    bgLuma:bgLuma] autorelease];
        [content addSubview:hl positioned:NSWindowAbove relativeTo:nil];
        setActiveLookUpHighlight(hl);
        [hl commit];
        SXCppLookUpHighlightView* targetHl = hl;
        SXCppRevealLinkHighlight* targetReveal = gActiveRevealHighlight;
        reveal.onStop = ^{
            if (gActiveLookUpHighlight == targetHl) {
                setActiveLookUpHighlight(nil);
            }
            if (gActiveRevealHighlight == targetReveal) {
                gActiveRevealHighlight = nil;
                [targetReveal release];
            }
        };
        ((void (*)(id, SEL, id, id, id, NSDictionary*))objc_msgSend)(
            reveal.presenter, showSel, item, docCtx, reveal.presentingContext, @{});
        if (const char* e = std::getenv("SAFARIUM_LOOKUP_DEBUG"); e && e[0] == '1') {
            std::fprintf(stderr, "[lk-reveal] url=%s rect=(%.1f,%.1f,%.1f,%.1f) pt=(%.1f,%.1f) view=%s flip=%d\n",
                         linkUrl.c_str(), rectInContent.origin.x, rectInContent.origin.y,
                         rectInContent.size.width, rectInContent.size.height,
                         ptInContent.x, ptInContent.y,
                         NSStringFromClass([content class]).UTF8String, (int)content.isFlipped);
        }
    }
}

void macRegisterQuickLookCallback(
    void* token, std::function<uintptr_t()> windowNumberProvider,
    std::function<void(float winX, float winY)> quickLookCallback,
    std::function<void(float winX, float winY, std::function<void(MacLookUpHit)>)> forcePrepareCallback,
    std::function<void(bool suppress)> suppressPageClickCallback) {
    if (!token || !windowNumberProvider || !quickLookCallback) return;
    installQuickLookSwizzleIfNeeded();
    auto& state = quickLookState();
    for (auto& entry : state.entries) {
        if (entry.token == token) {
            entry.windowNumberProvider = std::move(windowNumberProvider);
            entry.quickLookCallback = std::move(quickLookCallback);
            entry.forcePrepareCallback = std::move(forcePrepareCallback);
            entry.suppressPageClickCallback = std::move(suppressPageClickCallback);
            return;
        }
    }
    state.entries.push_back({token, std::move(windowNumberProvider),
                             std::move(quickLookCallback), std::move(forcePrepareCallback),
                             std::move(suppressPageClickCallback)});
    if (!state.eventMonitor) {
        const NSEventMask lookUpMask = NSEventMaskLeftMouseDown |
                                       NSEventMaskPressure |
                                       NSEventMaskFromType(NSEventTypeQuickLook);
        state.eventMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:lookUpMask
            handler:^NSEvent*(NSEvent* event) {
                NSWindow* win = event.window ?: ([NSApp keyWindow] ?: [NSApp mainWindow]);
                installForceTouchRecognizersForWindow(win);
                if (const char* e = std::getenv("SAFARIUM_LOOKUP_DEBUG"); e && e[0] == '1') {
            if (event.type == NSEventTypeQuickLook) {
                std::fprintf(stderr, "[lk-ev] NSEventTypeQuickLook win=%ld loc=(%.1f,%.1f)\n",
                             (long)(win ? win.windowNumber : 0), event.locationInWindow.x, event.locationInWindow.y);
            }
        }
        if (event.type == NSEventTypeQuickLook && dispatchQuickLookEvent(win, event)) return nil;
                return event;
            }];
    }
}

void macUnregisterQuickLookCallback(void* token) {
    if (!token) return;
    auto& state = quickLookState();
    std::erase_if(state.entries, [token](const QuickLookEntry& e) { return e.token == token; });
    if (state.entries.empty()) {
        dismissActiveLookUpInternal();
        if (state.eventMonitor) {
            [NSEvent removeMonitor:state.eventMonitor];
            state.eventMonitor = nil;
        }
    }
}

void macSetWindowButtonsTransparent(uintptr_t hostWindowNumber, bool transparent) {
    @autoreleasepool {
        NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
        if (!win) return;
        // AppKit can route titlebar motion away from the inactive content view.
        // Restore the window's event policy when AppKit resumes painting.
        static char enabledMouseMoves;
        if (transparent && !win.acceptsMouseMovedEvents) {
            objc_setAssociatedObject(win, &enabledMouseMoves, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            win.acceptsMouseMovedEvents = YES;
        } else if (!transparent && objc_getAssociatedObject(win, &enabledMouseMoves)) {
            win.acceptsMouseMovedEvents = NO;
            objc_setAssociatedObject(win, &enabledMouseMoves, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        // The native face may live in a hosted child. Mask the composited
        // button without changing its visibility, tracking or accessibility.
        NSString* const maskName = @"SafariumWindowButtonMask";
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        for (auto type : {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton}) {
            CALayer* layer = [win standardWindowButton:type].layer;
            if (transparent && !layer.mask) {
                CALayer* mask = [CALayer layer];
                mask.name = maskName;
                mask.frame = layer.bounds;
                mask.opacity = 0;
                layer.mask = mask;
            } else if (!transparent && [layer.mask.name isEqualToString:maskName]) {
                layer.mask = nil;
            }
        }
        [CATransaction commit];
    }
}

bool macWindowIsFullScreen(uintptr_t hostWindowNumber) {
    @autoreleasepool {
        NSWindow* win = findWindowByNumber(hostWindowNumber);
        if (win) installForceTouchRecognizersForWindow(win);
        return win && ((win.styleMask & NSWindowStyleMaskFullScreen) != 0);
    }
}

namespace {

struct FullScreenTitlebarEntry {
    void* token = nullptr;
    std::function<uintptr_t()> windowNumberProvider;
    std::function<void()> wakeCallback;
    bool allowToolbar = true;
    bool inTransition = false;
    bool hadMenuOverlap = false;
    float lastReveal = 0.f;
};

struct FullScreenTitlebarState {
    std::vector<FullScreenTitlebarEntry> entries;
    id observer = nil;
    NSTimer* timer = nil;
    double timerInterval = 0.0;
};

FullScreenTitlebarState& fullScreenTitlebarState() {
    static FullScreenTitlebarState state;
    return state;
}

static NSWindow* findFullScreenToolbarWindowFor(NSWindow* win) {
    if (!win) return nil;
    SEL origSel = NSSelectorFromString(@"_originalWindow");
    SEL tbWinSel = NSSelectorFromString(@"_windowForToolbar");
    for (NSWindow* other in [NSApp windows]) {
        if (other == win) continue;
        NSString* clsName = NSStringFromClass([other class]);
        if (![clsName containsString:@"ToolbarFullScreen"] &&
            ![clsName containsString:@"FullScreenTitlebar"]) continue;
        if ([other respondsToSelector:origSel]) {
            id orig = ((id (*)(id, SEL))objc_msgSend)(other, origSel);
            if (orig == win) return other;
            if (orig != nil) continue;
        }
        if ([other respondsToSelector:tbWinSel]) {
            id orig = ((id (*)(id, SEL))objc_msgSend)(other, tbWinSel);
            if (orig == win) return other;
            if (orig != nil) continue;
        }
        if (other.screen && win.screen && NSEqualRects(other.screen.frame, win.screen.frame)) {
            return other;
        }
    }
    return nil;
}

static void setFullScreenTitlebarChromeAlpha(NSView* root, CGFloat alpha) {
    if (!root) return;
    NSString* cls = NSStringFromClass([root class]);
    if ([cls containsString:@"TitlebarBackground"] || [cls containsString:@"TitlebarDecoration"]) {
        if (std::fabs(root.alphaValue - alpha) > 0.005) root.alphaValue = alpha;
        return;
    }
    for (NSView* sub in root.subviews) {
        setFullScreenTitlebarChromeAlpha(sub, alpha);
    }
}

static void readFullScreenToolbarReveals(NSWindow* fsWin, CGFloat* outMenuBarReveal, CGFloat* outToolbarReveal) {
    *outMenuBarReveal = 0.0;
    *outToolbarReveal = 0.0;
    if (!fsWin) return;
    NSView* cv = fsWin.contentView;
    BOOL gotCompanion = NO;
    if (cv) {
        SEL revProgSel = NSSelectorFromString(@"revealProgress");
        if ([cv respondsToSelector:revProgSel]) {
            *outToolbarReveal = ((CGFloat (*)(id, SEL))objc_msgSend)(cv, revProgSel);
            gotCompanion = YES;
        }
        SEL compSel = NSSelectorFromString(@"companionController");
        if ([cv respondsToSelector:compSel]) {
            id comp = ((id (*)(id, SEL))objc_msgSend)(cv, compSel);
            if (comp) {
                SEL mbSel = NSSelectorFromString(@"menuBarReveal");
                SEL tbSel = NSSelectorFromString(@"toolbarWindowReveal");
                if ([comp respondsToSelector:mbSel]) {
                    *outMenuBarReveal = ((CGFloat (*)(id, SEL))objc_msgSend)(comp, mbSel);
                    gotCompanion = YES;
                }
                if ([comp respondsToSelector:tbSel]) {
                    *outToolbarReveal = ((CGFloat (*)(id, SEL))objc_msgSend)(comp, tbSel);
                    gotCompanion = YES;
                }
            }
        }
    }
    if (!gotCompanion) {
        *outToolbarReveal = fsWin.visible ? fsWin.alphaValue : 0.0;
    }
}

static void restoreFullScreenToolbarChrome(NSWindow* win, FullScreenTitlebarEntry* entry) {
    if (!win) return;
    if (NSWindow* fsWin = findFullScreenToolbarWindowFor(win)) {
        NSView* root = fsWin.contentView.superview ?: fsWin.contentView;
        setFullScreenTitlebarChromeAlpha(root, 1.0);
        if (fsWin.ignoresMouseEvents) fsWin.ignoresMouseEvents = NO;
        if (std::fabs(NSWidth(fsWin.frame) - NSWidth(win.frame)) > 1.0) {
            NSRect f = fsWin.frame;
            f.origin.x = win.frame.origin.x;
            f.size.width = NSWidth(win.frame);
            [fsWin setFrame:f display:NO];
        }
    }
    if (entry && entry->hadMenuOverlap && win.contentView) {
        const NSRect full = NSMakeRect(0.0, 0.0, NSWidth(win.frame), NSHeight(win.frame));
        if (!NSEqualRects(win.contentView.frame, full)) {
            win.contentView.frame = full;
        }
        entry->hadMenuOverlap = false;
    }
}

static float syncFullScreenTitlebarWindow(NSWindow* win, FullScreenTitlebarEntry* entry, bool allowToolbar) {
    if (!win || !win.contentView) return 0.f;
    if (entry) entry->allowToolbar = allowToolbar;
    const BOOL isFs = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (!isFs || (entry && entry->inTransition)) {
        if (!isFs && entry && entry->hadMenuOverlap) {
            restoreFullScreenToolbarChrome(win, entry);
        }
        return 0.f;
    }
    if (!allowToolbar) {
        if (entry && entry->hadMenuOverlap) {
            restoreFullScreenToolbarChrome(win, entry);
        }
        return 0.f;
    }

    // Re-enable the unified NSToolbar inside native fullscreen so AppKit natively gives
    // NSToolbarFullScreenWindow the exact 52pt unified height and Tahoe traffic lights at
    // (19, 19), (42, 19), (65, 19), fading them natively with menuBarReveal/toolbarWindowReveal.
    if (win.toolbar && !win.toolbar.isVisible) {
        win.toolbar.visible = YES;
        if (win.toolbarStyle != NSWindowToolbarStyleUnified) {
            win.toolbarStyle = NSWindowToolbarStyleUnified;
        }
    }
    if (@available(macOS 11.0, *)) {
        if (win.titlebarSeparatorStyle != NSTitlebarSeparatorStyleNone) {
            win.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
        }
    }

    NSWindow* fsWin = findFullScreenToolbarWindowFor(win);
    if (!fsWin) return 0.f;

    CGFloat mbRev = 0.0, tbRev = 0.0;
    readFullScreenToolbarReveals(fsWin, &mbRev, &tbRev);
    // Use menuBarReveal when available so "Always Show Toolbar in Full Screen" (tbRev == 1)
    // does not leave the fullscreen toolbar/traffic-light pocket permanently stuck revealed.
    const CGFloat reveal = std::clamp(mbRev > 0.001 ? mbRev : (tbRev < 0.999 ? tbRev : 0.0), 0.0, 1.0);
    const BOOL revealed = reveal > 0.05;

    // Make NSToolbarFullScreenWindow transparent (non-destructively via alphaValue so
    // exiting fullscreen cleanly restores AppKit's NSTitlebarContainerView).
    if (!fsWin.titlebarAppearsTransparent) fsWin.titlebarAppearsTransparent = YES;
    if (fsWin.isOpaque) fsWin.opaque = NO;
    fsWin.backgroundColor = NSColor.clearColor;
    if (fsWin.hasShadow) fsWin.hasShadow = NO;
    if (NSView* cv = fsWin.contentView) {
        SEL compSel = NSSelectorFromString(@"companionController");
        if ([cv respondsToSelector:compSel]) {
            id comp = ((id (*)(id, SEL))objc_msgSend)(cv, compSel);
            SEL backstopSel = NSSelectorFromString(@"setNeedsOpaqueBackstop:");
            if (comp && [comp respondsToSelector:backstopSel]) {
                ((void (*)(id, SEL, BOOL))objc_msgSend)(comp, backstopSel, NO);
            }
        }
        SEL shadowSel = NSSelectorFromString(@"setShadowWeight:");
        if ([cv respondsToSelector:shadowSel]) {
            ((void (*)(id, SEL, CGFloat))objc_msgSend)(cv, shadowSel, 0.0);
        }
    }
    NSView* root = fsWin.contentView.superview ?: fsWin.contentView;
    setFullScreenTitlebarChromeAlpha(root, 0.0);

    // When hidden, pass all mouse events through to GlassMetalView.
    // When revealed, narrow ONLY the width to the 88pt traffic-light pocket (never mutating
    // height or y!) so the 3 traffic lights receive hover/click while x >= 88 clicks hit our toolbar.
    const BOOL wantIgnore = !revealed;
    if (fsWin.ignoresMouseEvents != wantIgnore) {
        fsWin.ignoresMouseEvents = wantIgnore;
    }
    constexpr CGFloat kPocketW = 88.0;
    const CGFloat wantW = revealed ? kPocketW : NSWidth(win.frame);
    if (std::fabs(NSWidth(fsWin.frame) - wantW) > 0.5) {
        NSRect f = fsWin.frame;
        f.origin.x = win.frame.origin.x;
        f.size.width = wantW;
        [fsWin setFrame:f display:NO];
    }

    // On non-notch displays where the sliding menu bar overlaps the top of win.frame,
    // offset win.contentView below the menu bar. On notch displays winTop == barTop so
    // menuOverlap is 0 and win.contentView.frame is never touched.
    const CGFloat winTop = NSMaxY(win.frame);
    const CGFloat barTop = NSMaxY(fsWin.frame);
    const CGFloat menuH = MAX(24.0, [[NSApp mainMenu] menuBarHeight]);
    const CGFloat menuOverlap = (mbRev > 0.01 && barTop < winTop - 0.5)
        ? std::clamp(winTop - barTop, 0.0, menuH)
        : 0.0;
    if (menuOverlap > 0.5 || (entry && entry->hadMenuOverlap)) {
        const NSRect target = NSMakeRect(0.0, 0.0, NSWidth(win.frame), MAX(100.0, NSHeight(win.frame) - menuOverlap));
        const NSRect cur = win.contentView.frame;
        if (std::fabs(cur.origin.x - target.origin.x) > 0.5 ||
            std::fabs(cur.origin.y - target.origin.y) > 0.5 ||
            std::fabs(cur.size.width - target.size.width) > 0.5 ||
            std::fabs(cur.size.height - target.size.height) > 0.5) {
            win.contentView.frame = target;
        }
        if (entry) entry->hadMenuOverlap = (menuOverlap > 0.5);
    }

    return static_cast<float>(reveal);
}

static void updateFullScreenTitlebarTimer();

} // namespace
} // namespace safarium

@interface SXCppFullScreenTitlebarObserver : NSObject
@end

@implementation SXCppFullScreenTitlebarObserver
- (void)handleWillEnterFullScreen:(NSNotification*)note {
    NSWindow* win = [note.object isKindOfClass:NSWindow.class] ? (NSWindow*)note.object : nil;
    if (!win) return;
    const uintptr_t num = static_cast<uintptr_t>(win.windowNumber);
    for (auto& entry : safarium::fullScreenTitlebarState().entries) {
        if (entry.windowNumberProvider && entry.windowNumberProvider() == num) {
            entry.inTransition = true;
            entry.lastReveal = 0.f;
        }
    }
}

- (void)handleDidEnterFullScreen:(NSNotification*)note {
    NSWindow* win = [note.object isKindOfClass:NSWindow.class] ? (NSWindow*)note.object : nil;
    if (!win) return;
    const uintptr_t num = static_cast<uintptr_t>(win.windowNumber);
    std::function<void()> wake;
    for (auto& entry : safarium::fullScreenTitlebarState().entries) {
        if (entry.windowNumberProvider && entry.windowNumberProvider() == num) {
            entry.inTransition = false;
            entry.lastReveal = safarium::syncFullScreenTitlebarWindow(win, &entry, entry.allowToolbar);
            wake = entry.wakeCallback;
        }
    }
    safarium::updateFullScreenTitlebarTimer();
    if (wake) wake();
}

- (void)handleWillExitFullScreen:(NSNotification*)note {
    NSWindow* win = [note.object isKindOfClass:NSWindow.class] ? (NSWindow*)note.object : nil;
    if (!win) return;
    const uintptr_t num = static_cast<uintptr_t>(win.windowNumber);
    for (auto& entry : safarium::fullScreenTitlebarState().entries) {
        if (entry.windowNumberProvider && entry.windowNumberProvider() == num) {
            entry.inTransition = true;
            safarium::restoreFullScreenToolbarChrome(win, &entry);
            entry.lastReveal = 0.f;
        }
    }
    safarium::updateFullScreenTitlebarTimer();
}

- (void)handleDidExitFullScreen:(NSNotification*)note {
    NSWindow* win = [note.object isKindOfClass:NSWindow.class] ? (NSWindow*)note.object : nil;
    if (!win) return;
    const uintptr_t num = static_cast<uintptr_t>(win.windowNumber);
    std::function<void()> wake;
    for (auto& entry : safarium::fullScreenTitlebarState().entries) {
        if (entry.windowNumberProvider && entry.windowNumberProvider() == num) {
            entry.inTransition = false;
            entry.lastReveal = 0.f;
            safarium::restoreFullScreenToolbarChrome(win, &entry);
            wake = entry.wakeCallback;
        }
    }
    if (@available(macOS 11.0, *)) {
        win.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
    }
    safarium::updateFullScreenTitlebarTimer();
    if (wake) wake();
}

- (void)handleTimerTick:(NSTimer*)timer {
    (void)timer;
    auto& state = safarium::fullScreenTitlebarState();
    bool anyFs = false;
    bool needFastPoll = false;
    const NSPoint mouse = NSEvent.mouseLocation;
    std::vector<std::function<void()>> wakes;
    for (auto& entry : state.entries) {
        const uintptr_t num = entry.windowNumberProvider ? entry.windowNumberProvider() : 0;
        NSWindow* win = num ? safarium::findWindowByNumber(num) : nil;
        if (!win) continue;
        const BOOL isFs = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
        if (!isFs) continue;
        anyFs = true;
        if (entry.inTransition) continue;
        const float rev = safarium::syncFullScreenTitlebarWindow(win, &entry, entry.allowToolbar);
        if (std::fabs(rev - entry.lastReveal) > 0.002f) {
            entry.lastReveal = rev;
            if (entry.wakeCallback) wakes.push_back(entry.wakeCallback);
        }
        const CGFloat scrTop = win.screen ? NSMaxY(win.screen.frame) : NSMaxY(win.frame);
        if (rev > 0.002f || entry.hadMenuOverlap || (scrTop - mouse.y) < 140.0) {
            needFastPoll = true;
        }
    }
    for (auto& w : wakes) w();
    const double desiredInterval = !anyFs ? 0.0 : (needFastPoll ? 0.016 : 0.100);
    if (std::fabs(desiredInterval - state.timerInterval) > 0.005) {
        safarium::updateFullScreenTitlebarTimer();
    }
}
@end

namespace safarium {
namespace {

static void updateFullScreenTitlebarTimer() {
    auto& state = fullScreenTitlebarState();
    bool anyFs = false;
    bool needFast = false;
    const NSPoint mouse = NSEvent.mouseLocation;
    for (const auto& entry : state.entries) {
        const uintptr_t num = entry.windowNumberProvider ? entry.windowNumberProvider() : 0;
        NSWindow* win = num ? findWindowByNumber(num) : nil;
        if (!win) continue;
        if ((win.styleMask & NSWindowStyleMaskFullScreen) != 0 && !entry.inTransition) {
            anyFs = true;
            const CGFloat scrTop = win.screen ? NSMaxY(win.screen.frame) : NSMaxY(win.frame);
            if (entry.lastReveal > 0.002f || entry.hadMenuOverlap || (scrTop - mouse.y) < 140.0) {
                needFast = true;
            }
        }
    }
    const double desired = !anyFs ? 0.0 : (needFast ? 0.016 : 0.100);
    if (desired <= 0.0) {
        if (state.timer) {
            [state.timer invalidate];
            [state.timer release];
            state.timer = nil;
        }
        state.timerInterval = 0.0;
        return;
    }
    if (state.timer && std::fabs(state.timerInterval - desired) < 0.005) return;
    if (state.timer) {
        [state.timer invalidate];
        [state.timer release];
        state.timer = nil;
    }
    if (!state.observer) return;
    NSTimer* t = [NSTimer timerWithTimeInterval:desired
                                         target:state.observer
                                       selector:@selector(handleTimerTick:)
                                       userInfo:nil
                                        repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:t forMode:NSRunLoopCommonModes];
    state.timer = [t retain];
    state.timerInterval = desired;
}

} // namespace

void macRegisterFullScreenTitlebar(void* token, std::function<uintptr_t()> windowNumberProvider,
                                   std::function<void()> wakeCallback) {
    if (!token || !windowNumberProvider) return;
    @autoreleasepool {
        auto& state = fullScreenTitlebarState();
        if (!state.observer) {
            SXCppFullScreenTitlebarObserver* obs = [[SXCppFullScreenTitlebarObserver alloc] init];
            state.observer = obs;
            NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
            [nc addObserver:obs selector:@selector(handleWillEnterFullScreen:)
                       name:NSWindowWillEnterFullScreenNotification object:nil];
            [nc addObserver:obs selector:@selector(handleDidEnterFullScreen:)
                       name:NSWindowDidEnterFullScreenNotification object:nil];
            [nc addObserver:obs selector:@selector(handleWillExitFullScreen:)
                       name:NSWindowWillExitFullScreenNotification object:nil];
            [nc addObserver:obs selector:@selector(handleDidExitFullScreen:)
                       name:NSWindowDidExitFullScreenNotification object:nil];
        }
        for (auto& entry : state.entries) {
            if (entry.token == token) {
                entry.windowNumberProvider = std::move(windowNumberProvider);
                entry.wakeCallback = std::move(wakeCallback);
                return;
            }
        }
        state.entries.push_back({token, std::move(windowNumberProvider), std::move(wakeCallback)});
    }
}

void macUnregisterFullScreenTitlebar(void* token) {
    if (!token) return;
    @autoreleasepool {
        auto& state = fullScreenTitlebarState();
        for (auto& entry : state.entries) {
            if (entry.token == token) {
                const uintptr_t num = entry.windowNumberProvider ? entry.windowNumberProvider() : 0;
                if (NSWindow* win = num ? findWindowByNumber(num) : nil) {
                    restoreFullScreenToolbarChrome(win, &entry);
                }
            }
        }
        std::erase_if(state.entries, [token](const FullScreenTitlebarEntry& e) { return e.token == token; });
        updateFullScreenTitlebarTimer();
        if (state.entries.empty() && state.observer) {
            [[NSNotificationCenter defaultCenter] removeObserver:state.observer];
            [state.observer release];
            state.observer = nil;
        }
    }
}

float macSyncFullScreenTitlebar(uintptr_t hostWindowNumber, bool allowToolbar) {
    @autoreleasepool {
        NSWindow* win = findWindowByNumber(hostWindowNumber);
        if (!win || !win.contentView) return 0.f;
        auto& state = fullScreenTitlebarState();
        FullScreenTitlebarEntry* found = nullptr;
        for (auto& entry : state.entries) {
            if (entry.windowNumberProvider && entry.windowNumberProvider() == hostWindowNumber) {
                found = &entry;
                break;
            }
        }
        const float rev = syncFullScreenTitlebarWindow(win, found, allowToolbar);
        if (found) found->lastReveal = rev;
        if ((win.styleMask & NSWindowStyleMaskFullScreen) != 0 && !state.timer) {
            updateFullScreenTitlebarTimer();
        }
        return rev;
    }
}

namespace {
struct WindowResizeEntry {
    void* token = nullptr;
    std::function<uintptr_t()> windowNumberProvider;
    std::function<void()> onResize;
};

struct WindowResizeState {
    std::vector<WindowResizeEntry> entries;
    id observer = nil;
    bool inCallback = false;
};

WindowResizeState& windowResizeState() {
    static WindowResizeState state;
    return state;
}
} // namespace

} // namespace safarium

@interface SXCppWindowResizeObserver : NSObject
- (void)handleWindowDidResize:(NSNotification*)note;
@end

@implementation SXCppWindowResizeObserver
- (void)handleWindowDidResize:(NSNotification*)note {
    NSWindow* win = [note.object isKindOfClass:[NSWindow class]] ? (NSWindow*)note.object : nil;
    if (!win || !win.isVisible || win.isMiniaturized) return;
    auto& state = safarium::windowResizeState();
    if (state.inCallback) return;
    const uintptr_t winNum = static_cast<uintptr_t>(win.windowNumber);
    if (!winNum) return;
    std::function<void()> cb;
    for (const auto& entry : state.entries) {
        if (entry.windowNumberProvider && entry.windowNumberProvider() == winNum) {
            cb = entry.onResize;
            break;
        }
    }
    if (!cb) return;
    state.inCallback = true;
    @try {
        cb();
    } @finally {
        state.inCallback = false;
    }
}
@end

namespace safarium {

void macRegisterWindowResizeCallback(void* token, std::function<uintptr_t()> windowNumberProvider,
                                     std::function<void()> onResize) {
    if (!token || !windowNumberProvider || !onResize) return;
    @autoreleasepool {
        auto& state = windowResizeState();
        if (!state.observer) {
            SXCppWindowResizeObserver* obs = [[SXCppWindowResizeObserver alloc] init];
            state.observer = obs;
            [[NSNotificationCenter defaultCenter] addObserver:obs
                                                     selector:@selector(handleWindowDidResize:)
                                                         name:NSWindowDidResizeNotification
                                                       object:nil];
        }
        for (auto& entry : state.entries) {
            if (entry.token == token) {
                entry.windowNumberProvider = std::move(windowNumberProvider);
                entry.onResize = std::move(onResize);
                return;
            }
        }
        state.entries.push_back({token, std::move(windowNumberProvider), std::move(onResize)});
    }
}

void macUnregisterWindowResizeCallback(void* token) {
    if (!token) return;
    @autoreleasepool {
        auto& state = windowResizeState();
        std::erase_if(state.entries, [token](const WindowResizeEntry& e) { return e.token == token; });
        if (state.entries.empty() && state.observer) {
            [[NSNotificationCenter defaultCenter] removeObserver:state.observer];
            [state.observer release];
            state.observer = nil;
        }
    }
}

} // namespace safarium

@interface SXForegroundNotificationDelegate : NSObject <UNUserNotificationCenterDelegate>
@property (nonatomic, retain) id<UNUserNotificationCenterDelegate> forwardedDelegate;
@end

@implementation SXForegroundNotificationDelegate
+ (instancetype)shared {
    static SXForegroundNotificationDelegate* inst = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ inst = [[SXForegroundNotificationDelegate alloc] init]; });
    return inst;
}
- (void)dealloc {
    [_forwardedDelegate release];
    [super dealloc];
}
- (void)userNotificationCenter:(UNUserNotificationCenter*)center
       willPresentNotification:(UNNotification*)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    UNNotificationPresentationOptions opts =
        UNNotificationPresentationOptionBanner |
        UNNotificationPresentationOptionList |
        UNNotificationPresentationOptionSound;
    completionHandler(opts);
}
- (void)userNotificationCenter:(UNUserNotificationCenter*)center
didReceiveNotificationResponse:(UNNotificationResponse*)response
         withCompletionHandler:(void (^)(void))completionHandler {
    if (_forwardedDelegate &&
        [_forwardedDelegate respondsToSelector:@selector(userNotificationCenter:didReceiveNotificationResponse:withCompletionHandler:)]) {
        [_forwardedDelegate userNotificationCenter:center
                    didReceiveNotificationResponse:response
                             withCompletionHandler:completionHandler];
        return;
    }
    completionHandler();
}
@end

namespace safarium {

std::string macEnsureNotificationForegroundDelegate() {
    @autoreleasepool {
        NSURL* bundleUrl = NSBundle.mainBundle.bundleURL;
        if (!bundleUrl || ![bundleUrl.pathExtension.lowercaseString isEqualToString:@"app"]) {
            return "not-app-bundle";
        }
        UNUserNotificationCenter* center = UNUserNotificationCenter.currentNotificationCenter;
        SXForegroundNotificationDelegate* shared = [SXForegroundNotificationDelegate shared];
        id<UNUserNotificationCenterDelegate> cur = center.delegate;
        std::string prevName = cur ? std::string(NSStringFromClass([cur class]).UTF8String ?: "unknown") : "nil";
        if (cur != shared) {
            if (cur && ![cur isKindOfClass:[SXForegroundNotificationDelegate class]]) {
                shared.forwardedDelegate = cur;
            }
            center.delegate = shared;
        }
        return prevName;
    }
}

namespace {
NSSpeechSynthesizer* sxSharedSpeechSynth() {
    static NSSpeechSynthesizer* synth = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ synth = [[NSSpeechSynthesizer alloc] initWithVoice:nil]; });
    return synth;
}

NSString* sxTextMenuPrefKey(int kind, BOOL* outDefault) {
    switch (kind) {
        case 0: *outDefault = YES; return @"WebContinuousSpellCheckingEnabled";
        case 1: *outDefault = NO;  return @"WebGrammarCheckingEnabled";
        case 2: *outDefault = NO;  return @"WebAutomaticSpellingCorrectionEnabled";
        case 3: *outDefault = YES; return @"WebSmartInsertDeleteEnabled";
        case 4: *outDefault = YES; return @"WebAutomaticQuoteSubstitutionEnabled";
        case 5: *outDefault = YES; return @"WebAutomaticDashSubstitutionEnabled";
        case 6: *outDefault = NO;  return @"WebAutomaticLinkDetectionEnabled";
        case 7: *outDefault = NO;  return @"WebAutomaticDataDetectionEnabled";
        case 8: *outDefault = YES; return @"WebAutomaticTextReplacementEnabled";
        default: *outDefault = NO; return nil;
    }
}
} // namespace

bool macIsSpeechSpeaking() {
    @autoreleasepool {
        return [sxSharedSpeechSynth() isSpeaking] ? true : false;
    }
}

void macStartSpeakingText(const std::string& text) {
    @autoreleasepool {
        if (text.empty()) return;
        NSString* str = [NSString stringWithUTF8String:text.c_str()];
        if (!str.length) return;
        NSSpeechSynthesizer* synth = sxSharedSpeechSynth();
        if ([synth isSpeaking]) [synth stopSpeaking];
        [synth startSpeakingString:str];
    }
}

void macStopSpeakingText() {
    @autoreleasepool {
        NSSpeechSynthesizer* synth = sxSharedSpeechSynth();
        if ([synth isSpeaking]) [synth stopSpeaking];
    }
}

void macShowSpellingPanel(const std::string& text) {
    @autoreleasepool {
        NSSpellChecker* checker = [NSSpellChecker sharedSpellChecker];
        NSPanel* panel = [checker spellingPanel];
        if (!text.empty()) {
            NSString* str = [NSString stringWithUTF8String:text.c_str()];
            if (str.length > 0) {
                NSRange misspelled = [checker checkSpellingOfString:str startingAt:0];
                if (misspelled.location != NSNotFound) {
                    [checker updateSpellingPanelWithMisspelledWord:[str substringWithRange:misspelled]];
                }
            }
        }
        [panel orderFront:nil];
    }
}

void macShowSubstitutionsPanel() {
    @autoreleasepool {
        if (![NSApp sendAction:@selector(orderFrontSubstitutionsPanel:) to:nil from:nil]) {
            static NSTextView* helperView = nil;
            if (!helperView) helperView = [[NSTextView alloc] initWithFrame:NSZeroRect];
            [helperView orderFrontSubstitutionsPanel:nil];
        }
    }
}

void macShowFontsPanel() {
    @autoreleasepool {
        [[NSFontManager sharedFontManager] orderFrontFontPanel:nil];
    }
}

void macShowColorsPanel() {
    @autoreleasepool {
        [[NSColorPanel sharedColorPanel] orderFront:nil];
    }
}

bool macTextMenuPref(int kind) {
    @autoreleasepool {
        BOOL defVal = NO;
        NSString* key = sxTextMenuPrefKey(kind, &defVal);
        if (!key) return false;
        NSUserDefaults* ud = [NSUserDefaults standardUserDefaults];
        if ([ud objectForKey:key] == nil) return defVal ? true : false;
        return [ud boolForKey:key] ? true : false;
    }
}

bool macToggleTextMenuPref(int kind) {
    @autoreleasepool {
        BOOL defVal = NO;
        NSString* key = sxTextMenuPrefKey(kind, &defVal);
        if (!key) return false;
        NSUserDefaults* ud = [NSUserDefaults standardUserDefaults];
        BOOL next = !([ud objectForKey:key] == nil ? defVal : [ud boolForKey:key]);
        [ud setBool:next forKey:key];
        return next ? true : false;
    }
}

} // namespace safarium

@interface SXDownloadDragSource : NSObject <NSDraggingSource>
@end

@implementation SXDownloadDragSource
- (NSDragOperation)draggingSession:(NSDraggingSession*)session
sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    return NSDragOperationCopy;
}
@end

namespace safarium {

lg::Image macTextDragPreview(uintptr_t hostWindowNumber, const std::string& text) {
    @autoreleasepool {
        NSString* title = [NSString stringWithUTF8String:text.c_str()];
        if (!title.length) return {};
        const CGFloat scale = std::max<CGFloat>(1, findWindowByNumber(hostWindowNumber).backingScaleFactor);
        auto* style = [[[NSMutableParagraphStyle alloc] init] autorelease];
        style.lineBreakMode = NSLineBreakByTruncatingTail;
        NSDictionary* attrs = @{ NSFontAttributeName: [NSFont systemFontOfSize:13],
                                 NSForegroundColorAttributeName: NSColor.labelColor,
                                 NSParagraphStyleAttributeName: style };
        const NSSize size = NSMakeSize(std::min<CGFloat>(320, std::ceil([title sizeWithAttributes:attrs].width) + 14), 24);
        const int w = int(size.width * scale), h = int(size.height * scale);
        auto* rep = [[[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr pixelsWide:w pixelsHigh:h
            bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
            bytesPerRow:4*w bitsPerPixel:32] autorelease];
        if (!rep.bitmapData) return {};
        rep.size = size;
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
        [[NSColor.controlBackgroundColor colorWithAlphaComponent:.94] setFill];
        [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(0, 0, size.width, size.height) xRadius:5 yRadius:5] fill];
        [title drawInRect:NSMakeRect(7, 3, size.width - 14, 18) withAttributes:attrs];
        [NSGraphicsContext restoreGraphicsState];
        return lg::Image::fromPixels(w, h, std::vector<uint8_t>(rep.bitmapData, rep.bitmapData + w*h*4),
                                     lg::PixelFormat::PremultipliedRGBA8);
    }
}

bool macStartFileDragSession(uintptr_t hostWindowNumber, const std::vector<std::string>& paths) {
    @autoreleasepool {
        NSEvent* event = NSApp.currentEvent;
        NSWindow* host = findWindowByNumber(hostWindowNumber);
        NSWindow* origin = event.window;
        if (!host || !origin || event.type != NSEventTypeLeftMouseDragged ||
            (origin != host && origin.parentWindow != host) || paths.empty()) return false;

        // A popover extending past the window edge receives its own drag
        // events. Keep the event, source view and preview in that coordinate space.
        NSView* view = origin.contentView;
        const NSPoint cursor = [view convertPoint:event.locationInWindow fromView:nil];
        NSMutableArray<NSDraggingItem*>* items = [NSMutableArray arrayWithCapacity:paths.size()];
        for (const auto& path : paths) {
            NSString* name = [NSString stringWithUTF8String:path.c_str()];
            if (!name.isAbsolutePath) return false;
            NSURL* file = [NSURL fileURLWithPath:name isDirectory:NO];
            auto* item = [[[NSDraggingItem alloc] initWithPasteboardWriter:file] autorelease];
            NSImage* icon = [NSWorkspace.sharedWorkspace iconForFile:name];
            [item setDraggingFrame:NSMakeRect(cursor.x - 16, cursor.y - 16, 32, 32) contents:icon];
            [items addObject:item];
        }
        static SXDownloadDragSource* source = [[SXDownloadDragSource alloc] init];
        NSDraggingSession* session = [view beginDraggingSessionWithItems:items event:event source:source];
        if (!session) return false;
        session.draggingFormation = NSDraggingFormationPile;
        session.animatesToStartingPositionsOnCancelOrFail = !NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;

        // AppKit owns the rest of this gesture, including mouse-up. Balance
        // the host's press now, while the disarmed popover still consumes it.
        NSPoint point = [host convertPointFromScreen:[origin convertPointToScreen:event.locationInWindow]];
        NSEvent* release = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:point
            modifierFlags:event.modifierFlags timestamp:event.timestamp windowNumber:host.windowNumber
            context:nil eventNumber:event.eventNumber clickCount:1 pressure:0];
        [host.contentView mouseUp:release];
        return true;
    }
}

bool macVerifyNowPlayingArtworkReplacement() {
    @autoreleasepool {
        installNowPlayingArtworkHook();
        Class centerClass = NSClassFromString(@"MPNowPlayingInfoCenter");
        Method m = centerClass ? class_getInstanceMethod(centerClass, @selector(setNowPlayingInfo:)) : nullptr;
        if (!m || method_getImplementation(m) != reinterpret_cast<IMP>(sxSetNowPlayingInfo) ||
            !nowPlayingArtworkClass || !nowPlayingArtworkKey)
            return false;

        auto makeArtwork = [](NSImage* img) -> id {
            NSImage* retained = [img retain];
            using InitFn = id (*)(id, SEL, CGSize, NSImage* (^)(CGSize));
            id art = reinterpret_cast<InitFn>(objc_msgSend)(
                [nowPlayingArtworkClass alloc], @selector(initWithBoundsSize:requestHandler:),
                img.size, ^NSImage*(CGSize) { return retained; });
            return [art autorelease];
        };

        // 1. Construct a 64x64 synthetic Chromium default product logo.
        NSBitmapImageRep* rep = [[[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:nullptr pixelsWide:64 pixelsHigh:64 bitsPerSample:8
            samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
            bytesPerRow:0 bitsPerPixel:0] autorelease];
        rep.size = NSMakeSize(64, 64);
        auto paint = [&](int x0, int y0, int x1, int y1, CGFloat r, CGFloat g, CGFloat b, CGFloat a) {
            NSColor* c = [NSColor colorWithDeviceRed:r green:g blue:b alpha:a];
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x)
                    [rep setColor:c atX:x y:y];
        };
        paint(0, 0, 63, 63, 0, 0, 0, 0);
        paint(24, 4, 40, 14, 25.0/255, 103.0/255, 211.0/255, 1);
        paint(8, 36, 20, 48, 102.0/255, 157.0/255, 247.0/255, 1);
        paint(46, 26, 58, 38, 175.0/255, 203.0/255, 250.0/255, 1);
        paint(16, 16, 48, 48, 1, 1, 1, 1);
        paint(24, 24, 40, 40, 26.0/255, 115.0/255, 233.0/255, 1);
        NSImage* chromiumLogo = [[[NSImage alloc] initWithSize:NSMakeSize(64, 64)] autorelease];
        [chromiumLogo addRepresentation:rep];
        if (!isChromiumDefaultMediaArtwork(chromiumLogo)) return false;

        id chromiumArt = makeArtwork(chromiumLogo);
        bool usedFallback = false;
        NSDictionary* replaced = sanitizeNowPlayingInfo(@{nowPlayingArtworkKey: chromiumArt}, &usedFallback);
        if (!usedFallback || !replaced || replaced[nowPlayingArtworkKey] == chromiumArt) return false;
        using ImageWithSizeFn = NSImage* (*)(id, SEL, CGSize);
        NSImage* outImg = reinterpret_cast<ImageWithSizeFn>(objc_msgSend)(
            replaced[nowPlayingArtworkKey], @selector(imageWithSize:), CGSizeMake(64, 64));
        if (!outImg || !outImg.isValid || isChromiumDefaultMediaArtwork(outImg)) return false;

        // 2. Real page artwork must pass through untouched.
        NSBitmapImageRep* thumbRep = [[[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:nullptr pixelsWide:64 pixelsHigh:64 bitsPerSample:8
            samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace
            bytesPerRow:0 bitsPerPixel:0] autorelease];
        thumbRep.size = NSMakeSize(64, 64);
        NSColor* purple = [NSColor colorWithDeviceRed:0.55 green:0.20 blue:0.75 alpha:1.0];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x)
                [thumbRep setColor:purple atX:x y:y];
        NSImage* customThumb = [[[NSImage alloc] initWithSize:NSMakeSize(64, 64)] autorelease];
        [customThumb addRepresentation:thumbRep];
        id customArt = makeArtwork(customThumb);
        bool customReplaced = false;
        NSDictionary* preserved = sanitizeNowPlayingInfo(@{nowPlayingArtworkKey: customArt}, &customReplaced);
        if (customReplaced || preserved[nowPlayingArtworkKey] != customArt) return false;
        return true;
    }
}

} // namespace safarium
