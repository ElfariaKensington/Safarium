// Shared AppKit presentation for BrowserCore and the embedded extension runtime.
#import <CoreImage/CoreImage.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <atomic>
#include "include/cef_id_mappers.h"
#include "include/cef_resource_bundle.h"

static const void *kSXStealthHiddenWindowKey = &kSXStealthHiddenWindowKey;
static const void *kSXNativeDevToolsWindowKey = &kSXNativeDevToolsWindowKey;
static const void *kSXNativeDialogProbingKey = &kSXNativeDialogProbingKey;
static const void *kSXNativeDialogReplacedKey = &kSXNativeDialogReplacedKey;
static const void *kSXNativeDialogAllowedRichKey = &kSXNativeDialogAllowedRichKey;
static const void *kSXPasskeySheetMirroredKey = &kSXPasskeySheetMirroredKey;
static std::atomic<int> gSXHiddenChromeWindowCreationDepth{0};

static BOOL SXIsWindowNativeDialogReplaced(NSWindow * _Nullable w) {
  if (!w) return NO;
  return [objc_getAssociatedObject(w, kSXNativeDialogReplacedKey) boolValue];
}

static BOOL SXIsWindowNativeDialogProbing(NSWindow * _Nullable w) {
  if (!w) return NO;
  return [objc_getAssociatedObject(w, kSXNativeDialogProbingKey) boolValue];
}

static BOOL SXIsWindowAllowedRichModal(NSWindow * _Nullable w) {
  if (!w) return NO;
  return [objc_getAssociatedObject(w, kSXNativeDialogAllowedRichKey) boolValue];
}

static BOOL SXIsWindowPasskeyMirrored(NSWindow * _Nullable w) {
  if (!w) return NO;
  return [objc_getAssociatedObject(w, kSXPasskeySheetMirroredKey) boolValue];
}

static BOOL SXIsChromiumNativeWindow(NSWindow * _Nullable w) {
  if (!w) return NO;
  NSString *cls = NSStringFromClass([w class]);
  return [cls containsString:@"NativeWidgetMacNSWindow"] ||
         [cls containsString:@"BrowserNativeWidget"] ||
         [cls containsString:@"ChromeBrowser"];
}

static BOOL SXIsDevToolsChromeWindow(NSWindow * _Nullable w) {
  if (!w) return NO;
  if ([objc_getAssociatedObject(w, kSXNativeDevToolsWindowKey) boolValue]) return YES;
  NSString *title = w.title ?: @"";
  return [title rangeOfString:@"DevTools" options:NSCaseInsensitiveSearch].location != NSNotFound;
}

static BOOL SXIsWindowStealthLocked(NSWindow * _Nullable w) {
  if (!w) return NO;
  return [objc_getAssociatedObject(w, kSXStealthHiddenWindowKey) boolValue];
}

static BOOL SXShouldStealthBlockWindow(NSWindow * _Nullable w) {
  if (!w) return NO;
  if ([objc_getAssociatedObject(w, kSXNativeDevToolsWindowKey) boolValue]) return NO;
  if (SXIsWindowStealthLocked(w)) return YES;
#if defined(SX_EMBEDDED_BROWSER_WINDOWS)
  // The embedded shell never presents a standalone browser, even before its title is set.
  NSString *cls = NSStringFromClass(w.class);
  if ([cls containsString:@"BrowserNativeWidget"] || [cls containsString:@"ChromeBrowser"]) {
    SXLockWindowPermanentlyHidden(w);
    return YES;
  }
#endif
  if (!SXIsChromiumNativeWindow(w) || SXIsDevToolsChromeWindow(w)) return NO;

  if (gSXHiddenChromeWindowCreationDepth.load(std::memory_order_acquire) > 0) {
    SXLockWindowPermanentlyHidden(w);
    return YES;
  }
  NSString *title = w.title ?: @"";
  if ([title rangeOfString:@"Extensions" options:NSCaseInsensitiveSearch].location != NSNotFound ||
      [title rangeOfString:@"Chromium" options:NSCaseInsensitiveSearch].location != NSNotFound) {
    SXLockWindowPermanentlyHidden(w);
    return YES;
  }
  return NO;
}

@interface NSWindow (SXStealthBlocker)
- (void)sx_orderWindow:(NSWindowOrderingMode)place relativeTo:(NSInteger)otherWin;
- (void)sx_makeKeyAndOrderFront:(nullable id)sender;
- (void)sx_orderFront:(nullable id)sender;
- (void)sx_orderFrontRegardless;
- (void)sx_deminiaturize:(nullable id)sender;
- (void)sx_setAlphaValue:(CGFloat)alphaValue;
- (NSRect)sx_constrainFrameRect:(NSRect)frameRect toScreen:(nullable NSScreen *)screen;
- (BOOL)sx_canBecomeKeyWindow;
- (BOOL)sx_canBecomeMainWindow;
- (BOOL)sx_isExcludedFromWindowsMenu;
@end

