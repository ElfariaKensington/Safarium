// SXApp.mm
// Browser-process CefApp implementation with strict anti-guardrail compliance
// and native AppKit message-pump integration.

#import "SXApp.h"
#import "SXExtensionManager.h"
#import "SXInternal.h"
#import "SXMediaTranscodeServer.h"
#import "SXPrivacyEngine.h"

#include <unordered_map>

#include "include/base/cef_callback.h"
#include "include/cef_client.h"
#include "include/cef_display_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_request_handler.h"
#include "include/cef_task.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <atomic>
#include <mutex>
#include <unordered_set>

static const void *kSXStealthHiddenWindowKey = &kSXStealthHiddenWindowKey;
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
  NSString *title = w.title ?: @"";
  return [title rangeOfString:@"DevTools" options:NSCaseInsensitiveSearch].location != NSNotFound;
}

static BOOL SXIsWindowStealthLocked(NSWindow * _Nullable w) {
  if (!w) return NO;
  return [objc_getAssociatedObject(w, kSXStealthHiddenWindowKey) boolValue];
}

static BOOL SXShouldStealthBlockWindow(NSWindow * _Nullable w) {
  if (!w) return NO;
  if (SXIsWindowStealthLocked(w)) return YES;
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
  [rootStack setCustomSpacing:6.0 afterView:titleLabel];

  if (state.bodyText.length > 0) {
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
    NSStackView *listStack = [[NSStackView alloc] init];
    listStack.orientation = NSUserInterfaceLayoutOrientationVertical;
    listStack.alignment = NSLayoutAttributeWidth;
    listStack.spacing = 6.0;
    listStack.translatesAutoresizingMaskIntoConstraints = NO;
    for (NSDictionary *b in optionBtns) {
      NSInteger tag = (NSInteger)_boundButtonElements.count;
      [_boundButtonElements addObject:b[@"element"]];
      NSButton *optBtn = [NSButton buttonWithTitle:(b[@"title"] ?: @"Option")
                                            target:self
                                            action:@selector(handleMirroredButtonClick:)];
      optBtn.tag = tag;
      optBtn.bezelStyle = NSBezelStylePush;
      optBtn.controlSize = NSControlSizeLarge;
      optBtn.translatesAutoresizingMaskIntoConstraints = NO;
      [optBtn setAccessibilityIdentifier:[NSString stringWithFormat:@"passkeyOptionButton_%ld", (long)tag]];
      [optBtn.heightAnchor constraintEqualToConstant:30.0].active = YES;
      [listStack addArrangedSubview:optBtn];
    }
    [rootStack addArrangedSubview:listStack];
    [listStack.widthAnchor constraintEqualToConstant:innerW].active = YES;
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
    // Stacked macOS 27 alerts place secondary/primary above Cancel
    for (NSInteger i = (NSInteger)bottomButtons.count - 1; i >= 0; --i) {
      [btnStack addArrangedSubview:bottomButtons[(NSUInteger)i]];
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

static void SXTryReplaceChromiumDialogWithNativeAlert(NSWindow *chromeWin, int attempt) {
  if (!chromeWin || !chromeWin.isVisible ||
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
    } else if (chromeWin.isVisible) {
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

namespace {

static void SXHideRogueWindow(CefRefPtr<CefBrowser> browser) {
  if (!browser || !browser->GetHost()) return;
  NSView *v = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
  if (v && v.window) {
    NSWindow *w = v.window;
    SXLockWindowPermanentlyHidden(w);
    dispatch_async(dispatch_get_main_queue(), ^{
      SXLockWindowPermanentlyHidden(w);
    });
  }
}

/// Traps ANY unexpected Chrome-style top-level browser window (for example from
/// `chrome.runtime.openOptionsPage()`, extension service worker `chrome.tabs.create()`,
/// or Chrome UI popups), immediately hides & closes the rogue Chrome window, and
/// routes the target URL into a native Safarium tab via `SXEngineRuntimeRequestNewTabNotification`.
class SXRogueChromeWindowTrapClient : public CefClient,
                                      public CefLifeSpanHandler,
                                      public CefDisplayHandler,
                                      public CefRequestHandler {
 public:
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

  void HideAndCloseRogueBrowser(CefRefPtr<CefBrowser> browser, const std::string& urlStr) {
    CEF_REQUIRE_UI_THREAD();
    if (!browser) return;
    if (urlStr.rfind("devtools://", 0) == 0) {
      return;
    }
    int bid = browser->GetIdentifier();
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[RogueChromeTrap] bid=%d url=%s\n", bid, urlStr.c_str());
      fflush(stderr);
    }

    // Remember the size Chrome gave the window (chrome.windows.create width/height) before hiding moves it
    // offscreen at 100x100: an extension popout is re-created at that size.
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (!window_sizes_.count(bid) && browser->GetHost()) {
        NSView *v = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
        NSSize size = v.window ? [v.window contentRectForFrameRect:v.window.frame].size : NSZeroSize;
        if (size.width > 120 && size.height > 120) window_sizes_[bid] = size;
      }
    }

    // Hide the rogue NSWindow immediately so zero raw Chrome frames ever flash on screen.
    SXHideRogueWindow(browser);

    bool shouldForward = false;
    if (!urlStr.empty() && urlStr != "about:blank") {
      std::lock_guard<std::mutex> lock(mu_);
      if (forwarded_ids_.insert(bid).second) {
        shouldForward = true;
      }
    }

    if (shouldForward) {
      NSString *nsStr = [NSString stringWithUTF8String:urlStr.c_str()];
      NSURL *url = nsStr.length > 0 ? [NSURL URLWithString:nsStr] : nil;
      // An extension's own page in a small window is `chrome.windows.create({type: 'popup'})` (Bitwarden's item
      // pop-out, password generator, ...): open it as Safarium's native extension popout window. It used to be
      // forwarded as a tab request, which never showed up, so the extension's pop-out buttons did nothing.
      NSSize size = NSZeroSize;
      {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = window_sizes_.find(bid);
        if (it != window_sizes_.end()) size = it->second;
      }
      bool isExtensionPage = [url.scheme isEqualToString:@"chrome-extension"] && url.host.length > 0;
      bool looksLikePopout = size.width > 0 && size.width <= 900;
      if (getenv("SAFARIUM_CEF_DEBUG")) {
        fprintf(stderr, "[RogueChromeTrap] forward bid=%d ext=%d size=%.0fx%.0f\n", bid, isExtensionPage ? 1 : 0,
                size.width, size.height);
        fflush(stderr);
      }
      if (url && isExtensionPage && looksLikePopout) {
        NSString *extId = url.host;
        CGFloat w = size.width, h = size.height;
        dispatch_async(dispatch_get_main_queue(), ^{
          [[SXExtensionManager sharedManager] openPopoutWindowForExtensionID:extId
                                                                         url:url
                                                                       width:w
                                                                      height:h
                                                                        left:-1
                                                                         top:-1];
        });
      } else if (url) {
        dispatch_async(dispatch_get_main_queue(), ^{
          [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url];
        });
      }
      if (browser->GetHost()) {
        browser->GetHost()->CloseBrowser(true);
      }
    }
  }

  void ForceCloseIfStillAlive(CefRefPtr<CefBrowser> browser) {
    CEF_REQUIRE_UI_THREAD();
    if (!browser || !browser->GetHost()) return;
    SXHideRogueWindow(browser);
    browser->GetHost()->CloseBrowser(true);
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    [[SXEngineRuntime sharedRuntime] noteBrowserCreated];
    if (!browser) return;
    std::string urlStr;
    if (browser->GetMainFrame()) {
      urlStr = browser->GetMainFrame()->GetURL().ToString();
    }
    HideAndCloseRogueBrowser(browser, urlStr);
    // Safety net: if a rogue Chrome browser stays at about:blank and never triggers
    // OnBeforeBrowse/OnAddressChange, close it automatically within 800ms.
    if (urlStr.empty() || urlStr == "about:blank") {
      CefRefPtr<SXRogueChromeWindowTrapClient> selfRef(this);
      CefPostDelayedTask(
          TID_UI,
          CefCreateClosureTask(base::BindOnce(
              &SXRogueChromeWindowTrapClient::ForceCloseIfStillAlive, selfRef,
              browser)),
          800);
    }
  }

  bool OnBeforeBrowse(CefRefPtr<CefBrowser> browser,
                      CefRefPtr<CefFrame> frame,
                      CefRefPtr<CefRequest> request,
                      bool user_gesture,
                      bool is_redirect) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame || !frame->IsMain() || !request) return false;
    std::string urlStr = request->GetURL().ToString();
    if (!urlStr.empty() && urlStr != "about:blank") {
      HideAndCloseRogueBrowser(browser, urlStr);
      return true;  // Cancel load in rogue Chrome window.
    }
    return false;
  }

  bool OnOpenURLFromTab(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        const CefString& target_url,
                        WindowOpenDisposition target_disposition,
                        bool user_gesture) override {
    CEF_REQUIRE_UI_THREAD();
    std::string urlStr = target_url.ToString();
    if (!urlStr.empty() && urlStr != "about:blank") {
      HideAndCloseRogueBrowser(browser, urlStr);
      return true;
    }
    return false;
  }

  void OnAddressChange(CefRefPtr<CefBrowser> browser,
                       CefRefPtr<CefFrame> frame,
                       const CefString& url) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame || !frame->IsMain()) return;
    HideAndCloseRogueBrowser(browser, url.ToString());
  }

  bool OnBeforePopup(CefRefPtr<CefBrowser> browser,
                     CefRefPtr<CefFrame> frame,
                     int popup_id,
                     const CefString& target_url,
                     const CefString& target_frame_name,
                     WindowOpenDisposition target_disposition,
                     bool user_gesture,
                     const CefPopupFeatures& popupFeatures,
                     CefWindowInfo& windowInfo,
                     CefRefPtr<CefClient>& client,
                     CefBrowserSettings& settings,
                     CefRefPtr<CefDictionaryValue>& extra_info,
                     bool* no_javascript_access) override {
    CEF_REQUIRE_UI_THREAD();
    std::string urlStr = target_url.ToString();
    if (!urlStr.empty()) {
      NSString *nsStr = [NSString stringWithUTF8String:urlStr.c_str()];
      NSURL *url = nsStr.length > 0 ? [NSURL URLWithString:nsStr] : nil;
      if (url) {
        dispatch_async(dispatch_get_main_queue(), ^{
          [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url];
        });
      }
    }
    return true;
  }

  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    [[SXEngineRuntime sharedRuntime] noteBrowserClosed];
    if (!browser) return;
    std::lock_guard<std::mutex> lock(mu_);
    forwarded_ids_.erase(browser->GetIdentifier());
    window_sizes_.erase(browser->GetIdentifier());
  }

 private:
  std::mutex mu_;
  std::unordered_set<int> forwarded_ids_;
  std::unordered_map<int, NSSize> window_sizes_;
  IMPLEMENT_REFCOUNTING(SXRogueChromeWindowTrapClient);
};

}  // namespace