static NSString * _Nullable SXAXStringAttribute(id el, SEL sel) {
  if (!el || ![el respondsToSelector:sel]) return nil;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Warc-performSelector-leaks"
  id val = [el performSelector:sel];
#pragma clang diagnostic pop
  if ([val isKindOfClass:[NSString class]]) {
    NSString *trimmed = [(NSString *)val stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    return trimmed.length > 0 ? trimmed : nil;
  }
  return nil;
}

static void SXCollectChromiumDialogAX(id _Nullable el,
                                      int depth,
                                      NSHashTable *visited,
                                      NSMutableArray<NSString *> *texts,
                                      NSMutableSet<NSString *> *seenTexts,
                                      NSMutableArray<NSDictionary *> *buttons) {
  if (!el || depth > 14 || [visited containsObject:el]) return;
  [visited addObject:el];

  NSString *role = SXAXStringAttribute(el, @selector(accessibilityRole));
  if ([role isEqualToString:NSAccessibilityStaticTextRole] ||
      [role isEqualToString:@"AXHeading"]) {
    NSString *txt = SXAXStringAttribute(el, @selector(accessibilityValue))
                 ?: SXAXStringAttribute(el, @selector(accessibilityTitle))
                 ?: SXAXStringAttribute(el, @selector(accessibilityLabel));
    if (txt.length > 0 && ![seenTexts containsObject:txt]) {
      [seenTexts addObject:txt];
      [texts addObject:txt];
    }
  } else if ([role isEqualToString:NSAccessibilityButtonRole]) {
    NSString *title = SXAXStringAttribute(el, @selector(accessibilityTitle))
                   ?: SXAXStringAttribute(el, @selector(accessibilityLabel));
    if (title.length > 0) {
      [buttons addObject:@{@"title": title, @"element": el}];
    }
  }

  if ([el respondsToSelector:@selector(accessibilityChildren)]) {
    NSArray *children = [el accessibilityChildren];
    if ([children isKindOfClass:[NSArray class]]) {
      for (id child in children) {
        SXCollectChromiumDialogAX(child, depth + 1, visited, texts, seenTexts, buttons);
      }
    }
  }
}

static BOOL SXIsCancelLikeButtonTitle(NSString *title) {
  NSString *low = title.lowercaseString;
  return [low isEqualToString:@"deny"] ||
         [low isEqualToString:@"cancel"] ||
         [low isEqualToString:@"don't allow"] ||
         [low isEqualToString:@"do not allow"] ||
         [low isEqualToString:@"block"] ||
         [low isEqualToString:@"close"] ||
         [low isEqualToString:@"no"];
}

static NSImage * _Nullable SXLoadHighResManifestIcon(NSString * _Nullable installPath) {
  if (installPath.length == 0) return nil;
  NSString *manifestPath = [installPath stringByAppendingPathComponent:@"manifest.json"];
  NSData *data = [NSData dataWithContentsOfFile:manifestPath];
  if (!data) return nil;
  NSDictionary *manifest = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
  if (![manifest isKindOfClass:[NSDictionary class]]) return nil;
  id iconsObj = manifest[@"icons"];
  NSString *bestRel = nil;
  if ([iconsObj isKindOfClass:[NSString class]]) {
    bestRel = iconsObj;
  } else if ([iconsObj isKindOfClass:[NSDictionary class]]) {
    NSDictionary *icons = (NSDictionary *)iconsObj;
    // Prefer high-resolution icons for 64pt (128px @2x) NSAlert display.
    for (NSString *sizeKey in @[ @"256", @"128", @"96", @"64", @"48" ]) {
      NSString *cand = icons[sizeKey];
      if ([cand isKindOfClass:[NSString class]] && cand.length > 0) {
        bestRel = cand;
        break;
      }
    }
    if (!bestRel) {
      NSInteger maxSz = -1;
      for (id k in icons) {
        NSString *cand = icons[k];
        if (![cand isKindOfClass:[NSString class]] || cand.length == 0) continue;
        NSInteger sz = [k respondsToSelector:@selector(integerValue)] ? [k integerValue] : 0;
        if (sz > maxSz) {
          maxSz = sz;
          bestRel = cand;
        }
      }
    }
  }
  if (bestRel.length == 0) return nil;
  NSString *cleanRel = [bestRel stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/"]];
  NSString *fullPath = [installPath stringByAppendingPathComponent:cleanRel];
  NSImage *img = [[NSImage alloc] initWithContentsOfFile:fullPath];
  if (img) {
    img.size = NSMakeSize(64, 64);
  }
  return img;
}

static NSImage * _Nullable SXLookupExtensionIconForMessage(NSString *message) {
  if (message.length == 0) return nil;
  NSArray<SXExtensionItem *> *items = [[SXExtensionManager sharedManager] installedExtensions];
  for (SXExtensionItem *item in items) {
    if (item.name.length > 0 &&
        [message rangeOfString:item.name options:NSCaseInsensitiveSearch].location != NSNotFound) {
      NSImage *hiRes = SXLoadHighResManifestIcon(item.installPath);
      if (hiRes) return hiRes;
      if (item.icon) return item.icon;
    }
  }
  return nil;
}

static BOOL SXIsWebAuthnOrRichChromiumModal(NSWindow * _Nullable chromeWin,
                                           NSArray<NSString *> *texts) {
  NSString *winTitle = chromeWin.title ?: @"";
  NSArray<NSString *> *allStrings = winTitle.length > 0 ? [texts arrayByAddingObject:winTitle] : texts;
  for (NSString *s in allStrings) {
    NSString *low = s.lowercaseString;
    if ([low containsString:@"passkey"] ||
        [low containsString:@"security key"] ||
        [low containsString:@"touch id"] ||
        [low containsString:@"sign in with"] ||
        [low containsString:@"use your phone"] ||
        [low containsString:@"use another device"] ||
        [low containsString:@"scan this qr"] ||
        [low containsString:@"qr code"] ||
        [low containsString:@"connecting to your"] ||
        [low containsString:@"check your phone"] ||
        [low containsString:@"verify your identity"]) {
      return YES;
    }
  }
  return NO;
}

static NSWindow * _Nullable SXFindActiveSafariHostWindow(NSWindow * _Nullable chromeWin) {
  NSWindow *hostWindow = chromeWin.parentWindow ?: chromeWin.sheetParent;
  if (hostWindow && !SXIsChromiumNativeWindow(hostWindow) && hostWindow.isVisible) {
    return hostWindow;
  }
  hostWindow = NSApp.mainWindow ?: NSApp.keyWindow;
  if (hostWindow && !SXIsChromiumNativeWindow(hostWindow) && hostWindow.isVisible) {
    return hostWindow;
  }
  for (NSWindow *cand in NSApp.orderedWindows) {
    if (cand.isVisible && !SXIsChromiumNativeWindow(cand) &&
        !cand.isExcludedFromWindowsMenu && cand.frame.size.width >= 320 && cand.frame.size.height >= 240) {
      return cand;
    }
  }
  for (NSWindow *cand in NSApp.windows) {
    if (cand.isVisible && !SXIsChromiumNativeWindow(cand) &&
        cand.frame.size.width >= 320 && cand.frame.size.height >= 240) {
      return cand;
    }
  }
  return nil;
}

static void SXAttachRichModalAboveHostWindow(NSWindow *chromeWin) {
  if (!chromeWin) return;
#if defined(SX_EMBEDDED_BROWSER_WINDOWS)
  // The embedded shell has no standalone browser UI. Never guess at a
  // decision when a dialog contains controls we cannot present natively.
  NSWindow *host = SXFindActiveSafariHostWindow(chromeWin);
  SXLockWindowPermanentlyHidden(chromeWin);
  [chromeWin close];
  NSAlert *notice = [NSAlert new];
  notice.messageText = @"This request could not be displayed";
  notice.informativeText = @"Safarium closed the request because it could not show all the required controls.";
  [notice addButtonWithTitle:@"OK"];
  if (host.isVisible && !host.attachedSheet) {
    [notice beginSheetModalForWindow:host completionHandler:nil];
  } else {
    [notice runModal];
  }
#else
  objc_setAssociatedObject(chromeWin, kSXNativeDialogProbingKey, nil, OBJC_ASSOCIATION_ASSIGN);
  objc_setAssociatedObject(chromeWin, kSXPasskeySheetMirroredKey, nil, OBJC_ASSOCIATION_ASSIGN);
  objc_setAssociatedObject(chromeWin, kSXNativeDialogAllowedRichKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

  NSWindow *hostWin = SXFindActiveSafariHostWindow(chromeWin);
  if (hostWin) {
    NSRect hf = hostWin.frame;
    NSRect cf = chromeWin.frame;
    if (cf.size.width < 120 || cf.size.height < 80) {
      cf.size = NSMakeSize(448, 420);
    }
    NSPoint origin = NSMakePoint(round(NSMidX(hf) - cf.size.width * 0.5),
                                 round(hf.origin.y + hf.size.height * 0.56 - cf.size.height * 0.5));
    NSScreen *scr = hostWin.screen ?: NSScreen.mainScreen;
    if (scr) {
      NSRect vf = scr.visibleFrame;
      origin.x = MAX(vf.origin.x + 12, MIN(origin.x, NSMaxX(vf) - cf.size.width - 12));
      origin.y = MAX(vf.origin.y + 12, MIN(origin.y, NSMaxY(vf) - cf.size.height - 12));
    }
    [chromeWin setFrameOrigin:origin];
    if (chromeWin.parentWindow && chromeWin.parentWindow != hostWin) {
      [chromeWin.parentWindow removeChildWindow:chromeWin];
    }
    if (chromeWin.parentWindow != hostWin) {
      [hostWin addChildWindow:chromeWin ordered:NSWindowAbove];
    }
  }
  [chromeWin setExcludedFromWindowsMenu:NO];
  [chromeWin setIgnoresMouseEvents:NO];
  [chromeWin sx_setAlphaValue:1.0];
  [chromeWin sx_orderWindow:NSWindowAbove relativeTo:(hostWin ? hostWin.windowNumber : 0)];
  [chromeWin sx_makeKeyAndOrderFront:nil];
#endif
}

// -----------------------------------------------------------------------------
// Native macOS 27 Tahoe Liquid Glass Passkey / WebAuthn Sheet
// Mirrors Chromium's AuthenticatorRequestDialogView live state (QR code, steps,
// mechanism picker, buttons, progress) inside a true AppKit sheet attached to
// the active SafariWindow so it NEVER falls behind the browser and matches
// native macOS 27 Liquid Glass alerts/sheets (26pt radius, semantic tokens).
// -----------------------------------------------------------------------------

@interface SXWebAuthnAXState : NSObject
@property (nonatomic, copy) NSString *headline;
@property (nonatomic, copy) NSString *bodyText;
@property (nonatomic, copy, nullable) NSString *qrPayload;
@property (nonatomic, assign) BOOL hasTextField;
@property (nonatomic, assign) BOOL hasProgress;
@property (nonatomic, strong) NSMutableArray<NSDictionary *> *actionButtons;
@property (nonatomic, strong, nullable) id closeButtonElement;
@property (nonatomic, copy) NSString *signature;
@end

@implementation SXWebAuthnAXState
@end

static NSString * _Nullable SXExtractFidoQRFromAXElement(id el) {
  if (!el) return nil;
  NSArray<NSString *> *candidates = @[
    SXAXStringAttribute(el, @selector(accessibilityHelp)) ?: @"",
    SXAXStringAttribute(el, @selector(accessibilityValue)) ?: @"",
    SXAXStringAttribute(el, @selector(accessibilityTitle)) ?: @"",
    SXAXStringAttribute(el, @selector(accessibilityLabel)) ?: @"",
  ];
  for (NSString *cand in candidates) {
    if (cand.length > 10 && [[cand uppercaseString] hasPrefix:@"FIDO:/"]) {
      return cand;
    }
  }
  if ([el respondsToSelector:@selector(accessibilityCustomContent)]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Warc-performSelector-leaks"
    id cc = [el performSelector:@selector(accessibilityCustomContent)];
#pragma clang diagnostic pop
    if ([cc isKindOfClass:[NSArray class]]) {
      for (id item in (NSArray *)cc) {
        NSString *val = SXAXStringAttribute(item, @selector(value));
        if (val.length > 10 && [[val uppercaseString] hasPrefix:@"FIDO:/"]) {
          return val;
        }
      }
    }
  }
  return nil;
}

static void SXCollectWebAuthnAXTree(id _Nullable el,
                                    int depth,
                                    NSHashTable *visited,
                                    NSMutableArray<NSString *> *texts,
                                    NSMutableSet<NSString *> *seenTexts,
                                    NSMutableArray<NSDictionary *> *rawButtons,
                                    NSString * __strong *outQR,
                                    BOOL *outHasTextField,
                                    BOOL *outHasProgress) {
  if (!el || depth > 18 || [visited containsObject:el]) return;
  [visited addObject:el];

  if (outQR && !(*outQR)) {
    NSString *qr = SXExtractFidoQRFromAXElement(el);
    if (qr.length > 0) *outQR = qr;
  }

  NSString *role = SXAXStringAttribute(el, @selector(accessibilityRole));
  if ([role isEqualToString:NSAccessibilityTextFieldRole] ||
      [role isEqualToString:@"AXSecureTextField"] ||
      [role isEqualToString:NSAccessibilityTextAreaRole] ||
      [role isEqualToString:NSAccessibilityComboBoxRole]) {
    if (outHasTextField) *outHasTextField = YES;
  } else if ([role isEqualToString:NSAccessibilityProgressIndicatorRole] ||
             [role isEqualToString:NSAccessibilityBusyIndicatorRole]) {
    if (outHasProgress) *outHasProgress = YES;
  } else if ([role isEqualToString:NSAccessibilityStaticTextRole] ||
             [role isEqualToString:@"AXHeading"]) {
    NSString *txt = SXAXStringAttribute(el, @selector(accessibilityValue))
                 ?: SXAXStringAttribute(el, @selector(accessibilityTitle))
                 ?: SXAXStringAttribute(el, @selector(accessibilityLabel));
    if (txt.length > 0 && ![seenTexts containsObject:txt] &&
        ![[txt uppercaseString] hasPrefix:@"FIDO:/"]) {
      [seenTexts addObject:txt];
      [texts addObject:txt];
    }
  } else if ([role isEqualToString:NSAccessibilityButtonRole] ||
             [role isEqualToString:NSAccessibilityLinkRole]) {
    NSString *title = SXAXStringAttribute(el, @selector(accessibilityTitle))
                   ?: SXAXStringAttribute(el, @selector(accessibilityLabel));
    if (title.length > 0) {
      [rawButtons addObject:@{@"title": title, @"element": el, @"role": role}];
    }
  }

  if ([el respondsToSelector:@selector(accessibilityChildren)]) {
    NSArray *children = [el accessibilityChildren];
    if ([children isKindOfClass:[NSArray class]]) {
      for (id child in children) {
        SXCollectWebAuthnAXTree(child, depth + 1, visited, texts, seenTexts, rawButtons,
                                outQR, outHasTextField, outHasProgress);
      }
    }
  }
}

static SXWebAuthnAXState *SXSnapshotWebAuthnAXState(NSWindow *chromeWin) {
  NSMutableArray<NSString *> *texts = [NSMutableArray array];
  NSMutableSet<NSString *> *seenTexts = [NSMutableSet set];
  NSMutableArray<NSDictionary *> *rawButtons = [NSMutableArray array];
  NSHashTable *visited = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
  NSString *qrPayload = nil;
  BOOL hasTextField = NO;
  BOOL hasProgress = NO;

  SXCollectWebAuthnAXTree(chromeWin, 0, visited, texts, seenTexts, rawButtons,
                          &qrPayload, &hasTextField, &hasProgress);

  SXWebAuthnAXState *state = [[SXWebAuthnAXState alloc] init];
  state.qrPayload = qrPayload;
  state.hasTextField = hasTextField;
  state.actionButtons = [NSMutableArray array];

  for (NSDictionary *b in rawButtons) {
    NSString *t = b[@"title"];
    if ([t.lowercaseString isEqualToString:@"close"]) {
      if (!state.closeButtonElement) state.closeButtonElement = b[@"element"];
    } else {
      [state.actionButtons addObject:b];
    }
  }

  state.headline = texts.count > 0 ? texts[0] : (chromeWin.title.length > 0 ? chromeWin.title : @"Use a Passkey");
  NSMutableArray<NSString *> *bodyLines = [NSMutableArray array];
  for (NSUInteger i = 1; i < texts.count; ++i) {
    [bodyLines addObject:texts[i]];
  }
  state.bodyText = [bodyLines componentsJoinedByString:@"\n"];

  NSString *combinedLow = [[NSString stringWithFormat:@"%@ %@", state.headline, state.bodyText] lowercaseString];
  if (!hasProgress && !qrPayload.length &&
      ([combinedLow containsString:@"connecting"] ||
       [combinedLow containsString:@"check your phone"] ||
       [combinedLow containsString:@"waiting"] ||
       [combinedLow containsString:@"touch your security key"] ||
       [combinedLow containsString:@"insert your security key"])) {
    hasProgress = YES;
  }
  state.hasProgress = hasProgress;

  NSMutableArray<NSString *> *btnTitles = [NSMutableArray array];
  for (NSDictionary *b in state.actionButtons) {
    [btnTitles addObject:b[@"title"] ?: @""];
  }
  state.signature = [NSString stringWithFormat:@"%@|%@|%@|%d|%d|%@",
                     state.headline ?: @"",
                     state.bodyText ?: @"",
                     state.qrPayload ?: @"",
                     (int)state.hasTextField,
                     (int)state.hasProgress,
                     [btnTitles componentsJoinedByString:@";"]];
  return state;
}

static NSImage * _Nullable SXGenerateNativeQRImage(NSString *payload, CGFloat pointSize) {
  if (payload.length == 0) return nil;
  NSData *data = [payload dataUsingEncoding:NSUTF8StringEncoding];
  if (!data) return nil;
  CIFilter *filter = [CIFilter filterWithName:@"CIQRCodeGenerator"];
  if (!filter) return nil;
  [filter setValue:data forKey:@"inputMessage"];
  [filter setValue:@"M" forKey:@"inputCorrectionLevel"];
  CIImage *ci = filter.outputImage;
  if (!ci) return nil;

  CGRect extent = CGRectIntegral(ci.extent);
  if (extent.size.width <= 0 || extent.size.height <= 0) return nil;

  CGFloat backingScale = NSScreen.mainScreen ? MAX(2.0, NSScreen.mainScreen.backingScaleFactor) : 2.0;
  size_t pixelDim = (size_t)MAX(128, (int)llround(pointSize * backingScale));
  CIContext *ciCtx = [CIContext contextWithOptions:nil];
  CGImageRef rawQR = [ciCtx createCGImage:ci fromRect:extent];
  if (!rawQR) return nil;

  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef bm = CGBitmapContextCreate(NULL, pixelDim, pixelDim, 8, pixelDim * 4, cs,
                                          (uint32_t)kCGImageAlphaPremultipliedLast);
  CGColorSpaceRelease(cs);
  if (!bm) {
    CGImageRelease(rawQR);
    return nil;
  }
  CGContextSetFillColorWithColor(bm, NSColor.whiteColor.CGColor);
  CGContextFillRect(bm, CGRectMake(0, 0, pixelDim, pixelDim));
  CGContextSetInterpolationQuality(bm, kCGInterpolationNone);
  CGContextDrawImage(bm, CGRectMake(0, 0, pixelDim, pixelDim), rawQR);
  CGImageRef crisp = CGBitmapContextCreateImage(bm);
  CGContextRelease(bm);
  CGImageRelease(rawQR);
  if (!crisp) return nil;

  NSImage *img = [[NSImage alloc] initWithCGImage:crisp size:NSMakeSize(pointSize, pointSize)];
  CGImageRelease(crisp);
  return img;
}

static BOOL SXIsSecondaryOrBackWebAuthnButtonTitle(NSString *title) {
  NSString *low = title.lowercaseString;
  return [low containsString:@"another"] ||
         [low containsString:@"different"] ||
         [low containsString:@"back"] ||
         [low containsString:@"more options"] ||
         [low containsString:@"other options"];
}

// Keep each mechanism a single accessible button, including the icon and arrow.
@interface SXPasskeyOption : NSButton
@property(nonatomic) BOOL hovered;
@property(nonatomic) BOOL showsDivider;
@property(nonatomic, strong) NSTrackingArea *hoverArea;
@end

@implementation SXPasskeyOption
- (NSView *)hitTest:(NSPoint)point {
  return [super hitTest:point] ? self : nil;
}
- (void)updateTrackingAreas {
  [super updateTrackingAreas];
  if (_hoverArea) [self removeTrackingArea:_hoverArea];
  _hoverArea = [[NSTrackingArea alloc] initWithRect:NSZeroRect
      options:NSTrackingMouseEnteredAndExited | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
      owner:self userInfo:nil];
  [self addTrackingArea:_hoverArea];
}
- (void)mouseEntered:(NSEvent *)event { _hovered = YES; self.needsDisplay = YES; }
- (void)mouseExited:(NSEvent *)event { _hovered = NO; self.needsDisplay = YES; }
- (void)drawRect:(NSRect)dirtyRect {
  CGFloat alpha = self.highlighted ? .15 : _hovered ? .09 : .045;
  [[NSColor.labelColor colorWithAlphaComponent:alpha] setFill];
  NSRectFillUsingOperation(self.bounds, NSCompositingOperationSourceOver);
  if (_showsDivider) {
    [NSColor.separatorColor setFill];
    CGFloat line = 1.0 / MAX(1.0, self.window.backingScaleFactor);
    NSRectFillUsingOperation(NSMakeRect(46, self.isFlipped ? 0 : NSHeight(self.bounds)-line,
                                       NSWidth(self.bounds)-58, line), NSCompositingOperationSourceOver);
  }
}
@end

@interface SXPasskeySheetController : NSObject
@property (nonatomic, weak) NSWindow *chromeWindow;
@property (nonatomic, weak) NSWindow *hostWindow;
@property (nonatomic, strong) NSPanel *sheetWindow;
@property (nonatomic, strong) NSView *bodyHostView;
@property (nonatomic, strong) NSMutableArray<id> *boundButtonElements;
@property (nonatomic, strong, nullable) id closeButtonElement;
@property (nonatomic, strong, nullable) NSTimer *pollTimer;
@property (nonatomic, copy) NSString *lastSignature;
@property (nonatomic, assign) NSRect savedChromeFrame;
@property (nonatomic, assign) BOOL dismissed;
@end

static NSMutableArray<SXPasskeySheetController *> *SXActivePasskeySheets(void) {
  static NSMutableArray<SXPasskeySheetController *> *sheets = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    sheets = [NSMutableArray array];
  });
  return sheets;
}

@implementation SXPasskeySheetController

- (instancetype)initWithChromeWindow:(NSWindow *)chromeWin
                          hostWindow:(NSWindow *)hostWin
                        initialState:(SXWebAuthnAXState *)state {
  self = [super init];
  if (self) {
    _chromeWindow = chromeWin;
    _hostWindow = hostWin;
    _savedChromeFrame = chromeWin.frame;
    _boundButtonElements = [NSMutableArray array];

    // Park Chromium's Views modal offscreen at its full original size so Chromium's
    // live WebAuthn state machine and AX tree stay intact while zero Chrome UI shows.
    objc_setAssociatedObject(chromeWin, kSXPasskeySheetMirroredKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [chromeWin sx_setAlphaValue:0.0];
    [chromeWin setIgnoresMouseEvents:YES];
    [chromeWin setExcludedFromWindowsMenu:YES];
    [chromeWin setCollectionBehavior:NSWindowCollectionBehaviorTransient |
                                     NSWindowCollectionBehaviorIgnoresCycle |
                                     NSWindowCollectionBehaviorStationary];
    [chromeWin setSharingType:NSWindowSharingNone];
    NSSize keepSize = _savedChromeFrame.size;
    if (keepSize.width < 200 || keepSize.height < 160) {
      keepSize = NSMakeSize(448, 420);
    }
    [chromeWin setFrame:NSMakeRect(-30000, -30000, keepSize.width, keepSize.height) display:NO];
    [chromeWin sx_orderWindow:NSWindowOut relativeTo:0];
    [NSApp removeWindowsItem:chromeWin];

    [self buildSheetWindowWithState:state];
  }
  return self;
}

- (void)buildSheetWindowWithState:(SXWebAuthnAXState *)state {
  NSPanel *panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 344, 300)
                                              styleMask:NSWindowStyleMaskBorderless
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
  panel.opaque = NO;
  panel.backgroundColor = NSColor.clearColor;
  panel.hasShadow = YES;
  panel.movable = NO;
  panel.releasedWhenClosed = NO;

  NSView *contentContainer = [[NSView alloc] initWithFrame:panel.contentView.bounds];
  contentContainer.translatesAutoresizingMaskIntoConstraints = NO;
  _bodyHostView = contentContainer;

  // Authentic macOS 27 Tahoe Liquid Glass alert/sheet surface (26pt corner radius).
  if (@available(macOS 26.0, *)) {
    NSGlassEffectView *glass = [[NSGlassEffectView alloc] initWithFrame:panel.contentView.bounds];
    glass.translatesAutoresizingMaskIntoConstraints = YES;
    glass.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    glass.style = NSGlassEffectViewStyleRegular;
    glass.cornerRadius = 26.0;
    glass.contentView = contentContainer;
    panel.contentView = glass;
  } else {
    NSVisualEffectView *vev = [[NSVisualEffectView alloc] initWithFrame:panel.contentView.bounds];
    vev.material = NSVisualEffectMaterialPopover;
    vev.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    vev.state = NSVisualEffectStateActive;
    vev.wantsLayer = YES;
    vev.layer.cornerRadius = 26.0;
    vev.layer.masksToBounds = YES;
    vev.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [vev addSubview:contentContainer];
    [NSLayoutConstraint activateConstraints:@[
      [contentContainer.leadingAnchor constraintEqualToAnchor:vev.leadingAnchor],
      [contentContainer.trailingAnchor constraintEqualToAnchor:vev.trailingAnchor],
      [contentContainer.topAnchor constraintEqualToAnchor:vev.topAnchor],
      [contentContainer.bottomAnchor constraintEqualToAnchor:vev.bottomAnchor],
    ]];
    panel.contentView = vev;
  }

  _sheetWindow = panel;
  [self applyState:state animateResize:NO];
}

- (void)applyState:(SXWebAuthnAXState *)state animateResize:(BOOL)animate {
  if (!state || !_bodyHostView) return;
  _lastSignature = [state.signature copy];
  _closeButtonElement = state.closeButtonElement;
  [_boundButtonElements removeAllObjects];

  for (NSView *sub in [_bodyHostView.subviews copy]) {
    [sub removeFromSuperview];
  }

  NSStackView *rootStack = [[NSStackView alloc] init];
  rootStack.orientation = NSUserInterfaceLayoutOrientationVertical;
  rootStack.alignment = NSLayoutAttributeCenterX;
  rootStack.spacing = 12.0;
  rootStack.translatesAutoresizingMaskIntoConstraints = NO;
  [_bodyHostView addSubview:rootStack];

  const CGFloat sheetWidth = 344.0;
  const CGFloat padH = 20.0;
  const CGFloat innerW = sheetWidth - padH * 2.0;

  [NSLayoutConstraint activateConstraints:@[
    [rootStack.topAnchor constraintEqualToAnchor:_bodyHostView.topAnchor constant:22.0],
    [rootStack.bottomAnchor constraintEqualToAnchor:_bodyHostView.bottomAnchor constant:-18.0],
    [rootStack.leadingAnchor constraintEqualToAnchor:_bodyHostView.leadingAnchor constant:padH],
    [rootStack.trailingAnchor constraintEqualToAnchor:_bodyHostView.trailingAnchor constant:-padH],
    [rootStack.widthAnchor constraintEqualToConstant:innerW],
  ]];

  // 1. Native SF Symbol passkey badge
  NSString *symName = @"person.badge.key.fill";
  NSString *lowHead = state.headline.lowercaseString ?: @"";
  if ([lowHead containsString:@"security key"] || [lowHead containsString:@"usb"]) {
    symName = @"key.fill";
  } else if (state.qrPayload.length > 0) {
    symName = @"person.badge.key.fill";
  }
  NSImageSymbolConfiguration *symCfg =
      [NSImageSymbolConfiguration configurationWithPointSize:30.0 weight:NSFontWeightMedium];
  NSImage *symImg = [[NSImage imageWithSystemSymbolName:symName accessibilityDescription:@"Passkey"]
      imageWithSymbolConfiguration:symCfg];
  if (symImg) {
    NSImageView *iconView = [NSImageView imageViewWithImage:symImg];
    iconView.contentTintColor = NSColor.controlAccentColor;
    iconView.translatesAutoresizingMaskIntoConstraints = NO;
    [NSLayoutConstraint activateConstraints:@[
      [iconView.widthAnchor constraintEqualToConstant:40.0],
      [iconView.heightAnchor constraintEqualToConstant:40.0],
    ]];
    [rootStack addArrangedSubview:iconView];
  }

  // 2. Title & description (semantic typography & colors)
  NSTextField *titleLabel = [NSTextField wrappingLabelWithString:(state.headline ?: @"Use a Passkey")];
  titleLabel.font = [NSFont systemFontOfSize:15.0 weight:NSFontWeightSemibold];
  titleLabel.textColor = NSColor.labelColor;
  titleLabel.alignment = NSTextAlignmentCenter;
  titleLabel.preferredMaxLayoutWidth = innerW;
  titleLabel.translatesAutoresizingMaskIntoConstraints = NO;
  [titleLabel setAccessibilityIdentifier:@"passkeySheetTitle"];
  [rootStack addArrangedSubview:titleLabel];

  if (state.bodyText.length > 0) {
    [rootStack setCustomSpacing:6.0 afterView:titleLabel];
    NSTextField *bodyLabel = [NSTextField wrappingLabelWithString:state.bodyText];
    bodyLabel.font = [NSFont preferredFontForTextStyle:NSFontTextStyleSubheadline options:@{}];
    bodyLabel.textColor = NSColor.secondaryLabelColor;
    bodyLabel.alignment = NSTextAlignmentCenter;
    bodyLabel.preferredMaxLayoutWidth = innerW;
    bodyLabel.translatesAutoresizingMaskIntoConstraints = NO;
    [bodyLabel setAccessibilityIdentifier:@"passkeySheetBody"];
    [rootStack addArrangedSubview:bodyLabel];
  }

  // 3. Crisp native QR card (when FIDO:/ payload is present)
  if (state.qrPayload.length > 0) {
    NSImage *qrImage = SXGenerateNativeQRImage(state.qrPayload, 176.0);
    if (qrImage) {
      NSView *qrCard = [[NSView alloc] init];
      qrCard.wantsLayer = YES;
      qrCard.layer.backgroundColor = NSColor.whiteColor.CGColor;
      qrCard.layer.cornerRadius = 18.0;
      qrCard.layer.cornerCurve = kCACornerCurveContinuous;
      qrCard.layer.borderWidth = 0.5;
      qrCard.layer.borderColor = [NSColor.blackColor colorWithAlphaComponent:0.10].CGColor;
      qrCard.shadow = [[NSShadow alloc] init];
      qrCard.shadow.shadowBlurRadius = 14.0;
      qrCard.shadow.shadowOffset = NSMakeSize(0, -4);
      qrCard.shadow.shadowColor = [NSColor.blackColor colorWithAlphaComponent:0.14];
      qrCard.translatesAutoresizingMaskIntoConstraints = NO;

      NSImageView *qrView = [NSImageView imageViewWithImage:qrImage];
      qrView.imageScaling = NSImageScaleProportionallyUpOrDown;
      qrView.translatesAutoresizingMaskIntoConstraints = NO;
      [qrView setAccessibilityIdentifier:@"passkeyQRCodeImage"];
      [qrView setAccessibilityLabel:@"Passkey QR Code"];
      [qrCard addSubview:qrView];

      [NSLayoutConstraint activateConstraints:@[
        [qrCard.widthAnchor constraintEqualToConstant:200.0],
        [qrCard.heightAnchor constraintEqualToConstant:200.0],
        [qrView.centerXAnchor constraintEqualToAnchor:qrCard.centerXAnchor],
        [qrView.centerYAnchor constraintEqualToAnchor:qrCard.centerYAnchor],
        [qrView.widthAnchor constraintEqualToConstant:176.0],
        [qrView.heightAnchor constraintEqualToConstant:176.0],
      ]];
      [rootStack addArrangedSubview:qrCard];
    }
  } else if (state.hasProgress) {
    NSProgressIndicator *spinner = [[NSProgressIndicator alloc] init];
    spinner.style = NSProgressIndicatorStyleSpinning;
    spinner.controlSize = NSControlSizeRegular;
    spinner.indeterminate = YES;
    spinner.translatesAutoresizingMaskIntoConstraints = NO;
    [spinner startAnimation:nil];
    [rootStack addArrangedSubview:spinner];
  }

  // 4. Separate option rows (mechanism picker) from footer buttons (Cancel / Continue / Save another way)
  NSMutableArray<NSDictionary *> *cancelBtns = [NSMutableArray array];
  NSMutableArray<NSDictionary *> *footerBtns = [NSMutableArray array];
  NSMutableArray<NSDictionary *> *optionBtns = [NSMutableArray array];

  for (NSDictionary *b in state.actionButtons) {
    NSString *t = b[@"title"] ?: @"";
    if (SXIsCancelLikeButtonTitle(t)) {
      [cancelBtns addObject:b];
    } else if (SXIsSecondaryOrBackWebAuthnButtonTitle(t)) {
      [footerBtns addObject:b];
    } else {
      [optionBtns addObject:b];
    }
  }

  BOOL useOptionList = (optionBtns.count >= 2) ||
                       (optionBtns.count == 1 && !state.qrPayload.length &&
                        [optionBtns[0][@"title"] length] > 18);
  if (!useOptionList) {
    [footerBtns addObjectsFromArray:optionBtns];
    [optionBtns removeAllObjects];
  }

  if (optionBtns.count > 0) {
    [rootStack setCustomSpacing:16.0 afterView:rootStack.arrangedSubviews.lastObject];
    NSStackView *group = [[NSStackView alloc] init];
    group.orientation = NSUserInterfaceLayoutOrientationVertical;
    group.alignment = NSLayoutAttributeCenterX;
    group.spacing = 0;
    group.wantsLayer = YES;
    group.layer.cornerRadius = 14;
    group.layer.cornerCurve = kCACornerCurveContinuous;
    group.layer.masksToBounds = YES;
    [rootStack addArrangedSubview:group];
    [group.widthAnchor constraintEqualToAnchor:rootStack.widthAnchor].active = YES;
    for (NSDictionary *b in optionBtns) {
      NSInteger tag = (NSInteger)_boundButtonElements.count;
      [_boundButtonElements addObject:b[@"element"]];
      NSString *title = b[@"title"] ?: @"Option";
      NSString *low = title.lowercaseString;
      NSString *symbol = @"person.badge.key.fill";
      if ([low containsString:@"phone"] || [low containsString:@"tablet"]) symbol = @"ipad.and.iphone";
      else if ([low containsString:@"usb"] || [low containsString:@"security key"]) symbol = @"key.fill";
      SXPasskeyOption *optBtn = [[SXPasskeyOption alloc] init];
      optBtn.title = @"";
      optBtn.bordered = NO;
      optBtn.target = self;
      optBtn.action = @selector(handleMirroredButtonClick:);
      optBtn.tag = tag;
      optBtn.showsDivider = tag > 0;
      optBtn.translatesAutoresizingMaskIntoConstraints = NO;
      [optBtn setAccessibilityLabel:title];
      [optBtn setAccessibilityIdentifier:[NSString stringWithFormat:@"passkeyOptionButton_%ld", (long)tag]];
      [group addArrangedSubview:optBtn];

      NSImageView *icon = [[NSImageView alloc] init];
      icon.image = [NSImage imageWithSystemSymbolName:symbol accessibilityDescription:nil] ?: [NSImage imageWithSystemSymbolName:@"key.fill" accessibilityDescription:nil];
      icon.symbolConfiguration = [NSImageSymbolConfiguration configurationWithPointSize:16 weight:NSFontWeightMedium];
      icon.contentTintColor = NSColor.controlAccentColor;
      NSTextField *label = [NSTextField wrappingLabelWithString:title];
      label.font = [NSFont systemFontOfSize:13 weight:NSFontWeightMedium];
      label.preferredMaxLayoutWidth = innerW - 82;
      NSImageView *arrow = [NSImageView imageViewWithImage:
          [NSImage imageWithSystemSymbolName:@"chevron.right" accessibilityDescription:nil]];
      arrow.symbolConfiguration = [NSImageSymbolConfiguration configurationWithPointSize:11 weight:NSFontWeightSemibold];
      arrow.contentTintColor = NSColor.tertiaryLabelColor;
      NSStackView *row = [NSStackView stackViewWithViews:@[icon, label, arrow]];
      row.spacing = 10;
      row.alignment = NSLayoutAttributeCenterY;
      row.translatesAutoresizingMaskIntoConstraints = NO;
      [label setContentHuggingPriority:NSLayoutPriorityDefaultLow - 1 forOrientation:NSLayoutConstraintOrientationHorizontal];
      [optBtn addSubview:row];
      [NSLayoutConstraint activateConstraints:@[
        [optBtn.widthAnchor constraintEqualToAnchor:group.widthAnchor],
        [optBtn.heightAnchor constraintGreaterThanOrEqualToConstant:46],
        [icon.widthAnchor constraintEqualToConstant:22],
        [arrow.widthAnchor constraintEqualToConstant:12],
        [row.leadingAnchor constraintEqualToAnchor:optBtn.leadingAnchor constant:14],
        [row.trailingAnchor constraintEqualToAnchor:optBtn.trailingAnchor constant:-14],
        [row.centerYAnchor constraintEqualToAnchor:optBtn.centerYAnchor],
        [row.topAnchor constraintGreaterThanOrEqualToAnchor:optBtn.topAnchor constant:10],
      ]];
    }
  }

  // 5. Native macOS 27 action button row (Cancel on left / Escape, Primary on right / Return)
  NSMutableArray<NSButton *> *bottomButtons = [NSMutableArray array];
  if (cancelBtns.count > 0) {
    NSDictionary *cb = cancelBtns[0];
    NSInteger tag = (NSInteger)_boundButtonElements.count;
    [_boundButtonElements addObject:cb[@"element"]];
    NSButton *btn = [NSButton buttonWithTitle:(cb[@"title"] ?: @"Cancel")
                                       target:self
                                       action:@selector(handleMirroredButtonClick:)];
    btn.tag = tag;
    btn.bezelStyle = NSBezelStylePush;
    btn.controlSize = NSControlSizeLarge;
    btn.keyEquivalent = @"\033";
    [btn setAccessibilityIdentifier:@"passkeyCancelButton"];
    [bottomButtons addObject:btn];
  } else {
    NSButton *btn = [NSButton buttonWithTitle:@"Cancel"
                                       target:self
                                       action:@selector(handleFallbackCancel:)];
    btn.bezelStyle = NSBezelStylePush;
    btn.controlSize = NSControlSizeLarge;
    btn.keyEquivalent = @"\033";
    [btn setAccessibilityIdentifier:@"passkeyCancelButton"];
    [bottomButtons addObject:btn];
  }

  for (NSDictionary *fb in footerBtns) {
    NSInteger tag = (NSInteger)_boundButtonElements.count;
    [_boundButtonElements addObject:fb[@"element"]];
    NSButton *btn = [NSButton buttonWithTitle:(fb[@"title"] ?: @"Continue")
                                       target:self
                                       action:@selector(handleMirroredButtonClick:)];
    btn.tag = tag;
    btn.bezelStyle = NSBezelStylePush;
    btn.controlSize = NSControlSizeLarge;
    if (!SXIsSecondaryOrBackWebAuthnButtonTitle(fb[@"title"] ?: @"")) {
      btn.keyEquivalent = @"\r";
    }
    [btn setAccessibilityIdentifier:[NSString stringWithFormat:@"passkeyActionButton_%ld", (long)tag]];
    [bottomButtons addObject:btn];
  }

  BOOL stackVertically = (bottomButtons.count > 2);
  if (!stackVertically && bottomButtons.count == 2) {
    CGFloat combined = bottomButtons[0].fittingSize.width + bottomButtons[1].fittingSize.width + 10.0;
    if (combined > innerW) stackVertically = YES;
  }

  NSStackView *btnStack = [[NSStackView alloc] init];
  btnStack.orientation = stackVertically
      ? NSUserInterfaceLayoutOrientationVertical
      : NSUserInterfaceLayoutOrientationHorizontal;
  btnStack.distribution = NSStackViewDistributionFillEqually;
  btnStack.spacing = stackVertically ? 6.0 : 8.0;
  btnStack.translatesAutoresizingMaskIntoConstraints = NO;
  if (stackVertically) {
    btnStack.alignment = NSLayoutAttributeCenterX;
    // Stacked macOS 27 alerts place secondary/primary above Cancel
    for (NSInteger i = (NSInteger)bottomButtons.count - 1; i >= 0; --i) {
      NSButton *button = bottomButtons[(NSUInteger)i];
      [btnStack addArrangedSubview:button];
      [button.widthAnchor constraintEqualToAnchor:btnStack.widthAnchor].active = YES;
    }
  } else {
    for (NSButton *b in bottomButtons) {
      [btnStack addArrangedSubview:b];
    }
  }
  [rootStack setCustomSpacing:16.0 afterView:rootStack.arrangedSubviews.lastObject];
  [rootStack addArrangedSubview:btnStack];
  [btnStack.widthAnchor constraintEqualToConstant:innerW].active = YES;

  [_bodyHostView layoutSubtreeIfNeeded];
  NSSize fit = rootStack.fittingSize;
  NSSize targetSize = NSMakeSize(sheetWidth, MAX(180.0, ceil(fit.height + 40.0)));
  NSRect f = _sheetWindow.frame;
  f.origin.y += (f.size.height - targetSize.height);
  f.size = targetSize;
  [_sheetWindow setFrame:f display:YES animate:animate];
}

- (void)present {
  NSWindow *host = _hostWindow;
  if (!host || !_sheetWindow) {
    [self dismissAndFallbackToChrome:YES];
    return;
  }
  [SXActivePasskeySheets() addObject:self];
  if (_chromeWindow) {
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(handleChromeWindowWillClose:)
                                                 name:NSWindowWillCloseNotification
                                               object:_chromeWindow];
  }
  __weak SXPasskeySheetController *weakSelf = self;
  _pollTimer = [NSTimer scheduledTimerWithTimeInterval:0.12 repeats:YES block:^(NSTimer * _Nonnull timer) {
    SXPasskeySheetController *strongSelf = weakSelf;
    if (!strongSelf) {
      [timer invalidate];
      return;
    }
    [strongSelf pollChromeState];
  }];
  [[NSRunLoop mainRunLoop] addTimer:_pollTimer forMode:NSRunLoopCommonModes];

  if (host.attachedSheet == nil) {
    [host beginSheet:_sheetWindow completionHandler:^(NSModalResponse returnCode) {
      (void)returnCode;
      [weakSelf cleanupAfterSheetClosed];
    }];
  } else {
    NSRect hf = host.frame;
    NSRect sf = _sheetWindow.frame;
    [_sheetWindow setFrameOrigin:NSMakePoint(round(NSMidX(hf) - sf.size.width * 0.5),
                                             round(NSMidY(hf) - sf.size.height * 0.5))];
    [host addChildWindow:_sheetWindow ordered:NSWindowAbove];
    [_sheetWindow makeKeyAndOrderFront:nil];
  }
}

- (void)pollChromeState {
  if (_dismissed) return;
  NSWindow *chrome = _chromeWindow;
  if (!chrome || chrome.windowNumber <= 0) {
    [self dismissAndFallbackToChrome:NO];
    return;
  }
  SXWebAuthnAXState *next = SXSnapshotWebAuthnAXState(chrome);
  if (next.hasTextField) {
    // Security key PIN / text entry step — hand off seamlessly to the attached Chromium dialog.
    [self dismissAndFallbackToChrome:YES];
    return;
  }
  if (![next.signature isEqualToString:_lastSignature]) {
    if (next.headline.length == 0 && next.actionButtons.count == 0 && !next.qrPayload.length) {
      [self dismissAndFallbackToChrome:NO];
      return;
    }
    [self applyState:next animateResize:YES];
  }
}

- (void)handleMirroredButtonClick:(NSButton *)sender {
  NSInteger idx = sender.tag;
  id axEl = (idx >= 0 && idx < (NSInteger)_boundButtonElements.count) ? _boundButtonElements[(NSUInteger)idx] : nil;
  if (axEl && [axEl respondsToSelector:@selector(accessibilityPerformPress)]) {
    [axEl accessibilityPerformPress];
  } else {
    [self handleFallbackCancel:sender];
  }
}