void SXBrowserApp::OnBeforeCommandLineProcessing(
    const CefString& process_type,
    CefRefPtr<CefCommandLine> command_line) {
  // Only adjust switches for the main browser process.
  if (!process_type.empty()) {
    return;
  }

  // STRICT ANTI-GUARDRAIL & REAL-BROWSER COMPLIANCE:
  // - Never add --enable-automation, --headless, or --remote-debugging-port.
  // - Preserve Chromium's genuine User-Agent, Sec-CH-UA Client Hints, and TLS/HTTP2 stack.
  // - Avoid macOS Keychain modal password prompt during local ad-hoc signed runs
  //   unless SAFARIUM_USE_SYSTEM_KEYCHAIN=1 is explicitly set.
  const char* useSystemKeychain = getenv("SAFARIUM_USE_SYSTEM_KEYCHAIN");
  if (!useSystemKeychain || strcmp(useSystemKeychain, "1") != 0) {
    command_line->AppendSwitch("use-mock-keychain");
  }

  // Ensure smooth scrolling & hardware acceleration are active on Apple Silicon.
  command_line->AppendSwitch("enable-smooth-scrolling");
  // Chromium hides a page as soon as its window is occluded and drops its surface, so every return from a Space
  // switch (video fullscreen, another app's fullscreen, Mission Control) showed white until the page repainted.
  // Trade-off: a page in a covered window keeps running like a visible one (as warm background tabs already do).
  // CEF's WasHidden doesn't hide a windowed page (visibilityState stays "visible"), and real hiding drops the
  // surface again, so there is no cheaper delayed variant.
  command_line->AppendSwitch("disable-backgrounding-occluded-windows");
  if (getenv("SAFARIUM_SCROLL_DEBUG")) {
    command_line->AppendSwitch("disable-renderer-backgrounding");
  }
  // Allow native AppKit NSGlassEffectView video HUD buttons to call HTMLMediaElement.play() reliably.
  command_line->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");

  // Enforce Safari-grade process-per-tab / strict site & origin isolation so each website
  // (e.g. reddit.com, google.com) runs in its own dedicated OS renderer process in Activity Monitor.
  command_line->AppendSwitch("site-per-process");
  command_line->AppendSwitch("origin-keyed-processes-by-default");

  // Keep Chromium BackForwardCache + PaintHolding (same-origin AND cross-origin) + Prerender2 active
  // for zero-flash Back/Forward, Speculation Rules prerender/prefetch, and link navigations,
  // enable ThirdPartyStoragePartitioning + PartitionedCookies, and opt into V8CompileHints.
  // Note: Do NOT enable experimental BlinkGeometryMapperViewportFastPath (breaks cull-rect /
  // IntersectionObserver / content-visibility on virtualized feeds like Reddit with html border-top)
  // and do NOT pass experimental V8 --future/--minor-ms/high-priority JIT thread overrides that
  // starve Viz raster/compositor threads during heavy infinite-scroll sessions.
  command_line->AppendSwitchWithValue("enable-features", "BackForwardCache:enable_same_site/true/all_extensions_allowed/true/TimeToLiveInBackForwardCacheInSeconds/600,BackForwardCacheMemoryControls,AllowPageWithIDBConnectionInBFCache,PaintHolding,PaintHoldingCrossOrigin,Prerender2,ThirdPartyStoragePartitioning,PartitionedCookies,OverscrollEffectOnNonRootScrollers,ElasticOverscrollBackgroundPaintLocationFix,ElasticOverscrollUseEventDeltaForAxisSelection,V8CompileHints");

  // Disable Privacy Sandbox / Topics / FLEDGE / Attribution Reporting telemetry while keeping
  // Private State Tokens (TrustTokens) enabled so Incognito anti-fraud checks (Google/Cloudflare) avoid CAPTCHAs.
  // FedCm: Chromium's FedCM account chooser (IdentityDialogController::TrySetAccountView) reads
  // the tab's TabFeatures, which CEF Alloy-style browsers never create -> SIGSEGV at 0x8 in the
  // browser process whenever a site's "Sign in with Google" One Tap reaches the accounts dialog.
  // Safari has no FedCM either; with the API hidden (disable-blink-features) Google Identity
  // Services and other IdPs fall back to their iframe / popup flows.
  command_line->AppendSwitchWithValue("disable-features", "PrivacySandboxAdsAPIsOverride,BrowsingTopics,InterestGroupStorage,Fledge,AttributionReportingCrossAppWeb,ConversionMeasurement,OptimizationHints,InterestFeedContentSuggestions,FedCm");
  // Web Share has no share sheet behind it in this embedding: navigator.share() never settled, so share buttons
  // on sites (YouTube, news) silently did nothing. Hidden, sites fall back to their own copy-link / share menus.
  // Document Picture-in-Picture likewise has no window behind it here (requestWindow() rejects with an internal
  // error), so sites that feature-detect it (Meet, players' mini views) broke instead of using video PiP.
  command_line->AppendSwitchWithValue("disable-blink-features", "FedCm,WebShare,DocumentPictureInPictureAPI");

  // Disable Chromium's built-in macOS HistorySwiper / HistoryOverlayView (circular Back/Forward arrows);
  // Safarium's native AppKit SwipeNavigationController handles 120Hz Safari page-slide gestures exclusively.
  command_line->AppendSwitchWithValue("overscroll-history-navigation", "0");

  // Disable Chrome's first-run / welcome promos and unused component-updater/telemetry pings.
  command_line->AppendSwitch("no-first-run");
  command_line->AppendSwitch("no-default-browser-check");
  command_line->AppendSwitch("disable-component-update");
  command_line->AppendSwitch("disable-domain-reliability");

  // Load persisted MV3 extensions from ~/Library/Application Support/Safarium/Profile/SafariumExtensions/
  NSArray<NSString *> *extDirs = [[SXEngineRuntime sharedRuntime] startupExtensionDirectories];
  if (extDirs.count > 0) {
    NSString *joined = [extDirs componentsJoinedByString:@","];
    command_line->AppendSwitchWithValue("load-extension", CefString(joined.UTF8String));
  }
}