- (void)handleFallbackCancel:(id)sender {
  (void)sender;
  if (_closeButtonElement && [_closeButtonElement respondsToSelector:@selector(accessibilityPerformPress)]) {
    [_closeButtonElement accessibilityPerformPress];
  } else if (_chromeWindow) {
    [_chromeWindow performClose:nil];
    [_chromeWindow close];
  }
  [self dismissAndFallbackToChrome:NO];
}

- (void)handleChromeWindowWillClose:(NSNotification *)note {
  (void)note;
  [self dismissAndFallbackToChrome:NO];
}

- (void)dismissAndFallbackToChrome:(BOOL)revealChrome {
  if (_dismissed) return;
  _dismissed = YES;
  [_pollTimer invalidate];
  _pollTimer = nil;
  [[NSNotificationCenter defaultCenter] removeObserver:self];

  NSWindow *host = _hostWindow;
  NSWindow *chrome = _chromeWindow;
  if (_sheetWindow) {
    if (host && host.attachedSheet == _sheetWindow) {
      [host endSheet:_sheetWindow];
    } else {
      if (_sheetWindow.parentWindow) {
        [_sheetWindow.parentWindow removeChildWindow:_sheetWindow];
      }
      [_sheetWindow orderOut:nil];
    }
  }
  if (revealChrome && chrome) {
    if (_savedChromeFrame.size.width >= 160 && _savedChromeFrame.size.height >= 120) {
      [chrome setFrame:_savedChromeFrame display:NO];
    }
    SXAttachRichModalAboveHostWindow(chrome);
  }
  [self cleanupAfterSheetClosed];
}

- (void)cleanupAfterSheetClosed {
  [_pollTimer invalidate];
  _pollTimer = nil;
  [[NSNotificationCenter defaultCenter] removeObserver:self];
  [SXActivePasskeySheets() removeObject:self];
}

@end

static BOOL SXIsCandidateChromiumModalDialog(NSWindow * _Nullable w) {
  if (!w) return NO;
  if (!SXIsChromiumNativeWindow(w) || SXIsDevToolsChromeWindow(w)) return NO;
  if (SXIsWindowStealthLocked(w) ||
      SXIsWindowNativeDialogReplaced(w) ||
      SXIsWindowNativeDialogProbing(w) ||
      SXIsWindowAllowedRichModal(w) ||
      SXIsWindowPasskeyMirrored(w)) {
    return NO;
  }
  NSSize sz = w.frame.size;
  BOOL dialogSized = (sz.width >= 160 && sz.width <= 760 && sz.height >= 90 && sz.height <= 720);
  BOOL attached = (w.parentWindow != nil || w.sheetParent != nil);
  return attached || dialogSized;
}

static void SXCollectPopupAXStrings(id _Nullable el,
                                    int depth,
                                    NSHashTable *visited,
                                    NSMutableArray<NSString *> *texts,
                                    BOOL *sawStructuredPopupRole,
                                    BOOL *sawHelpTagRole) {
  if (!el || depth > 12 || [visited containsObject:el]) return;
  [visited addObject:el];

  NSString *role = SXAXStringAttribute(el, @selector(accessibilityRole));
  if ([role isEqualToString:@"AXHelpTag"]) {
    if (sawHelpTagRole) *sawHelpTagRole = YES;
  } else if ([role isEqualToString:@"AXMenu"] ||
             [role isEqualToString:@"AXMenuItem"] ||
             [role isEqualToString:@"AXList"] ||
             [role isEqualToString:@"AXTable"] ||
             [role isEqualToString:@"AXRow"] ||
             [role isEqualToString:@"AXCell"] ||
             [role isEqualToString:@"AXButton"]) {
    if (sawStructuredPopupRole) *sawStructuredPopupRole = YES;
  }

  for (NSValue *selVal in @[
         [NSValue valueWithPointer:@selector(accessibilityTitle)],
         [NSValue valueWithPointer:@selector(accessibilityLabel)],
         [NSValue valueWithPointer:@selector(accessibilityValue)],
         [NSValue valueWithPointer:@selector(accessibilityHelp)],
         [NSValue valueWithPointer:@selector(accessibilityDescription)]
       ]) {
    NSString *s = SXAXStringAttribute(el, (SEL)[selVal pointerValue]);
    if (s.length > 0) [texts addObject:s];
  }

  if ([el respondsToSelector:@selector(accessibilityChildren)]) {
    NSArray *children = [el accessibilityChildren];
    if ([children isKindOfClass:[NSArray class]]) {
      for (id child in children) {
        SXCollectPopupAXStrings(child, depth + 1, visited, texts, sawStructuredPopupRole, sawHelpTagRole);
      }
    }
  }
}