void SXBrowserApp::OnContextInitialized() {
  SXInstallStealthWindowBlocker();
  SXMediaTranscodeServer::Shared().Start();
  if (NSThread.isMainThread) {
    [[SXEngineRuntime sharedRuntime] markContextInitialized];
  } else {
    dispatch_async(dispatch_get_main_queue(), ^{
      [[SXEngineRuntime sharedRuntime] markContextInitialized];
    });
  }
}

void SXBrowserApp::OnBeforeChildProcessLaunch(
    CefRefPtr<CefCommandLine> command_line) {
  auto& srv = SXMediaTranscodeServer::Shared();
  if (!srv.IsRunning()) {
    srv.Start();
  }
  if (srv.IsRunning() && srv.Port() > 0) {
    command_line->AppendSwitchWithValue("sx-media-proxy-port", std::to_string(srv.Port()));
    command_line->AppendSwitchWithValue("sx-media-proxy-token", srv.Token());
  }

  // Deliver the live privacy policy synchronously to every newly spawned renderer subprocess
  // so document-start anti-fingerprinting never races async IPC on cross-origin process swaps.
  if (command_line && command_line->GetSwitchValue("type").ToString() == "renderer") {
    auto snap = sx::privacy::SXPrivacyEngine::Shared().Snapshot();
    if (snap) {
      command_line->AppendSwitchWithValue("sx-privacy-fp", snap->advanced_fingerprint ? "1" : "0");
      command_line->AppendSwitchWithValue("sx-privacy-scope", std::to_string(snap->advanced_fingerprint_scope));
      command_line->AppendSwitchWithValue("sx-privacy-gpc", snap->global_privacy_control ? "1" : "0");
      command_line->AppendSwitchWithValue("sx-privacy-level", std::to_string(snap->protection_level));
      command_line->AppendSwitchWithValue("sx-privacy-cb-default", std::to_string(snap->content_blockers_default));
      command_line->AppendSwitchWithValue("sx-privacy-mic-default", std::to_string(snap->microphone_default));
      command_line->AppendSwitchWithValue("sx-privacy-cam-default", std::to_string(snap->camera_default));
      command_line->AppendSwitchWithValue("sx-privacy-salt",
                                          sx::privacy::SXPrivacyEngine::Shared().NormalSessionSalt());
      auto appendHostSet = [&](const char* sw, const std::unordered_set<std::string>& hosts) {
        if (hosts.empty()) return;
        std::string joined;
        for (const auto& h : hosts) {
          if (joined.size() + h.size() + 1 > 4096) break;
          if (!joined.empty()) joined.push_back(',');
          joined += h;
        }
        if (!joined.empty()) {
          command_line->AppendSwitchWithValue(sw, joined);
        }
      };
      appendHostSet("sx-privacy-disabled-hosts", snap->content_blockers_disabled_hosts);
      appendHostSet("sx-privacy-enabled-hosts", snap->content_blockers_enabled_hosts);
      appendHostSet("sx-privacy-mic-allowed-hosts", snap->microphone_allowed_hosts);
      appendHostSet("sx-privacy-cam-allowed-hosts", snap->camera_allowed_hosts);
    }

    // Pass localized extension display names to sandboxed renderer subprocesses (where Seatbelt blocks
    // reading Profile/SafariumExtensions/registry.json) so Activity Monitor shows "<Ext> Web Extension".
    NSArray<SXExtensionItem *> *installedExts = [[SXExtensionManager sharedManager] installedExtensions];
    if (installedExts.count > 0) {
      std::string extMap;
      for (SXExtensionItem *item in installedExts) {
        if (item.extensionID.length == 0 || item.name.length == 0) continue;
        NSString *cleanName = [[item.name stringByReplacingOccurrencesOfString:@";" withString:@" "]
            stringByReplacingOccurrencesOfString:@"=" withString:@" "];
        std::string entry = std::string(item.extensionID.lowercaseString.UTF8String) + "=" +
                            std::string(cleanName.UTF8String);
        if (extMap.size() + entry.size() + 1 > 4096) break;
        if (!extMap.empty()) extMap.push_back(';');
        extMap += entry;
      }
      if (!extMap.empty()) {
        command_line->AppendSwitchWithValue("sx-ext-names", extMap);
      }
    }
  }
}

void SXBrowserApp::OnScheduleMessagePumpWork(int64_t delay_ms) {
  [[SXEngineRuntime sharedRuntime] scheduleMessagePumpWorkWithDelayMs:delay_ms];
}

bool SXBrowserApp::OnAlreadyRunningAppRelaunch(
    CefRefPtr<CefCommandLine> command_line,
    const CefString& current_directory) {
  dispatch_async(dispatch_get_main_queue(), ^{
    [NSApp activateIgnoringOtherApps:YES];
  });
  return true;
}

CefRefPtr<CefClient> SXBrowserApp::GetDefaultClient() {
  if (getenv("SAFARIUM_CEF_DEBUG")) {
    fprintf(stderr, "[SXApp] GetDefaultClient() invoked\n");
    fflush(stderr);
  }
  if (!default_client_) {
    default_client_ = new SXRogueChromeWindowTrapClient();
  }
  return default_client_;
}