static BOOL SXIsCandidateChromiumAutofillPopup(NSWindow * _Nullable w) {
  if (!w) return NO;
  if (![[SXExtensionManager sharedManager] hasActivePasskeyExtension]) return NO;
  if (!SXIsChromiumNativeWindow(w) || SXIsDevToolsChromeWindow(w)) return NO;
  if (SXIsWindowStealthLocked(w) ||
      SXIsWindowNativeDialogReplaced(w) ||
      SXIsWindowNativeDialogProbing(w) ||
      SXIsWindowAllowedRichModal(w) ||
      SXIsWindowPasskeyMirrored(w)) {
    return NO;
  }
  if ((w.styleMask & NSWindowStyleMaskTitled) != 0) return NO;
  if (w.level < NSFloatingWindowLevel) return NO;
  NSSize sz = w.frame.size;
  return (sz.width >= 100 && sz.width <= 600 && sz.height >= 24 && sz.height <= 160);
}

// Returns 1 if this floating Chromium popup is a conditional passkey autofill popup
// (e.g. "Use Passkey from Another Device"), -1 if AX is populated and NOT a passkey
// autofill popup, or 0 if AX has no strings yet and should be re-checked on next tick.
static int SXProbeChromiumPasskeyAutofillPopup(NSWindow *w) {
  NSMutableArray<NSString *> *texts = [NSMutableArray array];
  NSHashTable *visited = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
  BOOL sawStructuredRole = NO;
  BOOL sawHelpTag = NO;
  SXCollectPopupAXStrings(w, 0, visited, texts, &sawStructuredRole, &sawHelpTag);
  if (getenv("SAFARIUM_CEF_DEBUG")) {
    fprintf(stderr, "[AutofillPopup] probe win=%p level=%ld size=%.0fx%.0f structured=%d help=%d texts=%lu\n",
            (__bridge void *)w, (long)w.level, w.frame.size.width, w.frame.size.height,
            sawStructuredRole ? 1 : 0, sawHelpTag ? 1 : 0, (unsigned long)texts.count);
    fflush(stderr);
  }
  if (sawHelpTag && !sawStructuredRole) return -1;
  if (texts.count == 0) return 0;
  NSString *joined = [[texts componentsJoinedByString:@" "] lowercaseString];
  // Match Chromium's own labels in the active browser locale.
  auto bundle = CefResourceBundle::GetGlobal();
  auto matchesLabel = [&](const char *name) {
    const int labelID = cef_id_for_pack_string_name(name);
    if (!bundle || labelID < 0) return false;
    const auto label = bundle->GetLocalizedString(labelID).ToString();
    if (label.empty()) return false;
    NSString *text = [NSString stringWithUTF8String:label.c_str()];
    return [joined rangeOfString:text options:NSCaseInsensitiveSearch | NSDiacriticInsensitiveSearch].location != NSNotFound;
  };
  BOOL isPasskeyItem = matchesLabel("IDS_PASSWORD_MANAGER_USE_PASSKEY_OTHER_DEVICE") ||
                       matchesLabel("IDS_PASSWORD_MANAGER_USE_PASSKEY") ||
                       (sawStructuredRole && matchesLabel("IDS_PASSWORD_MANAGER_PASSKEY")) ||
                       ([joined containsString:@"passkey"] &&
                        (sawStructuredRole || [joined containsString:@"another device"] ||
                         [joined containsString:@"use passkey"]));
  return isPasskeyItem ? 1 : -1;
}

static void SXSuppressChromiumAutofillPopup(NSWindow *w) {
  if (getenv("SAFARIUM_CEF_DEBUG")) {
    fprintf(stderr, "[AutofillPopup] SUPPRESSED win=%p level=%ld size=%.0fx%.0f\n",
            (__bridge void *)w, (long)w.level, w.frame.size.width, w.frame.size.height);
    fflush(stderr);
  }
  objc_setAssociatedObject(w, kSXNativeDialogProbingKey, nil, OBJC_ASSOCIATION_ASSIGN);
  objc_setAssociatedObject(w, kSXNativeDialogReplacedKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  [w sx_setAlphaValue:0.0];
  [w setIgnoresMouseEvents:YES];
  [w setExcludedFromWindowsMenu:YES];
  [w sx_orderWindow:NSWindowOut relativeTo:0];
}

static void SXTrySuppressChromiumAutofillPopup(NSWindow *w, int attempt) {
  if (!w || SXIsWindowNativeDialogReplaced(w) || SXIsWindowStealthLocked(w)) {
    objc_setAssociatedObject(w, kSXNativeDialogProbingKey, nil, OBJC_ASSOCIATION_ASSIGN);
    return;
  }
  int verdict = SXProbeChromiumPasskeyAutofillPopup(w);
  if (verdict > 0) {
    SXSuppressChromiumAutofillPopup(w);
    return;
  }
  if (verdict == 0 && attempt < 4) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(25 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
      SXTrySuppressChromiumAutofillPopup(w, attempt + 1);
    });
    return;
  }
  objc_setAssociatedObject(w, kSXNativeDialogProbingKey, nil, OBJC_ASSOCIATION_ASSIGN);
  [w sx_setAlphaValue:1.0];
}

static void SXTryReplaceChromiumDialogWithNativeAlert(NSWindow *chromeWin, int attempt) {
  if (!chromeWin || !chromeWin.isVisible ||
      SXIsDevToolsChromeWindow(chromeWin) ||
      SXIsWindowAllowedRichModal(chromeWin) ||
      SXIsWindowPasskeyMirrored(chromeWin) ||
      SXIsWindowNativeDialogReplaced(chromeWin)) {
    objc_setAssociatedObject(chromeWin, kSXNativeDialogProbingKey, nil, OBJC_ASSOCIATION_ASSIGN);
    return;
  }

  NSMutableArray<NSString *> *texts = [NSMutableArray array];
  NSMutableSet<NSString *> *seenTexts = [NSMutableSet set];
  NSMutableArray<NSDictionary *> *rawButtons = [NSMutableArray array];
  NSHashTable *visited = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
  SXCollectChromiumDialogAX(chromeWin, 0, visited, texts, seenTexts, rawButtons);

  // Filter out window chrome "Close" buttons when real dialog action buttons exist.
  NSMutableArray<NSDictionary *> *actionButtons = [NSMutableArray array];
  for (NSDictionary *b in rawButtons) {
    NSString *t = b[@"title"];
    if (![t.lowercaseString isEqualToString:@"close"]) {
      [actionButtons addObject:b];
    }
  }
  if (actionButtons.count == 0) {
    actionButtons = rawButtons;
  }

  BOOL isWebAuthn = SXIsWebAuthnOrRichChromiumModal(chromeWin, texts);
  SXWebAuthnAXState *webAuthnState = isWebAuthn ? SXSnapshotWebAuthnAXState(chromeWin) : nil;
  NSString *joinedLow = [[texts componentsJoinedByString:@" "] lowercaseString];
  BOOL expectsQR = isWebAuthn && ([joinedLow containsString:@"qr"] ||
                                  [joinedLow containsString:@"scan"] ||
                                  [joinedLow containsString:@"camera"] ||
                                  [joinedLow containsString:@"phone"]);

  if (((texts.count == 0 || actionButtons.count == 0) ||
       (expectsQR && webAuthnState.qrPayload.length == 0)) && attempt < 6) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(40 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
      SXTryReplaceChromiumDialogWithNativeAlert(chromeWin, attempt + 1);
    });
    return;
  }

  objc_setAssociatedObject(chromeWin, kSXNativeDialogProbingKey, nil, OBJC_ASSOCIATION_ASSIGN);

  if (isWebAuthn) {
    NSWindow *hostWin = SXFindActiveSafariHostWindow(chromeWin);
    BOOL canMirrorNatively = hostWin != nil &&
                             webAuthnState != nil &&
                             !webAuthnState.hasTextField &&
                             (!expectsQR || webAuthnState.qrPayload.length > 0);
    if (canMirrorNatively) {
      if (getenv("SAFARIUM_CEF_DEBUG")) {
        fprintf(stderr, "[PasskeySheet] Presenting native Liquid Glass sheet: headline='%s' hasQR=%d buttons=%lu\n",
                webAuthnState.headline.UTF8String, webAuthnState.qrPayload.length > 0 ? 1 : 0,
                (unsigned long)webAuthnState.actionButtons.count);
        fflush(stderr);
      }
      SXPasskeySheetController *ctrl = [[SXPasskeySheetController alloc] initWithChromeWindow:chromeWin
                                                                                   hostWindow:hostWin
                                                                                 initialState:webAuthnState];
      [ctrl present];
      return;
    }
    // Fallback (e.g. PIN input or unpatched CEF without QR AX value): keep interactive Chromium modal
    // strictly attached ABOVE the active SafariWindow so it can NEVER drop behind the browser.
    SXAttachRichModalAboveHostWindow(chromeWin);
    return;
  }

  if (texts.count == 0 || actionButtons.count == 0) {
    // Non-button interactive Chromium modal — attach cleanly above host window so it never goes behind.
    SXAttachRichModalAboveHostWindow(chromeWin);
    return;
  }

  // Order the ugly clipped Chromium dialog completely out of WindowServer and park it
  // offscreen (unconstrained) so zero pixels can ever appear at the bottom-left screen edge,
  // while keeping its widget alive until our native NSAlert button invokes Chromium's callback.
  objc_setAssociatedObject(chromeWin, kSXNativeDialogReplacedKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  [chromeWin sx_setAlphaValue:0.0];
  [chromeWin setIgnoresMouseEvents:YES];
  [chromeWin setExcludedFromWindowsMenu:YES];
  [chromeWin setCollectionBehavior:NSWindowCollectionBehaviorTransient |
                                   NSWindowCollectionBehaviorIgnoresCycle |
                                   NSWindowCollectionBehaviorStationary];
  [chromeWin setSharingType:NSWindowSharingNone];
  [chromeWin setFrame:NSMakeRect(-30000, -30000, 1, 1) display:NO];
  [chromeWin sx_orderWindow:NSWindowOut relativeTo:0];
  [NSApp removeWindowsItem:chromeWin];

  NSString *headline = texts[0];
  NSMutableArray<NSString *> *bodyLines = [NSMutableArray array];
  BOOL inBulletList = NO;
  for (NSUInteger i = 1; i < texts.count; ++i) {
    NSString *line = texts[i];
    if ([line hasSuffix:@":"]) {
      inBulletList = YES;
      [bodyLines addObject:line];
    } else if (inBulletList) {
      [bodyLines addObject:[NSString stringWithFormat:@"• %@", line]];
    } else {
      [bodyLines addObject:line];
    }
  }

  // Put positive/primary action first (accented Liquid Glass default button on right in NSAlert),
  // and Deny/Cancel second (Escape key).
  NSMutableArray<NSDictionary *> *primaryBtns = [NSMutableArray array];
  NSMutableArray<NSDictionary *> *cancelBtns = [NSMutableArray array];
  for (NSDictionary *b in actionButtons) {
    if (SXIsCancelLikeButtonTitle(b[@"title"])) {
      [cancelBtns addObject:b];
    } else {
      [primaryBtns addObject:b];
    }
  }
  NSMutableArray<NSDictionary *> *orderedButtons = [NSMutableArray arrayWithArray:primaryBtns];
  [orderedButtons addObjectsFromArray:cancelBtns];

  NSAlert *alert = [[NSAlert alloc] init];
  alert.alertStyle = NSAlertStyleInformational;
  alert.messageText = headline;
  alert.informativeText = [bodyLines componentsJoinedByString:@"\n"];
  NSImage *extIcon = SXLookupExtensionIconForMessage(headline);
  if (extIcon) {
    alert.icon = extIcon;
  }
  for (NSDictionary *b in orderedButtons) {
    NSButton *nsBtn = [alert addButtonWithTitle:b[@"title"]];
    if (SXIsCancelLikeButtonTitle(b[@"title"])) {
      nsBtn.keyEquivalent = @"\033";
    }
  }

  NSWindow *hostWindow = chromeWin.parentWindow ?: chromeWin.sheetParent;
  if (!hostWindow || SXIsChromiumNativeWindow(hostWindow)) {
    hostWindow = NSApp.mainWindow ?: NSApp.keyWindow;
    if (SXIsChromiumNativeWindow(hostWindow)) {
      hostWindow = nil;
      for (NSWindow *cand in NSApp.windows) {
        if (cand.isVisible && !SXIsChromiumNativeWindow(cand)) {
          hostWindow = cand;
          break;
        }
      }
    }
  }

  void (^handleResponse)(NSModalResponse) = ^(NSModalResponse response) {
    NSInteger idx = (NSInteger)(response - NSAlertFirstButtonReturn);
    id axBtn = (idx >= 0 && idx < (NSInteger)orderedButtons.count) ? orderedButtons[idx][@"element"] : nil;
    if (axBtn && [axBtn respondsToSelector:@selector(accessibilityPerformPress)]) {
      [axBtn accessibilityPerformPress];
    } else {
      // The source was ordered out before presentation. Cancellation must
      // still release it when the sheet's parent closes without a selection.
      [chromeWin close];
    }
  };

  if (getenv("SAFARIUM_CEF_DEBUG")) {
    fprintf(stderr, "[NativeDialog] Intercepted Chromium dialog: headline='%s' bodyLines=%lu buttons=%lu sheetParent=%p parent=%p\n",
            headline.UTF8String, (unsigned long)bodyLines.count, (unsigned long)orderedButtons.count,
            (__bridge void *)chromeWin.sheetParent, (__bridge void *)chromeWin.parentWindow);
    fflush(stderr);
  }

  if (hostWindow && hostWindow.attachedSheet == nil) {
    [alert beginSheetModalForWindow:hostWindow completionHandler:handleResponse];
  } else {
    handleResponse([alert runModal]);
  }
}

@implementation NSWindow (SXStealthBlocker)

- (void)sx_orderWindow:(NSWindowOrderingMode)place relativeTo:(NSInteger)otherWin {
  if (place != NSWindowOut && SXShouldStealthBlockWindow(self)) {
    [self sx_setAlphaValue:0.0];
    [self sx_orderWindow:NSWindowOut relativeTo:0];
    return;
  }
  if (place != NSWindowOut && (SXIsWindowNativeDialogReplaced(self) || SXIsWindowPasskeyMirrored(self))) {
    [self sx_setAlphaValue:0.0];
    return;
  }
  if (place != NSWindowOut && SXIsWindowAllowedRichModal(self)) {
    NSWindow *hostWin = self.parentWindow ?: SXFindActiveSafariHostWindow(self);
    if (hostWin && self.parentWindow != hostWin) {
      [hostWin addChildWindow:self ordered:NSWindowAbove];
    }
    // Never allow Chromium's kShowInactive (`orderWindow:NSWindowBelow relativeTo:mainWindow`) to push
    // an active rich modal / passkey dialog behind the browser window.
    if (place == NSWindowBelow && hostWin) {
      [self sx_orderWindow:NSWindowAbove relativeTo:hostWin.windowNumber];
      return;
    }
    [self sx_orderWindow:place relativeTo:otherWin];
    return;
  }
  if (place != NSWindowOut && SXIsCandidateChromiumAutofillPopup(self)) {
    int verdict = SXProbeChromiumPasskeyAutofillPopup(self);
    if (verdict > 0) {
      SXSuppressChromiumAutofillPopup(self);
      return;
    }
    if (verdict == 0) {
      objc_setAssociatedObject(self, kSXNativeDialogProbingKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
      [self sx_setAlphaValue:0.0];
      [self sx_orderWindow:place relativeTo:otherWin];
      dispatch_async(dispatch_get_main_queue(), ^{
        SXTrySuppressChromiumAutofillPopup(self, 0);
      });
      return;
    }
  }
  if (place != NSWindowOut && SXIsCandidateChromiumModalDialog(self)) {
    objc_setAssociatedObject(self, kSXNativeDialogProbingKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [self sx_setAlphaValue:0.0];
    [self setIgnoresMouseEvents:YES];
    [self sx_orderWindow:place relativeTo:otherWin];
    dispatch_async(dispatch_get_main_queue(), ^{
      SXTryReplaceChromiumDialogWithNativeAlert(self, 0);
    });
    return;
  }
  [self sx_orderWindow:place relativeTo:otherWin];
}

- (void)sx_makeKeyAndOrderFront:(nullable id)sender {
  if (SXShouldStealthBlockWindow(self) || SXIsWindowNativeDialogReplaced(self) || SXIsWindowPasskeyMirrored(self)) {
    [self sx_orderWindow:NSWindowOut relativeTo:0];
    return;
  }
  [self sx_makeKeyAndOrderFront:sender];
}

- (void)sx_orderFront:(nullable id)sender {
  if (SXShouldStealthBlockWindow(self) || SXIsWindowNativeDialogReplaced(self) || SXIsWindowPasskeyMirrored(self)) {
    [self sx_orderWindow:NSWindowOut relativeTo:0];
    return;
  }
  [self sx_orderFront:sender];
}

- (void)sx_orderFrontRegardless {
  if (SXShouldStealthBlockWindow(self) || SXIsWindowNativeDialogReplaced(self) || SXIsWindowPasskeyMirrored(self)) {
    [self sx_orderWindow:NSWindowOut relativeTo:0];
    return;
  }
  [self sx_orderFrontRegardless];
}

- (void)sx_deminiaturize:(nullable id)sender {
  if (SXShouldStealthBlockWindow(self) || SXIsWindowNativeDialogReplaced(self) || SXIsWindowPasskeyMirrored(self)) {
    return;
  }
  [self sx_deminiaturize:sender];
}

- (void)sx_setAlphaValue:(CGFloat)alphaValue {
  if (SXShouldStealthBlockWindow(self) ||
      SXIsWindowNativeDialogReplaced(self) ||
      SXIsWindowNativeDialogProbing(self) ||
      SXIsWindowPasskeyMirrored(self)) {
    [self sx_setAlphaValue:0.0];
    return;
  }
  [self sx_setAlphaValue:alphaValue];
}

- (NSRect)sx_constrainFrameRect:(NSRect)frameRect toScreen:(nullable NSScreen *)screen {
  if (SXShouldStealthBlockWindow(self) ||
      SXIsWindowNativeDialogReplaced(self) ||
      SXIsWindowPasskeyMirrored(self)) {
    return frameRect;
  }
  return [self sx_constrainFrameRect:frameRect toScreen:screen];
}

- (BOOL)sx_canBecomeKeyWindow {
  if (SXShouldStealthBlockWindow(self) ||
      SXIsWindowNativeDialogReplaced(self) ||
      SXIsWindowPasskeyMirrored(self)) return NO;
  return [self sx_canBecomeKeyWindow];
}

- (BOOL)sx_canBecomeMainWindow {
  if (SXShouldStealthBlockWindow(self) ||
      SXIsWindowNativeDialogReplaced(self) ||
      SXIsWindowPasskeyMirrored(self)) return NO;
  return [self sx_canBecomeMainWindow];
}

- (BOOL)sx_isExcludedFromWindowsMenu {
  if (SXShouldStealthBlockWindow(self) ||
      SXIsWindowNativeDialogReplaced(self) ||
      SXIsWindowPasskeyMirrored(self)) return YES;
  return [self sx_isExcludedFromWindowsMenu];
}

@end

static void SXSwizzleNSWindowMethod(SEL origSel, SEL swizzledSel) {
  Class cls = [NSWindow class];
  Method orig = class_getInstanceMethod(cls, origSel);
  Method swizzled = class_getInstanceMethod(cls, swizzledSel);
  if (orig && swizzled) {
    method_exchangeImplementations(orig, swizzled);
  }
}

void SXInstallStealthWindowBlocker(void) {
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    SXSwizzleNSWindowMethod(@selector(orderWindow:relativeTo:), @selector(sx_orderWindow:relativeTo:));
    SXSwizzleNSWindowMethod(@selector(makeKeyAndOrderFront:), @selector(sx_makeKeyAndOrderFront:));
    SXSwizzleNSWindowMethod(@selector(orderFront:), @selector(sx_orderFront:));
    SXSwizzleNSWindowMethod(@selector(orderFrontRegardless), @selector(sx_orderFrontRegardless));
    SXSwizzleNSWindowMethod(@selector(deminiaturize:), @selector(sx_deminiaturize:));
    SXSwizzleNSWindowMethod(@selector(setAlphaValue:), @selector(sx_setAlphaValue:));
    SXSwizzleNSWindowMethod(@selector(constrainFrameRect:toScreen:), @selector(sx_constrainFrameRect:toScreen:));
    SXSwizzleNSWindowMethod(@selector(canBecomeKeyWindow), @selector(sx_canBecomeKeyWindow));
    SXSwizzleNSWindowMethod(@selector(canBecomeMainWindow), @selector(sx_canBecomeMainWindow));
    SXSwizzleNSWindowMethod(@selector(isExcludedFromWindowsMenu), @selector(sx_isExcludedFromWindowsMenu));
  });
}

void SXLockWindowPermanentlyHidden(NSWindow * _Nullable window) {
  if (!window) return;
  SXInstallStealthWindowBlocker();
  BOOL alreadyLocked = SXIsWindowStealthLocked(window);
  objc_setAssociatedObject(window, kSXStealthHiddenWindowKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  if (alreadyLocked) {
    [window sx_setAlphaValue:0.0];
    [window sx_orderWindow:NSWindowOut relativeTo:0];
    return;
  }
  [window setExcludedFromWindowsMenu:YES];
  [window setCollectionBehavior:NSWindowCollectionBehaviorTransient |
                                NSWindowCollectionBehaviorIgnoresCycle |
                                NSWindowCollectionBehaviorStationary];
  [window setSharingType:NSWindowSharingNone];
  [window setIgnoresMouseEvents:YES];
  [window setCanHide:NO];
  [window setHidesOnDeactivate:NO];
  if ([window respondsToSelector:@selector(setAccessibilityElement:)]) {
    [window setAccessibilityElement:NO];
  }
  [window setFrame:NSMakeRect(-30000, -30000, 100, 100) display:NO];
  [window sx_setAlphaValue:0.0];
  [window sx_orderWindow:NSWindowOut relativeTo:0];
  [NSApp removeWindowsItem:window];
}

#if defined(SX_EMBEDDED_BROWSER_WINDOWS)
void SXMarkNativeDevToolsWindow(NSWindow *window) {
  if (!window || [objc_getAssociatedObject(window, kSXNativeDevToolsWindowKey) boolValue]) return;
  const BOOL wasLocked = SXIsWindowStealthLocked(window);
  const BOOL wasProbing = SXIsWindowNativeDialogProbing(window);
  objc_setAssociatedObject(window, kSXNativeDevToolsWindowKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  objc_setAssociatedObject(window, kSXStealthHiddenWindowKey, nil, OBJC_ASSOCIATION_ASSIGN);
  objc_setAssociatedObject(window, kSXNativeDialogProbingKey, nil, OBJC_ASSOCIATION_ASSIGN);

  // CEF may order its window before OnAfterCreated supplies its identity.
  // Undo only the changes made to this confirmed inspector by the blocker.
  if (wasLocked) {
    window.excludedFromWindowsMenu = NO;
    window.collectionBehavior = NSWindowCollectionBehaviorDefault;
    window.sharingType = NSWindowSharingReadOnly;
    window.canHide = YES;
    [window setAccessibilityElement:YES];
    NSScreen *screen = NSApp.keyWindow.screen ?: NSScreen.mainScreen;
    if (screen) {
      NSRect area = screen.visibleFrame;
      CGFloat width = MIN(1000, NSWidth(area));
      CGFloat height = MIN(700, NSHeight(area));
      [window setFrame:NSMakeRect(NSMidX(area) - width / 2, NSMidY(area) - height / 2,
                                  width, height) display:NO];
    }
  }
  if (wasLocked || wasProbing) {
    window.ignoresMouseEvents = NO;
    window.alphaValue = 1;
  }
}
#endif

void SXBeginHiddenChromeWindowCreation(void) {
  SXInstallStealthWindowBlocker();
  gSXHiddenChromeWindowCreationDepth.fetch_add(1, std::memory_order_acq_rel);
}

void SXEndHiddenChromeWindowCreation(void) {
  int prev = gSXHiddenChromeWindowCreationDepth.fetch_sub(1, std::memory_order_acq_rel);
  if (prev <= 0) {
    gSXHiddenChromeWindowCreationDepth.store(0, std::memory_order_release);
  }
}
