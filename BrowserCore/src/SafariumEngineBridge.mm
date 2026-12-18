// SafariumEngineBridge.mm
// Objective-C++ implementation of the BrowserCore <-> SafariShell engine bridge.

#import "SafariumEngineBridge.h"
#import "SXApp.h"
#import "SXBrowserClient.h"
#import "SXExtensionManager.h"
#import "SXInternal.h"
#import "SXPrivacyEngine.h"
#import "SXTopEdgeColorSampler.h"
#import "SXDevToolsTheme.h"

#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_parser.h"
#include "include/cef_application_mac.h"
#include "include/cef_browser.h"
#include "include/cef_cookie.h"
#include "include/cef_request_context_handler.h"
#include "include/cef_string_visitor.h"
#include "include/cef_task.h"
#include "include/cef_version.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_library_loader.h"

#import <CommonCrypto/CommonDigest.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#import <Security/Security.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <IOSurface/IOSurface.h>

#include <atomic>
#include <cmath>
#include <dlfcn.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

NSNotificationName const SXEngineRuntimeRequestNewTabNotification =
    @"SXEngineRuntimeRequestNewTabNotification";
NSNotificationName const SXEngineRuntimeRequestNewWindowNotification =
    @"SXEngineRuntimeRequestNewWindowNotification";
NSNotificationName const SXEngineRuntimeDidRecordPrivacyEventNotification =
    @"SXEngineRuntimeDidRecordPrivacyEventNotification";

#pragma mark - AppKit CrAppProtocol Runtime Hook

static BOOL gHandlingSendEvent = NO;
static IMP gOriginalSendEventIMP = NULL;

static BOOL SXIsHandlingSendEvent(id self, SEL _cmd) {
  return gHandlingSendEvent;
}

static void SXSetHandlingSendEvent(id self, SEL _cmd, BOOL handling) {
  gHandlingSendEvent = handling;
}

static void SXSwizzledSendEvent(id self, SEL _cmd, NSEvent *event) {
  BOOL previous = gHandlingSendEvent;
  gHandlingSendEvent = YES;
  ((void (*)(id, SEL, NSEvent *))gOriginalSendEventIMP)(self, _cmd, event);
  gHandlingSendEvent = previous;
}


/// Removes persistent site storage (Local/Session Storage, IndexedDB, File System, WebSQL, service workers) when a
/// previous "Clear Website Data" left a marker. Must run before CefInitialize, while no Chromium process owns the files.
static void SXApplyPendingSiteStorageClear(NSString *profileDir) {
  if (profileDir.length == 0) return;
  NSFileManager *fm = [NSFileManager defaultManager];
  NSString *marker = [profileDir stringByAppendingPathComponent:@"ClearSiteStorageOnLaunch"];
  if (![fm fileExistsAtPath:marker]) return;
  NSArray<NSString *> *subPaths = @[ @"Local Storage", @"IndexedDB", @"Session Storage", @"File System", @"databases",
                                     @"Service Worker", @"Storage", @"shared_proto_db", @"Shared Dictionary" ];
  for (NSString *base in @[ @"Default", @"" ]) {
    for (NSString *rel in subPaths) {
      NSString *full = [[profileDir stringByAppendingPathComponent:base] stringByAppendingPathComponent:rel];
      if ([fm fileExistsAtPath:full]) [fm removeItemAtPath:full error:nil];
    }
  }
  [fm removeItemAtPath:marker error:nil];
}

#pragma mark - SXEngineConfiguration

@implementation SXEngineConfiguration

+ (instancetype)defaultConfiguration {
  SXEngineConfiguration *config = [[SXEngineConfiguration alloc] init];
  const char *envProfileDir = getenv("SAFARIUM_USER_DATA_DIR");
  if (envProfileDir && envProfileDir[0] != '\0') {
    config.userDataDir = [NSString stringWithUTF8String:envProfileDir];
    return config;
  }
  NSString *appSupport =
      [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory,
                                           NSUserDomainMask, YES) firstObject];
  if (!appSupport) {
    appSupport = [NSHomeDirectory()
        stringByAppendingPathComponent:@"Library/Application Support"];
  }
  config.userDataDir =
      [appSupport stringByAppendingPathComponent:@"Safarium/Profile"];
  config.defaultNewTabURL = [NSURL URLWithString:@"about:blank"];
  return config;
}

@end

#pragma mark - SXDownloadItem

@implementation SXDownloadItem

- (instancetype)initWithDownloadID:(uint32_t)downloadID
                 suggestedFileName:(NSString *)suggestedFileName
                          fullPath:(nullable NSString *)fullPath
                               url:(nullable NSURL *)url
                        totalBytes:(int64_t)totalBytes
                     receivedBytes:(int64_t)receivedBytes
                   percentComplete:(int32_t)percentComplete
                        inProgress:(BOOL)inProgress
                          complete:(BOOL)complete
                          canceled:(BOOL)canceled
                            paused:(BOOL)paused {
  self = [super init];
  if (self) {
    _downloadID = downloadID;
    _suggestedFileName = [suggestedFileName copy] ?: @"";
    _fullPath = [fullPath copy];
    _url = url;
    _totalBytes = totalBytes;
    _receivedBytes = receivedBytes;
    _percentComplete = percentComplete;
    _inProgress = inProgress;
    _complete = complete;
    _canceled = canceled;
    _paused = paused;
  }
  return self;
}

@end

#pragma mark - SXPrivacyEvent & SXWebsiteDataRecord

@implementation SXPrivacyEvent

- (instancetype)initWithEventType:(NSString *)eventType
                         pageHost:(NSString *)pageHost
                      trackerHost:(NSString *)trackerHost
                     entityDomain:(NSString *)entityDomain
                        ownerName:(NSString *)ownerName
                         category:(NSString *)category
                           detail:(NSString *)detail
                            count:(NSInteger)count
                        isPrivate:(BOOL)isPrivate
                        timestamp:(NSTimeInterval)timestamp {
  self = [super init];
  if (self) {
    _eventType = [eventType copy] ?: @"";
    _pageHost = [pageHost copy] ?: @"";
    _trackerHost = [trackerHost copy] ?: @"";
    _entityDomain = [entityDomain copy] ?: @"";
    _ownerName = [ownerName copy] ?: @"";
    _category = [category copy] ?: @"other";
    _detail = [detail copy] ?: @"";
    _count = count;
    _isPrivate = isPrivate;
    _timestamp = timestamp;
  }
  return self;
}

@end

@implementation SXWebsiteDataRecord

- (instancetype)initWithDomain:(NSString *)domain
                   cookieCount:(NSInteger)cookieCount
                    hasCookies:(BOOL)hasCookies
                      hasCache:(BOOL)hasCache {
  self = [super init];
  if (self) {
    _domain = [domain copy] ?: @"";
    _cookieCount = cookieCount;
    _hasCookies = hasCookies;
    _hasCache = hasCache;
  }
  return self;
}

@end

@interface SXNavigationHistoryEntry ()
- (instancetype)initWithIndex:(NSInteger)index
                      current:(BOOL)current
                        title:(NSString *)title
                          url:(nullable NSURL *)url
                   displayURL:(NSString *)displayURL;
@end

@implementation SXNavigationHistoryEntry

- (instancetype)initWithIndex:(NSInteger)index
                      current:(BOOL)current
                        title:(NSString *)title
                          url:(nullable NSURL *)url
                   displayURL:(NSString *)displayURL {
  self = [super init];
  if (self) {
    _index = index;
    _current = current;
    _title = [title copy] ?: @"";
    _url = url;
    _displayURL = [displayURL copy] ?: @"";
  }
  return self;
}

@end

namespace {

class SXHistorySnapshotVisitor : public CefNavigationEntryVisitor {
 public:
  SXHistorySnapshotVisitor() : entries_([NSMutableArray array]) {}

  bool Visit(CefRefPtr<CefNavigationEntry> entry,
             bool current,
             int index,
             int total) override {
    (void)total;
    if (!entry || !entry->IsValid()) {
      return true;
    }
    std::string rawURL = entry->GetURL().ToString();
    std::string dispURL = entry->GetDisplayURL().ToString();
    std::string rawTitle = entry->GetTitle().ToString();
    NSString *urlString = rawURL.empty() ? nil : [NSString stringWithUTF8String:rawURL.c_str()];
    NSURL *url = urlString.length > 0 ? [NSURL URLWithString:urlString] : nil;
    NSString *displayURL = dispURL.empty()
        ? (urlString ?: @"")
        : ([NSString stringWithUTF8String:dispURL.c_str()] ?: (urlString ?: @""));
    NSString *title = rawTitle.empty()
        ? @""
        : ([NSString stringWithUTF8String:rawTitle.c_str()] ?: @"");
    SXNavigationHistoryEntry *item = [[SXNavigationHistoryEntry alloc] initWithIndex:index
                                                                             current:current ? YES : NO
                                                                               title:title
                                                                                 url:url
                                                                          displayURL:displayURL];
    [entries_ addObject:item];
    return true;
  }

  NSArray<SXNavigationHistoryEntry *> *entries() const {
    return [entries_ copy];
  }

 private:
  NSMutableArray<SXNavigationHistoryEntry *> *entries_;
  IMPLEMENT_REFCOUNTING(SXHistorySnapshotVisitor);
};

}  // namespace

#pragma mark - SXBrowserHostView

static NSView * _Nullable SXFindFocusableWebView(NSView *root, NSView * _Nullable excludeSubtree = nil) {
  if (!root) {
    return nil;
  }
  // Walk depth-first looking for the visible RenderWidgetHostViewCocoa of the active page, skipping hidden outgoing
  // views and any docked DevTools container so keyboard focus never lands on an offscreen RWHV or Web Inspector.
  for (NSView *sub in root.subviews) {
    if (sub == excludeSubtree || sub.isHidden || sub.alphaValue < 0.01) {
      continue;
    }
    NSString *clsName = NSStringFromClass([sub class]);
    if ([clsName containsString:@"RenderWidgetHostView"]) {
      return sub;
    }
    NSView *nested = SXFindFocusableWebView(sub, excludeSubtree);
    if (nested) {
      return nested;
    }
  }
  for (NSView *sub in root.subviews) {
    if (sub != excludeSubtree && !sub.isHidden && sub.alphaValue >= 0.01) {
      return sub;
    }
  }
  return nil;
}

static void SXSyncSubviewHierarchy(NSView *view, NSRect bounds, BOOL hidden) {
  for (NSView *sub in view.subviews) {
    BOOL wasHidden = sub.isHidden;
    if (sub.hidden != hidden) {
      sub.hidden = hidden;
    }
    CGFloat targetAlpha = hidden ? 0.0 : 1.0;
    if (sub.alphaValue != targetAlpha) {
      sub.alphaValue = targetAlpha;
    }
    if (sub.layer && sub.layer.hidden != hidden) {
      sub.layer.hidden = hidden;
    }
    if (!NSEqualRects(sub.frame, bounds)) {
      sub.frame = bounds;
    }
    sub.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    if (!hidden && wasHidden) {
      sub.needsLayout = YES;
    }
  }
}

@class SXBrowserHostView;

@interface SXDevToolsBarButton : NSButton
@property (nonatomic, assign) BOOL activeSelection;
@property (nonatomic, assign) BOOL isHovered;
@end

@implementation SXDevToolsBarButton {
  NSTrackingArea *_trackArea;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event {
  (void)event;
  return YES;
}

- (void)updateTrackingAreas {
  [super updateTrackingAreas];
  if (_trackArea) {
    [self removeTrackingArea:_trackArea];
  }
  _trackArea = [[NSTrackingArea alloc]
      initWithRect:self.bounds
           options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect)
             owner:self
          userInfo:nil];
  [self addTrackingArea:_trackArea];
}

- (void)mouseEntered:(NSEvent *)event {
  (void)event;
  self.isHovered = YES;
  [self setNeedsDisplay:YES];
}

- (void)mouseExited:(NSEvent *)event {
  (void)event;
  self.isHovered = NO;
  [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)dirtyRect {
  NSRect b = self.bounds;
  BOOL isDark = [[self.effectiveAppearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameDarkAqua, NSAppearanceNameAqua]]
                 isEqualToString:NSAppearanceNameDarkAqua];
  if (self.activeSelection) {
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(b, 1.0, 1.0) xRadius:5.0 yRadius:5.0];
    [[NSColor.controlAccentColor colorWithAlphaComponent:(isDark ? 0.24 : 0.16)] setFill];
    [bg fill];
  } else if (self.isHovered) {
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(b, 1.0, 1.0) xRadius:5.0 yRadius:5.0];
    [(isDark ? [NSColor colorWithWhite:1.0 alpha:0.12] : [NSColor colorWithWhite:0.0 alpha:0.08]) setFill];
    [bg fill];
  }
  [super drawRect:dirtyRect];
}

@end

@interface SXDevToolsControlBarView : NSView
@property (nonatomic, weak, nullable) SXBrowserTab *ownerTab;
@property (nonatomic, assign) SXDevToolsDockMode dockMode;
@property (nonatomic, assign) BOOL showCloseButton;
@property (nonatomic, copy, nullable) NSString *inspectorTitle;
- (void)updateActiveMode:(SXDevToolsDockMode)mode;
@end

@implementation SXDevToolsControlBarView {
  SXDevToolsBarButton *_closeBtn;
  SXDevToolsBarButton *_leftBtn;
  SXDevToolsBarButton *_bottomBtn;
  SXDevToolsBarButton *_rightBtn;
  SXDevToolsBarButton *_separateBtn;
  NSTextField *_titleLabel;
}

- (instancetype)initWithFrame:(NSRect)frameRect showCloseButton:(BOOL)showClose {
  self = [super initWithFrame:frameRect];
  if (self) {
    _showCloseButton = showClose;
    self.wantsLayer = YES;

    auto makeBtn = ^SXDevToolsBarButton *(NSString *symbol, NSString *tooltip, SEL action) {
      SXDevToolsBarButton *btn = [[SXDevToolsBarButton alloc] initWithFrame:NSMakeRect(0, 0, 24, 22)];
      btn.bordered = NO;
      btn.buttonType = NSButtonTypeMomentaryChange;
      btn.imagePosition = NSImageOnly;
      btn.toolTip = tooltip;
      btn.target = self;
      btn.action = action;
      if (@available(macOS 11.0, *)) {
        NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:12.0 weight:NSFontWeightMedium];
        btn.image = [[NSImage imageWithSystemSymbolName:symbol accessibilityDescription:tooltip] imageWithSymbolConfiguration:cfg];
      }
      btn.contentTintColor = [NSColor secondaryLabelColor];
      [self addSubview:btn];
      return btn;
    };

    if (showClose) {
      _closeBtn = makeBtn(@"xmark", @"Close Web Inspector", @selector(closeClicked:));
    }
    _leftBtn = makeBtn(@"rectangle.lefthalf.inset.filled", @"Dock to Left of Window", @selector(dockLeftClicked:));
    _bottomBtn = makeBtn(@"rectangle.bottomhalf.inset.filled", @"Dock to Bottom of Window", @selector(dockBottomClicked:));
    _rightBtn = makeBtn(@"rectangle.righthalf.inset.filled", @"Dock to Right of Window", @selector(dockRightClicked:));
    _separateBtn = makeBtn(@"macwindow.on.rectangle", @"Detach into Separate Window", @selector(detachWindowClicked:));

    if (showClose) {
      _titleLabel = [NSTextField labelWithString:@"Web Inspector"];
      _titleLabel.font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium];
      _titleLabel.textColor = [NSColor secondaryLabelColor];
      _titleLabel.alignment = NSTextAlignmentCenter;
      _titleLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
      [self addSubview:_titleLabel];
    }
  }
  return self;
}

- (BOOL)isFlipped { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)setInspectorTitle:(NSString *)inspectorTitle {
  _inspectorTitle = [inspectorTitle copy];
  if (_titleLabel) {
    _titleLabel.stringValue = inspectorTitle.length > 0 ? inspectorTitle : @"Web Inspector";
  }
}

- (void)updateActiveMode:(SXDevToolsDockMode)mode {
  _dockMode = mode;
  auto styleBtn = ^(SXDevToolsBarButton *b, BOOL active) {
    if (!b) return;
    b.activeSelection = active;
    b.contentTintColor = active ? [NSColor controlAccentColor] : [NSColor secondaryLabelColor];
    [b setNeedsDisplay:YES];
  };
  styleBtn(_leftBtn, mode == SXDevToolsDockLeft);
  styleBtn(_bottomBtn, mode == SXDevToolsDockBottom);
  styleBtn(_rightBtn, mode == SXDevToolsDockRight);
  styleBtn(_separateBtn, mode == SXDevToolsDockSeparate);
}

- (void)layout {
  [super layout];
  NSRect b = self.bounds;
  CGFloat btnW = 24.0;
  CGFloat btnH = 22.0;
  CGFloat y = floor((b.size.height - btnH) * 0.5);
  CGFloat x = 8.0;

  if (_closeBtn) {
    _closeBtn.frame = NSMakeRect(x, y, btnW, btnH);
    x += btnW + 8.0;
  }
  _leftBtn.frame = NSMakeRect(x, y, btnW, btnH);
  x += btnW + 3.0;
  _bottomBtn.frame = NSMakeRect(x, y, btnW, btnH);
  x += btnW + 3.0;
  _rightBtn.frame = NSMakeRect(x, y, btnW, btnH);
  x += btnW + 3.0;
  _separateBtn.frame = NSMakeRect(x, y, btnW, btnH);
  x += btnW + 8.0;

  if (_titleLabel) {
    CGFloat titleW = fmax(0.0, b.size.width - x * 2.0);
    _titleLabel.hidden = (titleW < 70.0);
    _titleLabel.frame = NSMakeRect(x, floor((b.size.height - 15.0) * 0.5), titleW, 15.0);
  }
}

- (void)drawRect:(NSRect)dirtyRect {
  (void)dirtyRect;
  if (!_showCloseButton) return; // Transparent inside native titlebar accessory
  NSRect b = self.bounds;
  BOOL isDark = [[self.effectiveAppearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameDarkAqua, NSAppearanceNameAqua]]
                 isEqualToString:NSAppearanceNameDarkAqua];
  // Same grey as the themed DevTools tab bar right below (SXDevToolsTheme.h), so the two read as one toolbar.
  [(isDark ? [NSColor colorWithSRGBRed:0x2b / 255.0 green:0x2b / 255.0 blue:0x2b / 255.0 alpha:1.0]
           : [NSColor colorWithSRGBRed:0xf2 / 255.0 green:0xf2 / 255.0 blue:0xf2 / 255.0 alpha:1.0]) setFill];
  NSRectFill(b);
}

- (void)closeClicked:(id)sender { (void)sender; [self.ownerTab closeDevTools]; }
- (void)dockLeftClicked:(id)sender { (void)sender; [self.ownerTab setDevToolsDockMode:SXDevToolsDockLeft]; }
- (void)dockBottomClicked:(id)sender { (void)sender; [self.ownerTab setDevToolsDockMode:SXDevToolsDockBottom]; }
- (void)dockRightClicked:(id)sender { (void)sender; [self.ownerTab setDevToolsDockMode:SXDevToolsDockRight]; }
- (void)detachWindowClicked:(id)sender { (void)sender; [self.ownerTab setDevToolsDockMode:SXDevToolsDockSeparate]; }

@end

// Docked inspector divider: 1pt line, plus a resizer strip that overlaps the page (Safari's #docked-resizer is 3px).
static const CGFloat kSXDevToolsDividerThickness = 1.0;
static const CGFloat kSXDevToolsResizerOverlap = 3.0;

@interface SXDevToolsSplitterView : NSView
@property (nonatomic, weak, nullable) SXBrowserHostView *hostView;
- (void)debugDragStep;
@end

@interface SXBrowserHostView : NSView
@property (nonatomic, weak, nullable) SXBrowserTab *ownerTab;
@property (nonatomic, strong, nullable) NSView *devToolsContainer;
@property (nonatomic, strong, nullable) SXDevToolsControlBarView *devToolsControlBar;
@property (nonatomic, strong, nullable) SXDevToolsSplitterView *devToolsSplitter;
@property (nonatomic, assign) CGFloat devToolsHeight;
@property (nonatomic, assign) CGFloat devToolsWidth;
@property (nonatomic, assign) SXDevToolsDockMode devToolsDockMode;
@property (nonatomic, assign) BOOL devToolsDocked;
/// When the view last left or joined a window (fullscreen video moves it into its own window and back).
@property (nonatomic, assign) CFTimeInterval lastWindowMoveAt;
- (void)syncLayoutAndVisibility;
- (NSRect)webContentRectForBounds:(NSRect)bounds;
- (void)debugApplyDevToolsDragDelta:(CGFloat)delta;
@end

@implementation SXDevToolsSplitterView {
  BOOL _dragging;
  NSPoint _dragStartScreen;
  CGFloat _dragStartW;
  CGFloat _dragStartH;
  SXDevToolsDockMode _dragMode;
}

- (BOOL)isFlipped { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (BOOL)isVerticalSplitter {
  SXBrowserHostView *host = self.hostView;
  return host && (host.devToolsDockMode == SXDevToolsDockLeft || host.devToolsDockMode == SXDevToolsDockRight);
}

- (void)resetCursorRects {
  NSCursor *cur = self.isVerticalSplitter ? [NSCursor resizeLeftRightCursor] : [NSCursor resizeUpDownCursor];
  [self addCursorRect:self.bounds cursor:cur];
}

- (void)drawRect:(NSRect)dirtyRect {
  (void)dirtyRect;
  // Safari's docked inspector meets the page at a 1pt border (its tab bar's top border when docked to the bottom,
  // the body border when docked to a side); the resizer is an invisible strip on the page side of it.
  NSRect b = self.bounds;
  BOOL isDark = [[self.effectiveAppearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameDarkAqua, NSAppearanceNameAqua]]
                 isEqualToString:NSAppearanceNameDarkAqua];
  SXBrowserHostView *host = self.hostView;
  SXDevToolsDockMode mode = host ? host.devToolsDockMode : SXDevToolsDockBottom;
  CGFloat line = kSXDevToolsDividerThickness;
  if (mode == SXDevToolsDockBottom) {
    [[NSColor colorWithWhite:(isDark ? 0.36 : 0.85) alpha:1.0] setFill];  // --tab-item-medium-border-color
    NSRectFill(NSMakeRect(0, 0, b.size.width, line));
  } else {
    [[NSColor colorWithWhite:(isDark ? 0.33 : 0.70) alpha:1.0] setFill];  // --border-color
    CGFloat x = (mode == SXDevToolsDockLeft) ? 0.0 : b.size.width - line;
    NSRectFill(NSMakeRect(x, 0, line, b.size.height));
  }
}

- (void)mouseDown:(NSEvent *)event {
  SXBrowserHostView *host = self.hostView;
  if (!host || !host.window) return;
  _dragging = YES;
  _dragStartScreen = [NSEvent mouseLocation];
  _dragStartW = host.devToolsWidth;
  _dragStartH = host.devToolsHeight;
  _dragMode = host.devToolsDockMode;
  (void)event;
}

- (void)mouseDragged:(NSEvent *)event {
  (void)event;
  if (!_dragging) return;
  SXBrowserHostView *host = self.hostView;
  if (!host || !host.window) return;
  NSPoint curScreen = [NSEvent mouseLocation];
  if (_dragMode == SXDevToolsDockLeft) {
    CGFloat dx = curScreen.x - _dragStartScreen.x;
    CGFloat maxW = fmax(280.0, host.bounds.size.width - 240.0);
    host.devToolsWidth = round(fmax(280.0, fmin(maxW, _dragStartW + dx)));
  } else if (_dragMode == SXDevToolsDockRight) {
    CGFloat dx = curScreen.x - _dragStartScreen.x;
    CGFloat maxW = fmax(280.0, host.bounds.size.width - 240.0);
    host.devToolsWidth = round(fmax(280.0, fmin(maxW, _dragStartW - dx)));
  } else {
    CGFloat dy = curScreen.y - _dragStartScreen.y;
    CGFloat maxH = fmax(180.0, host.bounds.size.height - 140.0);
    // Whole points only: every fractional resize of the page view left the rendered page a fraction of a point
    // higher (Chromium keeps the remainder), so a long drag visibly walked the page up under the toolbar.
    host.devToolsHeight = round(fmax(180.0, fmin(maxH, _dragStartH + dy)));
  }
  [self applyDragLayout];
}

- (void)debugDragStep {
  [self applyDragLayout];
}

- (void)applyDragLayout {
  SXBrowserHostView *host = self.hostView;
  if (!host) return;
  [host syncLayoutAndVisibility];
  [host.ownerTab handleHostViewFrameChanged];
}

- (void)mouseUp:(NSEvent *)event {
  (void)event;
  if (!_dragging) return;
  _dragging = NO;
  SXBrowserHostView *host = self.hostView;
  if (host) {
    [host syncLayoutAndVisibility];
    [host.ownerTab handleHostViewFrameChanged];
  }
}

@end

@interface NSObject (SXSafariumNativeTopContentInset)
- (void)setSafariumTopContentInset:(CGFloat)inset;
- (CGFloat)safariumTopContentInset;
@end

static BOOL SXSupportsNativeTopContentInset(void) {
  Class wcvCls = NSClassFromString(@"WebContentsViewCocoa");
  if (wcvCls && [wcvCls instancesRespondToSelector:@selector(setSafariumTopContentInset:)]) {
    return YES;
  }
  Class rwhvCls = NSClassFromString(@"RenderWidgetHostViewCocoa");
  if (rwhvCls && [rwhvCls instancesRespondToSelector:@selector(setSafariumTopContentInset:)]) {
    return YES;
  }
  return NO;
}

// Chromium's own Look Up (force click / three-finger tap) calls -showDefinitionForAttributedString:atPoint: on the
// RWHV with a baseline in widget coordinates that ignore Safarium's native top inset, so the overlay lands one
// toolbar height above the word. Shift those calls down by the inset; Safarium's own context-menu Look Up
// already includes the inset and sets gSXOwnLookUpCall around its call.
static BOOL gSXOwnLookUpCall = NO;
static IMP gSXOriginalShowDefinitionIMP = NULL;

static CGFloat SXNativeTopInsetForView(NSView *view) {
  for (NSView *v = view; v; v = v.superview) {
    if ([v respondsToSelector:@selector(safariumTopContentInset)]) {
      CGFloat inset = [(id)v safariumTopContentInset];
      if (inset > 0.0) return inset;
    }
  }
  return 0.0;
}

static BOOL SXPresentChromiumLookUp(NSView *view, NSAttributedString *string, NSPoint baseline);

static void SXRWHVShowDefinition(NSView *self, SEL _cmd, NSAttributedString *string, NSPoint point) {
  if (!gSXOwnLookUpCall) {
    CGFloat inset = SXNativeTopInsetForView(self);
    point.y += self.isFlipped ? inset : -inset;
    // Chromium found a word where Safarium's hit test didn't (between words, beside a link): show it Safarium's
    // way too, rather than Lookup's redrawn indicator and full-size pop-in.
    if (SXPresentChromiumLookUp(self, string, point)) return;
  }
  ((void (*)(id, SEL, NSAttributedString *, NSPoint))gSXOriginalShowDefinitionIMP)(self, _cmd, string, point);
}

// Set when a force click hands the recognizer a pressure-tracking controller (Look Up or link preview); Chromium's own
// deep-press Look Up for that same press is then skipped so only one popover appears. Cleared at the next press.
static BOOL gSXForceLookUpOwnsPress = NO;
static CFTimeInterval gSXForceLookUpOwnsPressAt = 0;
static IMP gSXOriginalQuickLookIMP = NULL;
static BOOL SXRouteQuickLookToSafarium(NSView *view, NSEvent *event, void (^fallback)(void));

// Chromium's deep-press / three-finger-tap Look Up: Lookup's own indicator redraws the word in a guessed font and the
// panel pops in at full size. A force press our recognizer didn't take (hit test late or missed, recognizer not
// prepared) landed here and showed exactly that. Run the press through Safarium's Look Up instead (same word hit
// test, own highlight, indicator off); Chromium's only when no word or link is found there.
static void SXRWHVQuickLook(NSView *self, SEL _cmd, NSEvent *event) {
  if (gSXForceLookUpOwnsPress) {
    gSXForceLookUpOwnsPress = NO;
    // Stale ownership (a press that never reached the deep click) must not swallow a later three-finger tap.
    if (CACurrentMediaTime() - gSXForceLookUpOwnsPressAt < 3.0) return;
  }
  __weak NSView *weakView = self;
  BOOL routed = SXRouteQuickLookToSafarium(self, event, ^{
    NSView *view = weakView;
    if (view) ((void (*)(id, SEL, NSEvent *))gSXOriginalQuickLookIMP)(view, _cmd, event);
  });
  if (!routed) ((void (*)(id, SEL, NSEvent *))gSXOriginalQuickLookIMP)(self, _cmd, event);
}

static void SXInstallLookUpInsetFixIfNeeded(void) {
  if (gSXOriginalShowDefinitionIMP) return;
  Class cls = NSClassFromString(@"RenderWidgetHostViewCocoa");
  SEL sel = @selector(showDefinitionForAttributedString:atPoint:);
  Method m = cls ? class_getInstanceMethod(cls, sel) : NULL;
  if (!m) return;
  gSXOriginalShowDefinitionIMP = method_getImplementation(m);
  class_replaceMethod(cls, sel, (IMP)SXRWHVShowDefinition, method_getTypeEncoding(m));
  Method q = class_getInstanceMethod(cls, @selector(quickLookWithEvent:));
  if (q) {
    gSXOriginalQuickLookIMP = method_getImplementation(q);
    class_replaceMethod(cls, @selector(quickLookWithEvent:), (IMP)SXRWHVQuickLook, method_getTypeEncoding(q));
  }
}

// AppKit SPI (as declared by WebKit's AppKitSPI.h): the force-click recognizer whose animation controller tracks
// pressure. Instances come from NSClassFromString, so nothing links against the private class symbol.
@protocol NSImmediateActionAnimationController;
@class NSImmediateActionGestureRecognizer;
@protocol NSImmediateActionGestureRecognizerDelegate <NSGestureRecognizerDelegate>
@optional
- (void)immediateActionRecognizerWillPrepare:(NSImmediateActionGestureRecognizer *)immediateActionRecognizer;
- (void)immediateActionRecognizerWillBeginAnimation:(NSImmediateActionGestureRecognizer *)immediateActionRecognizer;
- (void)immediateActionRecognizerDidUpdateAnimation:(NSImmediateActionGestureRecognizer *)immediateActionRecognizer;
- (void)immediateActionRecognizerDidCompleteAnimation:(NSImmediateActionGestureRecognizer *)immediateActionRecognizer;
- (void)immediateActionRecognizerDidCancelAnimation:(NSImmediateActionGestureRecognizer *)immediateActionRecognizer;
@end
@interface NSImmediateActionGestureRecognizer : NSGestureRecognizer
@property(nullable, weak) id<NSImmediateActionGestureRecognizerDelegate> delegate;
@property(nullable, strong) NSViewController *animationController;
@property(readonly) CGFloat animationProgress;
@end

// Safari's force-click word highlight (WebKit's text indicator, measured from a Safari recording): a pale yellow
// rounded box behind the word whose tint follows the press (up to ~29% yellow), steps to ~40% when the popover
// commits, and fades out when it closes. Multiply-blended over Chromium's layer so the page's own glyphs stay crisp
// on top, with a faint rim shadow outside the box. Never takes events.
@interface SXLookUpHighlightView : NSView
- (void)setPressProgress:(CGFloat)progress;  // 0...1 while the press builds
- (void)commit;                              // the popover opened
- (void)fadeOutAndRemove;
@end

@implementation SXLookUpHighlightView {
  CALayer *_fill;
  CALayer *_rim;
  BOOL _committed;
  BOOL _removing;
}

// Multiply-yellow opacity at full press / after commit. Matched to a system force-click recording after decoding its
// PQ (HDR) values to linear: page blue under the highlight ~0.56 of white at the end of the press, ~0.37 committed.
// sRGB yellow lands with ~0.15 blue in the window's compositing space, so opacity = (1 - ratio) / 0.85.
static const CGFloat kSXLookUpPressTint = 0.52;
static const CGFloat kSXLookUpCommitTint = 0.75;
static const CGFloat kSXLookUpRimOpacity = 0.30;

- (instancetype)initWithWordRect:(NSRect)word {
  // Box: the word's line rect plus Safari's margins (3 pt each side, 1.5 pt above and below).
  NSRect box = NSInsetRect(word, -3.0, -1.5);
  NSRect frame = NSInsetRect(box, -4.0, -4.0);  // room for the rim shadow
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
  // Only the part of the shadow outside the box shows (inside it would grey the yellow).
  CAShapeLayer *outside = [CAShapeLayer layer];
  CGMutablePathRef cut = CGPathCreateMutable();
  CGPathAddRect(cut, NULL, NSRectToCGRect(self.bounds));
  CGPathAddPath(cut, NULL, boxPath);
  outside.path = cut;
  outside.fillRule = kCAFillRuleEvenOdd;
  _rim.mask = outside;
  CGPathRelease(cut);
  CGPathRelease(boxPath);

  _fill = [CALayer layer];
  _fill.frame = NSRectToCGRect(local);
  _fill.cornerRadius = radius;
  _fill.backgroundColor = [NSColor colorWithSRGBRed:1.0 green:1.0 blue:0.0 alpha:1.0].CGColor;
  _fill.compositingFilter = @"multiplyBlendMode";
  _fill.opacity = 0.0;

  [self.layer addSublayer:_rim];
  [self.layer addSublayer:_fill];
  return self;
}

- (NSView *)hitTest:(NSPoint)point { return nil; }
- (BOOL)isFlipped { return NO; }

- (void)sx_applyTint:(CGFloat)tint duration:(CFTimeInterval)duration {
  [CATransaction begin];
  if (duration <= 0) {
    [CATransaction setDisableActions:YES];
  } else {
    [CATransaction setAnimationDuration:duration];
    [CATransaction setAnimationTimingFunction:[CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseOut]];
  }
  _fill.opacity = (float)tint;
  _rim.shadowOpacity = (float)(kSXLookUpRimOpacity * tint / kSXLookUpCommitTint);
  [CATransaction commit];
}

- (void)setPressProgress:(CGFloat)progress {
  if (_committed || _removing) return;
  [self sx_applyTint:kSXLookUpPressTint * MAX(0.0, MIN(1.0, progress)) duration:0];
}

- (void)commit {
  if (_committed || _removing) return;
  _committed = YES;
  [self sx_applyTint:kSXLookUpCommitTint duration:0.12];
}

- (void)fadeOutAndRemove {
  if (_removing) return;
  _removing = YES;
  [CATransaction begin];
  __weak SXLookUpHighlightView *weakSelf = self;
  [CATransaction setCompletionBlock:^{ [weakSelf removeFromSuperview]; }];
  [self sx_applyTint:0 duration:0.3];
  [CATransaction commit];
}
@end

// The highlight of the press whose Look Up popover is up (at most one app-wide); it fades when Lookup closes it.
static __weak SXLookUpHighlightView *gSXActiveLookUpHighlight;

static NSDictionary *SXLookUpOptionsWithoutTermIndicator(void) {
  static NSDictionary *options;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    void *handle = dlopen("/System/Library/PrivateFrameworks/Lookup.framework/Lookup", RTLD_LAZY);
    NSString *__strong *key = handle ? (NSString *__strong *)dlsym(handle, "LUTermOptionDisableSearchTermIndicator") : NULL;
    options = key && *key ? @{ *key: @YES } : @{};
    void *close = handle ? dlsym(handle, "LUNotificationPopoverWillClose") : NULL;
    NSString *closeName = close ? *(NSString *__strong *)close : nil;
    if (closeName.length) {
      [NSNotificationCenter.defaultCenter addObserverForName:closeName object:nil queue:NSOperationQueue.mainQueue
                                                  usingBlock:^(NSNotification *) {
        [gSXActiveLookUpHighlight fadeOutAndRemove];
      }];
    }
  });
  return options;
}

static Class SXLookUpDefinitionModuleClass(void) {
  static Class cls = Nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    dlopen("/System/Library/PrivateFrameworks/Lookup.framework/Lookup", RTLD_LAZY);
    cls = NSClassFromString(@"LULookupDefinitionModule");
  });
  return cls;
}

// Links go through Reveal (the framework AppKit's own Look Up uses for URLs): an RVItem made from the URL gets the
// system web preview; Lookup given the link's text runs a dictionary search instead. The highlight delegate places the
// popover at the link and draws nothing over it (Reveal's default highlight paints the URL text).
static Class SXRevealClass(NSString *name) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{ dlopen("/System/Library/PrivateFrameworks/Reveal.framework/Reveal", RTLD_LAZY); });
  return NSClassFromString(name);
}

@interface SXRevealLinkHighlight : NSObject
@property(nonatomic) NSRect linkRect;  // in the presenting view's coordinates
@property(nonatomic, strong) id presenter;
@property(nonatomic, strong) id presentingContext;
@property(nonatomic, copy) void (^onStop)(void);  // the preview closed
@end

@implementation SXRevealLinkHighlight
+ (void)initialize {
  if (self != SXRevealLinkHighlight.class) return;
  SXRevealClass(@"RVPresenter");
  Protocol *proto = objc_getProtocol("RVPresenterHighlightDelegate");
  if (proto) class_addProtocol(self, proto);
}
- (NSArray<NSValue *> *)revealContext:(id)context rectsForItem:(id)item {
  return @[ [NSValue valueWithRect:self.linkRect] ];
}
- (BOOL)revealContext:(id)context shouldUseDefaultHighlightForItem:(id)item { return NO; }
- (void)revealContext:(id)context drawRectsForItem:(id)item {}
- (void)revealContext:(id)context startHighlightingItem:(id)item {}
- (void)revealContext:(id)context highlightItem:(id)item withProgress:(CGFloat)progress {}
- (void)revealContext:(id)context completeHighlightingItem:(id)item {}
- (void)revealContext:(id)context stopHighlightingItem:(id)item {
  if (self.onStop) self.onStop();
}
@end

static id _Nullable SXMakeRevealDocumentContext(NSURL * _Nullable documentURL) {
  if (!documentURL) return nil;
  Class docClass = SXRevealClass(@"RVDocumentContext");
  if (!docClass) return nil;
  id doc = [[docClass alloc] init];
  SEL setURL = NSSelectorFromString(@"setDocumentURL:");
  if (doc && [doc respondsToSelector:setURL]) {
    ((void (*)(id, SEL, NSURL *))objc_msgSend)(doc, setURL, documentURL);
  }
  return doc;
}

static NSPoint SXClampPointToRect(NSPoint pt, NSRect rect) {
  if (NSIsEmptyRect(rect)) return pt;
  return NSMakePoint(fmax(NSMinX(rect), fmin(NSMaxX(rect), pt.x)),
                     fmax(NSMinY(rect), fmin(NSMaxY(rect), pt.y)));
}

// Builds the Reveal presenter, item, context and optional documentContext for a link at `rect` (view coordinates).
static SXRevealLinkHighlight * _Nullable SXMakeRevealLink(NSURL *url,
                                                          NSRect rect,
                                                          NSPoint pointer,
                                                          NSURL * _Nullable documentURL,
                                                          NSView *view,
                                                          id _Nullable *outItem,
                                                          id _Nullable *outDocumentContext) {
  Class presenterClass = SXRevealClass(@"RVPresenter"), itemClass = SXRevealClass(@"RVItem"),
        contextClass = SXRevealClass(@"RVPresentingContext");
  SEL initItem = NSSelectorFromString(@"initWithURL:rangeInContext:");
  SEL initContext = NSSelectorFromString(@"initWithPointerLocationInView:inView:highlightDelegate:");
  if (!presenterClass || ![itemClass instancesRespondToSelector:initItem] ||
      ![contextClass instancesRespondToSelector:initContext]) {
    return nil;
  }
  SXRevealLinkHighlight *highlight = [[SXRevealLinkHighlight alloc] init];
  highlight.linkRect = rect;
  NSString *string = url.absoluteString;
  id item = ((id (*)(id, SEL, NSURL *, NSRange))objc_msgSend)([itemClass alloc], initItem, url,
                                                               NSMakeRange(0, string.length));
  NSPoint clampedPointer = SXClampPointToRect(pointer, rect);
  highlight.presentingContext = ((id (*)(id, SEL, NSPoint, NSView *, id))objc_msgSend)([contextClass alloc], initContext,
                                                                                       clampedPointer, view, highlight);
  highlight.presenter = [[presenterClass alloc] init];
  if (!item || !highlight.presentingContext || !highlight.presenter) return nil;
  *outItem = item;
  if (outDocumentContext) {
    *outDocumentContext = SXMakeRevealDocumentContext(documentURL);
  }
  return highlight;
}

// Debug: a stand-in for the force-click recognizer that runs a press at `point` (view coordinates of the page's
// widget) through the same controller setup, then ramps pressure to the deep press. Logs every message it gets.
@interface SXDebugImmediateRecognizer : NSObject
@property(nonatomic, weak) NSView *view;
@property(nonatomic) NSPoint location;
@property(nonatomic) NSGestureRecognizerState state;
@property(nonatomic, strong) id animationController;
@property(nonatomic) CGFloat animationProgress;
@end

@implementation SXDebugImmediateRecognizer
- (NSPoint)locationInView:(NSView *)view {
  return view == self.view ? self.location : [view convertPoint:self.location fromView:self.view];
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
  NSMethodSignature *sig = [super methodSignatureForSelector:sel];
  if (!sig) {
    NSLog(@"[SXForceDebug] recognizer got unknown %@", NSStringFromSelector(sel));
    sig = [NSMethodSignature signatureWithObjCTypes:"@@:"];
  }
  return sig;
}
- (void)forwardInvocation:(NSInvocation *)invocation {
  id nilResult = nil;
  if (invocation.methodSignature.methodReturnLength == sizeof(id)) [invocation setReturnValue:&nilResult];
}
@end

@interface SXBrowserTab (SXForceTouchLookUp)
- (void)sx_prepareForceTouchLookUpForRecognizer:(NSImmediateActionGestureRecognizer *)recognizer;
- (BOOL)sx_quickLookWithEvent:(NSEvent *)event inWidget:(NSView *)widget fallback:(void (^)(void))fallback;
- (BOOL)sx_presentChromiumLookUpTerm:(NSAttributedString *)term baseline:(NSPoint)baseline inWidget:(NSView *)widget;
- (void)sx_waitForForceTouchLookUpHitTest;
- (void)sx_forceTouchLookUpWillBeginForRecognizer:(NSImmediateActionGestureRecognizer *)recognizer;
- (void)sx_forceTouchLookUpProgress:(CGFloat)progress;
- (void)sx_forceTouchLookUpCommittedForRecognizer:(NSImmediateActionGestureRecognizer *)recognizer;
- (void)sx_forceTouchLookUpCancelledCommitted:(BOOL)committed;
- (void)sx_dismissActiveLookUp;
- (void)sx_clearForceLookUpMouseSuppression;
- (BOOL)sx_shouldSwallowMouseDragged;
- (BOOL)sx_shouldSwallowMouseUp;
- (void)sx_cancelOpenMouseDownInWidget:(NSView * _Nullable)widget;
- (void)sx_suppressNextPageClick;
- (void)sx_allowPageClick;
@end

// Delegate for the force-click recognizer installed on each RenderWidgetHostViewCocoa.
@interface SXForceTouchLookUpDelegate : NSObject <NSImmediateActionGestureRecognizerDelegate>
@property(nonatomic, weak) SXBrowserTab *tab;
@property(nonatomic) BOOL committed;  // this press's preview / Look Up reached the deep click
@end

@implementation SXForceTouchLookUpDelegate
- (void)immediateActionRecognizerWillPrepare:(NSImmediateActionGestureRecognizer *)recognizer {
  gSXForceLookUpOwnsPress = NO;
  self.committed = NO;
  [self.tab sx_prepareForceTouchLookUpForRecognizer:recognizer];
}

- (void)immediateActionRecognizerWillBeginAnimation:(NSImmediateActionGestureRecognizer *)recognizer {
  // AppKit reads animationController right after this returns; with no controller the press falls through to
  // Chromium's own deep-press Look Up, which pops in at full size. A fast press can get here before the page has
  // answered the word hit test, so wait for it briefly (WebKit blocks on its hit-test reply here the same way).
  [self.tab sx_waitForForceTouchLookUpHitTest];
  // The press becomes a preview or Look Up, not a click or drag: immediately suppress drags & clicks.
  if (recognizer.animationController) {
    [self.tab sx_forceTouchLookUpWillBeginForRecognizer:recognizer];
  }
}

- (void)immediateActionRecognizerDidUpdateAnimation:(NSImmediateActionGestureRecognizer *)recognizer {
  [self.tab sx_forceTouchLookUpProgress:recognizer.animationProgress];
}

- (void)immediateActionRecognizerDidCompleteAnimation:(NSImmediateActionGestureRecognizer *)recognizer {
  self.committed = YES;
  [self.tab sx_forceTouchLookUpCommittedForRecognizer:recognizer];
}

- (void)immediateActionRecognizerDidCancelAnimation:(NSImmediateActionGestureRecognizer *)recognizer {
  // A press let go before the preview committed is an ordinary click again. A cancel after the deep click (the
  // finger lifting off an open preview) is not: keep the highlight until the popover closes and keep suppressing click.
  [self.tab sx_forceTouchLookUpCancelledCommitted:self.committed];
}

@end

static const void *kSXForceTouchRecognizerKey = &kSXForceTouchRecognizerKey;

static SXBrowserTab * _Nullable SXTabForLookUpWidget(NSView *view) {
  for (NSGestureRecognizer *g in view.gestureRecognizers) {
    id delegate = g.delegate;
    if ([delegate isKindOfClass:SXForceTouchLookUpDelegate.class]) return ((SXForceTouchLookUpDelegate *)delegate).tab;
  }
  return nil;
}

static BOOL SXRouteQuickLookToSafarium(NSView *view, NSEvent *event, void (^fallback)(void)) {
  SXBrowserTab *tab = SXTabForLookUpWidget(view);
  return tab ? [tab sx_quickLookWithEvent:event inWidget:view fallback:fallback] : NO;
}

static BOOL SXPresentChromiumLookUp(NSView *view, NSAttributedString *string, NSPoint baseline) {
  SXBrowserTab *tab = SXTabForLookUpWidget(view);
  return tab ? [tab sx_presentChromiumLookUpTerm:string baseline:baseline inWidget:view] : NO;
}

static void SXInstallForceTouchLookUp(NSView * _Nullable root, SXForceTouchLookUpDelegate *delegate) {
  if (!root || !delegate) return;
  static Class rwhvCls = NSClassFromString(@"RenderWidgetHostViewCocoa");
  if (rwhvCls && [root isKindOfClass:rwhvCls]) {
    if (!objc_getAssociatedObject(root, kSXForceTouchRecognizerKey)) {
      Class recognizerCls = NSClassFromString(@"NSImmediateActionGestureRecognizer");
      if (!recognizerCls) return;
      NSImmediateActionGestureRecognizer *recognizer = [[recognizerCls alloc] init];
      recognizer.delegate = delegate;
      recognizer.delaysPrimaryMouseButtonEvents = NO;  // plain clicks and drags reach Chromium unchanged
      [root addGestureRecognizer:recognizer];
      objc_setAssociatedObject(root, kSXForceTouchRecognizerKey, recognizer, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return;
  }
  for (NSView *sub in root.subviews) SXInstallForceTouchLookUp(sub, delegate);
}

static void SXApplyNativeTopInsetInSubtree(NSView * _Nullable root,
                                           NSView * _Nullable excludeSubtree,
                                           CGFloat inset) {
  if (!root || root == excludeSubtree) {
    return;
  }
  if ([root respondsToSelector:@selector(setSafariumTopContentInset:)]) {
    [(id)root setSafariumTopContentInset:inset];
  }
  for (NSView *sub in root.subviews) {
    if (sub == excludeSubtree) continue;
    SXApplyNativeTopInsetInSubtree(sub, excludeSubtree, inset);
  }
}

@interface SXBrowserTab (SXHostCanvasInternal)
- (void)handleHostEffectiveAppearanceChanged;
@end

/// SAFARIUM_SCROLL_DEBUG=1 only: `SafariumDebugDevToolsDrag` distributed notification ("<delta> <frames>") replays a
/// docked Web Inspector splitter drag at 120 Hz on the active tab, through the same path as a real drag (a real drag
/// reads the physical cursor, so synthetic mouse events cannot drive it). See scripts/flicker/dtdrag.sh.
static void SXRunDevToolsDragDebug(NSString *spec);
static void SXRegisterDevToolsDragDebugTab(SXBrowserTab *tab) {
  static NSHashTable<SXBrowserTab *> *tabs;
  static dispatch_once_t once;
  if (!getenv("SAFARIUM_SCROLL_DEBUG")) return;
  dispatch_once(&once, ^{
    tabs = [NSHashTable weakObjectsHashTable];
    [[NSDistributedNotificationCenter defaultCenter] addObserverForName:@"SafariumDebugDevToolsDrag"
                                                                 object:nil
                                                                  queue:[NSOperationQueue mainQueue]
                                                             usingBlock:^(NSNotification *note) {
      NSString *spec = [note.object isKindOfClass:[NSString class]] ? note.object : @"-120 30";
      for (SXBrowserTab *t in tabs) {
        SXBrowserHostView *hv = [t valueForKey:@"hostView"];
        if (t.isTabActive && hv.devToolsDocked && hv.window.isVisible) {
          objc_setAssociatedObject(NSApp, "SXDevToolsDragDebugTab", t, OBJC_ASSOCIATION_ASSIGN);
          SXRunDevToolsDragDebug(spec);
          return;
        }
      }
    }];
  });
  [tabs addObject:tab];
}

@implementation SXBrowserHostView

- (instancetype)initWithFrame:(NSRect)frameRect {
  self = [super initWithFrame:frameRect];
  if (self) {
    _devToolsHeight = 320.0;
    _devToolsWidth = 420.0;
    _devToolsDockMode = SXDevToolsDockBottom;
  }
  return self;
}

- (void)viewDidChangeEffectiveAppearance {
  [super viewDidChangeEffectiveAppearance];
  [self.ownerTab handleHostEffectiveAppearanceChanged];
}

- (BOOL)isFlipped {
  return NO;
}

- (NSView *)hitTest:(NSPoint)point {
  if (self.isHidden || (self.ownerTab && !self.ownerTab.isTabActive)) {
    return nil;
  }
  return [super hitTest:point];
}

- (NSRect)webContentRectForBounds:(NSRect)bounds {
  if (!self.devToolsDocked || !self.devToolsContainer || !self.devToolsSplitter) {
    return bounds;
  }
  CGFloat splitThick = kSXDevToolsDividerThickness;
  if (self.devToolsDockMode == SXDevToolsDockLeft) {
    CGFloat maxW = fmax(280.0, bounds.size.width - 240.0);
    CGFloat devW = round(fmax(280.0, fmin(maxW, self.devToolsWidth)));
    CGFloat webX = devW + splitThick;
    return NSMakeRect(webX, 0, fmax(1.0, bounds.size.width - webX), bounds.size.height);
  } else if (self.devToolsDockMode == SXDevToolsDockRight) {
    CGFloat maxW = fmax(280.0, bounds.size.width - 240.0);
    CGFloat devW = round(fmax(280.0, fmin(maxW, self.devToolsWidth)));
    return NSMakeRect(0, 0, fmax(1.0, bounds.size.width - devW - splitThick), bounds.size.height);
  } else {
    CGFloat maxH = fmax(180.0, bounds.size.height - 140.0);
    CGFloat devH = round(fmax(180.0, fmin(maxH, self.devToolsHeight)));
    CGFloat webY = devH + splitThick;
    return NSMakeRect(0, webY, bounds.size.width, fmax(1.0, bounds.size.height - webY));
  }
}

- (void)syncLayoutAndVisibility {
  NSRect bounds = self.bounds;
  BOOL hidden = self.isHidden;
  BOOL docked = self.devToolsDocked && self.devToolsContainer && self.devToolsSplitter && self.devToolsControlBar;
  CGFloat splitThick = kSXDevToolsDividerThickness;
  // Safari's docked inspector has no title row: close and dock buttons sit in the DevTools tab bar
  // (SXDevToolsTheme.h), so the native bar stays hidden and takes no space.
  CGFloat barH = 0.0;
  NSRect webRect = bounds;

  if (docked) {
    NSRect paneRect = NSZeroRect;
    NSRect splitRect = NSZeroRect;

    if (self.devToolsDockMode == SXDevToolsDockLeft) {
      CGFloat maxW = fmax(280.0, bounds.size.width - 240.0);
      CGFloat devW = round(fmax(280.0, fmin(maxW, self.devToolsWidth)));
      paneRect = NSMakeRect(0, 0, devW, bounds.size.height);
      splitRect = NSMakeRect(devW, 0, splitThick + kSXDevToolsResizerOverlap, bounds.size.height);
      webRect = NSMakeRect(devW + splitThick, 0, fmax(1.0, bounds.size.width - devW - splitThick), bounds.size.height);
    } else if (self.devToolsDockMode == SXDevToolsDockRight) {
      CGFloat maxW = fmax(280.0, bounds.size.width - 240.0);
      CGFloat devW = round(fmax(280.0, fmin(maxW, self.devToolsWidth)));
      CGFloat webW = fmax(1.0, bounds.size.width - devW - splitThick);
      webRect = NSMakeRect(0, 0, webW, bounds.size.height);
      splitRect = NSMakeRect(webW - kSXDevToolsResizerOverlap, 0, splitThick + kSXDevToolsResizerOverlap, bounds.size.height);
      paneRect = NSMakeRect(webW + splitThick, 0, devW, bounds.size.height);
    } else {
      CGFloat maxH = fmax(180.0, bounds.size.height - 140.0);
      CGFloat devH = round(fmax(180.0, fmin(maxH, self.devToolsHeight)));
      paneRect = NSMakeRect(0, 0, bounds.size.width, devH);
      splitRect = NSMakeRect(0, devH, bounds.size.width, splitThick + kSXDevToolsResizerOverlap);
      webRect = NSMakeRect(0, devH + splitThick, bounds.size.width, fmax(1.0, bounds.size.height - devH - splitThick));
    }

    NSRect barRect = NSMakeRect(paneRect.origin.x, NSMaxY(paneRect) - barH, paneRect.size.width, barH);
    NSRect devRect = NSMakeRect(paneRect.origin.x, paneRect.origin.y, paneRect.size.width, fmax(1.0, paneRect.size.height - barH));

    // The inspector follows the system appearance; the host window's appearance follows the page tint, which made
    // the bar dark above a light inspector on dark pages.
    NSAppearance *sysAppearance = NSApp.effectiveAppearance;
    if (![self.devToolsControlBar.appearance.name isEqualToString:sysAppearance.name]) {
      self.devToolsControlBar.appearance = sysAppearance;
      self.devToolsSplitter.appearance = sysAppearance;
      [self.devToolsControlBar setNeedsDisplay:YES];
      [self.devToolsSplitter setNeedsDisplay:YES];
    }
    self.devToolsControlBar.hidden = YES;
    if (!NSEqualRects(self.devToolsControlBar.frame, barRect)) {
      self.devToolsControlBar.frame = barRect;
    }

    self.devToolsContainer.hidden = hidden;
    self.devToolsContainer.alphaValue = hidden ? 0.0 : 1.0;
    if (self.devToolsContainer.layer) self.devToolsContainer.layer.hidden = hidden;
    if (!NSEqualRects(self.devToolsContainer.frame, devRect)) {
      self.devToolsContainer.frame = devRect;
    }
    SXSyncSubviewHierarchy(self.devToolsContainer, self.devToolsContainer.bounds, hidden);

    self.devToolsSplitter.hidden = hidden;
    self.devToolsSplitter.alphaValue = hidden ? 0.0 : 1.0;
    if (!NSEqualRects(self.devToolsSplitter.frame, splitRect)) {
      self.devToolsSplitter.frame = splitRect;
      [self.devToolsSplitter setNeedsDisplay:YES];
      if (self.window) {
        [self.window invalidateCursorRectsForView:self.devToolsSplitter];
      }
    }
  }

  for (NSView *sub in self.subviews) {
    if (sub == self.devToolsContainer || sub == self.devToolsSplitter || sub == self.devToolsControlBar) {
      continue;
    }
    BOOL wasHidden = sub.isHidden;
    if (sub.hidden != hidden) sub.hidden = hidden;
    CGFloat targetAlpha = hidden ? 0.0 : 1.0;
    if (sub.alphaValue != targetAlpha) sub.alphaValue = targetAlpha;
    if (sub.layer && sub.layer.hidden != hidden) sub.layer.hidden = hidden;
    if (!NSEqualRects(sub.frame, webRect)) sub.frame = webRect;
    sub.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    if (!hidden && wasHidden) sub.needsLayout = YES;
  }
  [self.ownerTab syncNativeTopContentInsetIfNeeded];
  [self.ownerTab syncDockedDevToolsWindowFrame];
}

- (void)layout {
  [super layout];
  [self syncLayoutAndVisibility];
}

- (void)setFrameSize:(NSSize)newSize {
  [super setFrameSize:newSize];
  if (self.isHidden) {
    // Keep the AppKit frame updated, but defer Blink/GPU surface resize and sampler timer work until unhidden.
    return;
  }
  [self syncLayoutAndVisibility];
  [self.ownerTab handleHostViewFrameChanged];
}

- (void)setHidden:(BOOL)hidden {
  BOOL changed = (self.isHidden != hidden);
  [super setHidden:hidden];
  [self syncLayoutAndVisibility];
  if (changed) {
    [self.ownerTab handleHostViewVisibilityChanged:hidden];
    if (!hidden) {
      [self.ownerTab handleHostViewFrameChanged];
    }
  }
}

- (void)setFrameOrigin:(NSPoint)newOrigin {
  BOOL moved = !NSEqualPoints(newOrigin, self.frame.origin);
  [super setFrameOrigin:newOrigin];
  // A move without a size change runs no -layout, but it moves the docked inspector's slot.
  if (moved && self.devToolsDocked) [self.ownerTab syncDockedDevToolsWindowFrame];
}

- (void)viewWillMoveToWindow:(NSWindow *)newWindow {
  if (self.window && newWindow != self.window) self.lastWindowMoveAt = CACurrentMediaTime();
  [super viewWillMoveToWindow:newWindow];
}

- (void)viewDidMoveToWindow {
  [super viewDidMoveToWindow];
  self.lastWindowMoveAt = CACurrentMediaTime();
  if (self.window) {
    [self syncLayoutAndVisibility];
    [self.ownerTab handleHostViewFrameChanged];
  }
}

- (void)debugApplyDevToolsDragDelta:(CGFloat)delta {
  if (!self.devToolsDocked) return;
  if (self.devToolsDockMode == SXDevToolsDockLeft || self.devToolsDockMode == SXDevToolsDockRight) {
    CGFloat maxW = fmax(280.0, self.bounds.size.width - 240.0);
    CGFloat sign = self.devToolsDockMode == SXDevToolsDockLeft ? 1.0 : -1.0;
    self.devToolsWidth = round(fmax(280.0, fmin(maxW, self.devToolsWidth + sign * delta)));
  } else {
    CGFloat maxH = fmax(180.0, self.bounds.size.height - 140.0);
    self.devToolsHeight = round(fmax(180.0, fmin(maxH, self.devToolsHeight + delta)));
  }
  [self.devToolsSplitter debugDragStep];
}

// Trackpad pinch-to-zoom is handled directly by Chromium's native 120fps GPU compositor
// (RenderWidgetHostViewCocoa) with zero CDP interception. Do NOT override magnifyWithEvent:
// here so native pinch gestures retain full 120fps smoothness and cursor anchor fidelity.

@end

static void SXRunDevToolsDragDebug(NSString *spec) {
  NSArray<NSString *> *parts = [spec componentsSeparatedByString:@" "];
  CGFloat total = parts.count > 0 ? parts[0].doubleValue : -120.0;
  int frames = parts.count > 1 ? MAX(1, parts[1].intValue) : 30;
  __block int i = 0;
  NSTimer *timer = [NSTimer timerWithTimeInterval:1.0 / 120.0 repeats:YES block:^(NSTimer *t) {
    SXBrowserTab *tab = objc_getAssociatedObject(NSApp, "SXDevToolsDragDebugTab");
    if (i == 0) {
      FILE *f = fopen("/tmp/safarium-scroll.log", "a");
      if (f) { fprintf(f, "dtdrag start t=%.4f\n", CACurrentMediaTime()); fclose(f); }
    }
    if (!tab || i >= frames) {
      [t invalidate];
      FILE *f = fopen("/tmp/safarium-scroll.log", "a");
      if (f) { fprintf(f, "dtdrag done steps=%d t=%.4f\n", i, CACurrentMediaTime()); fclose(f); }
      return;
    }
    i++;
    [(SXBrowserHostView *)[tab valueForKey:@"hostView"] debugApplyDevToolsDragDelta:total / frames];
  }];
  [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
}

#pragma mark - Navigation freeze frame view

// Freeze frames are kept as IOSurfaces: as layer contents they are shared with the window server instead of copied,
// so the overlay shows the picture in the very frame it is added (a 13 MB CGImage took 1-2 frames to arrive, which
// let one blank frame through at the view swap).
static id _Nullable SXCopyImageToIOSurface(CGImageRef image) {
  if (!image) return nil;
  size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
  if (w == 0 || h == 0) return nil;
  NSDictionary *props = @{ (id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(h), (id)kIOSurfaceBytesPerElement : @4,
                           (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') };
  IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
  if (!surface) return nil;
  IOSurfaceLock(surface, 0, NULL);
  CGColorSpaceRef cs = CGImageGetColorSpace(image);
  CGColorSpaceRef space = cs ? (CGColorSpaceRef)CFRetain(cs) : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(IOSurfaceGetBaseAddress(surface), w, h, 8, IOSurfaceGetBytesPerRow(surface),
                                           space, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  if (!ctx && space) {
    CGColorSpaceRelease(space);
    space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    ctx = CGBitmapContextCreate(IOSurfaceGetBaseAddress(surface), w, h, 8, IOSurfaceGetBytesPerRow(surface),
                                space, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  }
  if (ctx && space) {
    CFPropertyListRef plist = CGColorSpaceCopyPropertyList(space);
    if (plist) {
      IOSurfaceSetValue(surface, kIOSurfaceColorSpace, plist);
      CFRelease(plist);
    }
  }
  if (ctx) {
    CGContextSetBlendMode(ctx, kCGBlendModeCopy);
    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), image);
    CGContextRelease(ctx);
  }
  if (space) CGColorSpaceRelease(space);
  IOSurfaceUnlock(surface, 0, NULL);
  if (!ctx) { CFRelease(surface); return nil; }
  return CFBridgingRelease(surface);
}

static size_t SXFreezeImageWidth(id image) {
  if (!image) return 0;
  CFTypeRef ref = (__bridge CFTypeRef)image;
  CFTypeID tid = CFGetTypeID(ref);
  if (tid == IOSurfaceGetTypeID()) return IOSurfaceGetWidth((IOSurfaceRef)ref);
  if (tid == CGImageGetTypeID()) return CGImageGetWidth((CGImageRef)ref);
  return 0;
}
static size_t SXFreezeImageHeight(id image) {
  if (!image) return 0;
  CFTypeRef ref = (__bridge CFTypeRef)image;
  CFTypeID tid = CFGetTypeID(ref);
  if (tid == IOSurfaceGetTypeID()) return IOSurfaceGetHeight((IOSurfaceRef)ref);
  if (tid == CGImageGetTypeID()) return CGImageGetHeight((CGImageRef)ref);
  return 0;
}

// SAFARIUM_FREEZE_DEBUG=1: append every freeze-frame step to /tmp/safarium-freeze.log (the app's os_log output
// is not visible in `log show`).
static FILE *SXFreezeDebugFile(void) {
  static FILE *f;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ if (getenv("SAFARIUM_FREEZE_DEBUG")) f = fopen("/tmp/safarium-freeze.log", "a"); });
  return f;
}
#define SXFreezeLog(fmt, ...) do { FILE *sxf = SXFreezeDebugFile(); if (sxf) { \
    fprintf(sxf, "[freeze] %.3f %s\n", CACurrentMediaTime(), [[NSString stringWithFormat:fmt, ##__VA_ARGS__] UTF8String]); \
    fflush(sxf); } } while (0)

/// Shows a still copy of the page over the web view while Chromium swaps in the next document's view.
/// Purely visual: never takes clicks, scrolls or keyboard focus away from the live page underneath.
@interface SXFreezeFrameView : NSView
@end

@implementation SXFreezeFrameView
- (instancetype)initWithFrame:(NSRect)frameRect {
  if ((self = [super initWithFrame:frameRect])) {
    // Layer-hosting (layer set before wantsLayer): AppKit never redraws or clears the contents. A layer-backed view
    // lost its contents when its host view was unhidden (tab switch), showing a blank frame.
    CALayer *layer = [CALayer layer];
    self.layer = layer;
    self.wantsLayer = YES;
    self.layer.contentsGravity = kCAGravityResize;
    self.layer.actions = @{ @"contents": [NSNull null], @"bounds": [NSNull null], @"position": [NSNull null],
                            @"hidden": [NSNull null], @"opacity": [NSNull null] };
    self.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  }
  return self;
}
- (NSView *)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)acceptsFirstResponder { return NO; }
- (BOOL)isOpaque { return YES; }
@end

static void SXDisableLayerImplicitTransitions(CALayer *layer, int depth) {
  if (!layer || depth > 5) return;
  static NSDictionary<NSString *, id<CAAction>> *kNoActions = nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    id nullAction = [NSNull null];
    kNoActions = @{
      @"sublayers": nullAction,
      @"transition": nullAction,
      @"contents": nullAction,
      @"hidden": nullAction,
      @"opacity": nullAction,
      @"backgroundColor": nullAction,
      @"bounds": nullAction,
      @"position": nullAction,
      @"transform": nullAction,
      @"onOrderIn": nullAction,
      @"onOrderOut": nullAction
    };
  });
  if (layer.actions != kNoActions) {
    layer.actions = kNoActions;
  }
  [layer removeAnimationForKey:@"transition"];
  for (CALayer *sub in layer.sublayers) {
    SXDisableLayerImplicitTransitions(sub, depth + 1);
  }
}

static void SXStripRenderWidgetTransitionsInView(NSView *root) {
  if (!root) return;
  for (NSView *sub in root.subviews) {
    if ([sub isKindOfClass:[SXFreezeFrameView class]]) continue;
    NSString *clsName = NSStringFromClass([sub class]);
    if ([clsName containsString:@"WebContentsView"] ||
        [clsName containsString:@"RenderWidgetHostView"] ||
        [clsName containsString:@"CefBrowserHostView"]) {
      if (sub.layer) {
        SXDisableLayerImplicitTransitions(sub.layer, 0);
      }
    }
    SXStripRenderWidgetTransitionsInView(sub);
  }
}

@interface SXBrowserTab (SXFreezeFrameSwap)
- (void)handleRenderWidgetVisibilityChanged;
@end

// Chromium shows/hides its RenderWidgetHostViewCocoa with -setHidden: when it swaps views at a navigation commit.
// That happens on the main thread inside the commit task, ~100 ms before CEF's OnLoadStart reaches us, and the
// empty new view is on screen from the next frame. Watching -setHidden: lets the freeze frame go up in that same
// AppKit transaction, so no blank frame is ever presented.
static void (*gSXOrigRWHVSetHidden)(id, SEL, BOOL) = NULL;
static void (*gSXOrigRWHVRemoveFromSuperview)(id, SEL) = NULL;
static void (*gSXOrigRWHVMouseDown)(id, SEL, NSEvent *) = NULL;
static void (*gSXOrigRWHVMouseDragged)(id, SEL, NSEvent *) = NULL;
static void (*gSXOrigRWHVMouseUp)(id, SEL, NSEvent *) = NULL;
static void (*gSXOrigRWHVMouseMoved)(id, SEL, NSEvent *) = NULL;
static void (*gSXOrigRWHVMouseEntered)(id, SEL, NSEvent *) = NULL;
static void (*gSXOrigRWHVMouseExited)(id, SEL, NSEvent *) = NULL;
static void (*gSXOrigRWHVCursorUpdate)(id, SEL, NSEvent *) = NULL;
static void (*gSXOrigRWHVProcessedOverscroll)(id, SEL, const void *) = NULL;

static BOOL SXRWHVIsInInactiveTab(NSView *view) {
  for (NSView *v = view.superview; v; v = v.superview) {
    if ([v isKindOfClass:[SXBrowserHostView class]]) {
      SXBrowserHostView *host = (SXBrowserHostView *)v;
      if (host.devToolsContainer && [view isDescendantOf:host.devToolsContainer]) {
        return NO;
      }
      return host.ownerTab != nil && !host.ownerTab.isTabActive;
    }
  }
  return NO;
}

static void SXRWHVMouseDown(id self, SEL _cmd, NSEvent *event) {
  SXBrowserTab *tab = SXTabForLookUpWidget((NSView *)self);
  if (tab) [tab sx_clearForceLookUpMouseSuppression];
  if (gSXOrigRWHVMouseDown) gSXOrigRWHVMouseDown(self, _cmd, event);
}

static void SXRWHVMouseDragged(id self, SEL _cmd, NSEvent *event) {
  if (SXRWHVIsInInactiveTab((NSView *)self)) return;
  SXBrowserTab *tab = SXTabForLookUpWidget((NSView *)self);
  if (tab && [tab sx_shouldSwallowMouseDragged]) return;
  if (gSXOrigRWHVMouseDragged) gSXOrigRWHVMouseDragged(self, _cmd, event);
}

static void SXRWHVMouseUp(id self, SEL _cmd, NSEvent *event) {
  SXBrowserTab *tab = SXTabForLookUpWidget((NSView *)self);
  if (tab && [tab sx_shouldSwallowMouseUp]) return;
  if (gSXOrigRWHVMouseUp) gSXOrigRWHVMouseUp(self, _cmd, event);
}

static void SXRWHVMouseMoved(id self, SEL _cmd, NSEvent *event) {
  if (SXRWHVIsInInactiveTab((NSView *)self)) return;
  if (!(NSEvent.pressedMouseButtons & 1)) {
    SXBrowserTab *tab = SXTabForLookUpWidget((NSView *)self);
    if (tab) [tab sx_clearForceLookUpMouseSuppression];
  }
  if (gSXOrigRWHVMouseMoved) gSXOrigRWHVMouseMoved(self, _cmd, event);
}

static void SXRWHVMouseEntered(id self, SEL _cmd, NSEvent *event) {
  if (SXRWHVIsInInactiveTab((NSView *)self)) return;
  if (gSXOrigRWHVMouseEntered) gSXOrigRWHVMouseEntered(self, _cmd, event);
}

static void SXRWHVMouseExited(id self, SEL _cmd, NSEvent *event) {
  if (SXRWHVIsInInactiveTab((NSView *)self)) return;
  if (gSXOrigRWHVMouseExited) gSXOrigRWHVMouseExited(self, _cmd, event);
}

static void SXRWHVCursorUpdate(id self, SEL _cmd, NSEvent *event) {
  if (SXRWHVIsInInactiveTab((NSView *)self)) return;
  if (gSXOrigRWHVCursorUpdate) gSXOrigRWHVCursorUpdate(self, _cmd, event);
}

static void SXNotifyHostTabRenderWidgetSwap(NSView *view) {
  for (NSView *v = view.superview; v; v = v.superview) {
    if ([v isKindOfClass:[SXBrowserHostView class]]) {
      SXBrowserHostView *host = (SXBrowserHostView *)v;
      if (host.devToolsContainer && [view isDescendantOf:host.devToolsContainer]) break;  // docked DevTools
      [host.ownerTab handleRenderWidgetVisibilityChanged];
      break;
    }
  }
}

static void SXRWHVProcessedOverscroll(id self, SEL _cmd, const void *paramsPtr) {
  if (gSXOrigRWHVProcessedOverscroll) {
    gSXOrigRWHVProcessedOverscroll(self, _cmd, paramsPtr);
  }
  if (!paramsPtr) return;
  // ui::DidOverscrollParams starts with `gfx::Vector2dF accumulated_overscroll` (floats[0..1])
  // followed by `gfx::Vector2dF latest_overscroll_delta` (floats[2..3]).
  const float *floats = (const float *)paramsPtr;
  float accumulatedX = floats[0];
  float accumulatedY = floats[1];
  float latestDeltaX = floats[2];
  if (!isfinite(accumulatedY)) return;
  NSView *view = (NSView *)self;
  // Convert raw accumulated overscroll using the exact macOS hyperbolic curve
  // patched into Blink's ElasticOverscrollControllerExponential (reading the same env vars).
  static double rubberbandCoeff = 0.55;
  static double rubberbandMaxFrac = 0.45;
  static dispatch_once_t rbOnce;
  dispatch_once(&rbOnce, ^{
    auto readEnv = [](const char *name, double minV, double maxV, double fallback) -> double {
      const char *s = getenv(name);
      if (!s || !*s) return fallback;
      char *end = nullptr;
      double v = strtod(s, &end);
      if (end == s || !isfinite(v)) return fallback;
      return fmin(maxV, fmax(minV, v));
    };
    rubberbandCoeff = readEnv("SAFARIUM_RUBBERBAND_COEFF", 0.05, 1.0, 0.55);
    rubberbandMaxFrac = readEnv("SAFARIUM_RUBBERBAND_MAX_FRAC", 0.10, 0.60, 0.45);
  });
  // ui::DidOverscrollParams::accumulated_overscroll is in physical viewport pixels on macOS
  // Retina displays; divide by backingScaleFactor so overscrollY matches logical points 1:1.
  double backingScale = view.window ? (double)view.window.backingScaleFactor : 2.0;
  if (backingScale < 1.0) backingScale = 1.0;
  double rawY = (double)(-accumulatedY) / backingScale;
  double dim = (double)view.bounds.size.height;
  double length = dim > 1.0 ? fmax(320.0, dim) : 800.0;
  double mag = fabs(rawY);
  double damped = mag > 0.0 ? (rubberbandCoeff * mag * length) / (length + rubberbandCoeff * mag) : 0.0;
  double clamped = fmin(damped, length * rubberbandMaxFrac);
  CGFloat overscrollY = (CGFloat)(rawY < 0.0 ? -clamped : clamped);
  for (NSView *v = view.superview; v; v = v.superview) {
    if ([v isKindOfClass:[SXBrowserHostView class]]) {
      SXBrowserHostView *host = (SXBrowserHostView *)v;
      if (host.devToolsContainer && [view isDescendantOf:host.devToolsContainer]) break;
      SXBrowserTab *tab = host.ownerTab;
      if (tab && [tab.delegate respondsToSelector:@selector(browserTab:didUpdateOverscrollY:armed:)]) {
        [tab.delegate browserTab:tab didUpdateOverscrollY:overscrollY armed:(overscrollY >= 106.0)];
      }
      if (tab && isfinite(accumulatedX) && isfinite(latestDeltaX) &&
          (fabsf(accumulatedX) > 0.5f || fabsf(latestDeltaX) > 0.5f) &&
          [tab.delegate respondsToSelector:@selector(browserTab:didUpdateOverscrollX:deltaX:)]) {
        [tab.delegate browserTab:tab didUpdateOverscrollX:(CGFloat)(-accumulatedX) deltaX:(CGFloat)(-latestDeltaX)];
      }
      break;
    }
  }
}

static void SXRWHVSetHidden(id self, SEL _cmd, BOOL hidden) {
  NSView *view = (NSView *)self;
  BOOL changed = (view.isHidden != hidden);
  if (changed) {
    // Pin the freeze overlay BEFORE Chromium hides/shows the view so the cover lands in the same
    // AppKit transaction while the view hierarchy is still intact.
    SXNotifyHostTabRenderWidgetSwap(view);
  }
  // Suppress Core Animation's implicit 0.25s `CATransition` fade on `WebContentsViewCocoa`'s
  // delegate-less `CALayer` (`sublayers`) when Chromium swaps or detaches `RenderWidgetHostViewCocoa`.
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (view.superview.layer) SXDisableLayerImplicitTransitions(view.superview.layer, 0);
  if (gSXOrigRWHVSetHidden) gSXOrigRWHVSetHidden(self, _cmd, hidden);
  if (view.layer) SXDisableLayerImplicitTransitions(view.layer, 0);
  if (!hidden) {
    for (NSView *v = view.superview; v; v = v.superview) {
      if ([v isKindOfClass:[SXBrowserHostView class]]) {
        SXBrowserHostView *host = (SXBrowserHostView *)v;
        if (host.devToolsContainer && [view isDescendantOf:host.devToolsContainer]) break;
        [host.ownerTab syncNativeTopContentInsetIfNeeded];
        break;
      }
    }
  }
  [CATransaction commit];
}

static void SXRWHVRemoveFromSuperview(id self, SEL _cmd) {
  NSView *view = (NSView *)self;
  NSView *superview = view.superview;
  if (!view.isHidden && superview) {
    SXNotifyHostTabRenderWidgetSwap(view);
  }
  // Wrapping removal in disabled actions AND disabling `sublayers` actions on `WebContentsViewCocoa.layer`
  // stops Core Animation from running an implicit 0.25s crossfade over the incoming page when Chromium's
  // delayed perform removes the outgoing RenderWidgetHostViewCocoa.
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (superview.layer) SXDisableLayerImplicitTransitions(superview.layer, 0);
  if (gSXOrigRWHVRemoveFromSuperview) gSXOrigRWHVRemoveFromSuperview(self, _cmd);
  if (superview.layer) [superview.layer removeAnimationForKey:@"transition"];
  [CATransaction commit];
}

static NSMapTable<NSView *, SXBrowserTab *> *SXHostViewTabMap(void) {
  static NSMapTable<NSView *, SXBrowserTab *> *map = nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    map = [NSMapTable weakToWeakObjectsMapTable];
  });
  return map;
}

static id (*gSXOrigWebContentsBeginDrag)(id, SEL, NSArray<NSDraggingItem *> *, NSEvent *, id<NSDraggingSource>) = NULL;

static NSImage *SXCreateUnstretchedDragImage(NSImage *src, NSSize newSize, CGFloat backingScale) {
  if (!src || newSize.width < 1 || newSize.height < 1) return src;
  CGFloat scale = fmax(1.0, backingScale);
  NSInteger pxW = (NSInteger)llround(newSize.width * scale);
  NSInteger pxH = (NSInteger)llround(newSize.height * scale);
  NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]
      initWithBitmapDataPlanes:NULL
                    pixelsWide:pxW
                    pixelsHigh:pxH
                 bitsPerSample:8
               samplesPerPixel:4
                      hasAlpha:YES
                      isPlanar:NO
                colorSpaceName:NSDeviceRGBColorSpace
                   bytesPerRow:0
                  bitsPerPixel:0];
  if (!rep) return src;
  rep.size = newSize;

  NSGraphicsContext *ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
  if (!ctx) return src;
  [NSGraphicsContext saveGraphicsState];
  [NSGraphicsContext setCurrentContext:ctx];
  ctx.imageInterpolation = NSImageInterpolationHigh;
  [src drawInRect:NSMakeRect(0, 0, newSize.width, newSize.height)
         fromRect:NSZeroRect
        operation:NSCompositingOperationCopy
         fraction:1.0];
  [NSGraphicsContext restoreGraphicsState];

  NSImage *out = [[NSImage alloc] initWithSize:newSize];
  [out addRepresentation:rep];
  return out;
}

static id SXWebContentsBeginDraggingSession(
    id self,
    SEL _cmd,
    NSArray<NSDraggingItem *> *items,
    NSEvent *event,
    id<NSDraggingSource> source) {
  NSView *view = (NSView *)self;
  SXBrowserTab *tab = nil;
  for (NSView *v = view; v != nil; v = v.superview) {
    tab = [SXHostViewTabMap() objectForKey:v];
    if (tab) break;
  }

  BOOL hasDragImg = NO;
  double natW = 0, natH = 0, boxW = 0, boxH = 0;
  NSString *objectFit = @"";
  if (tab) {
    hasDragImg = [tab consumeRecentDragImageNaturalWidth:&natW
                                           naturalHeight:&natH
                                                boxWidth:&boxW
                                               boxHeight:&boxH
                                               objectFit:&objectFit];
  }

  CGFloat backingScale = view.window ? view.window.backingScaleFactor : 2.0;
  NSPoint mousePt = event ? [view convertPoint:event.locationInWindow fromView:nil] : NSZeroPoint;

  for (NSDraggingItem *item in items) {
    NSDraggingImageComponent *comp = item.imageComponents.firstObject;
    if (![comp.contents isKindOfClass:[NSImage class]]) continue;
    NSImage *img = (NSImage *)comp.contents;
    NSRect oldFrame = item.draggingFrame;
    CGFloat oldW = oldFrame.size.width > 1.0 ? oldFrame.size.width : img.size.width;
    CGFloat oldH = oldFrame.size.height > 1.0 ? oldFrame.size.height : img.size.height;
    if (oldW <= 1.0 || oldH <= 1.0) continue;

    CGFloat oldRatio = oldW / oldH;
    CGFloat targetW = oldW;
    CGFloat targetH = oldH;
    BOOL shouldResize = NO;

    if (hasDragImg && natW > 0.0 && natH > 0.0 && ![objectFit isEqualToString:@"fill"]) {
      CGFloat natRatio = (CGFloat)(natW / natH);
      CGFloat boxRatio = (boxW > 1.0 && boxH > 1.0) ? (CGFloat)(boxW / boxH) : oldRatio;
      if (fabs(oldRatio - natRatio) / natRatio > 0.03 &&
          fabs(oldRatio - boxRatio) / fmax(oldRatio, boxRatio) < 0.18) {
        if ([objectFit isEqualToString:@"contain"] || [objectFit isEqualToString:@"scale-down"]) {
          CGFloat s = fmin(oldW / (CGFloat)natW, oldH / (CGFloat)natH);
          targetW = round((CGFloat)natW * s);
          targetH = round((CGFloat)natH * s);
        } else {
          CGFloat maxDim = fmin(400.0, fmax(oldW, oldH));
          if (natRatio >= 1.0) {
            targetW = round(maxDim);
            targetH = round(maxDim / natRatio);
          } else {
            targetH = round(maxDim);
            targetW = round(maxDim * natRatio);
          }
        }
        shouldResize = (targetW >= 12.0 && targetH >= 12.0);
      }
    }

    if (!shouldResize) {
      NSImageRep *bestRep = nil;
      NSInteger bestArea = 0;
      for (NSImageRep *r in img.representations) {
        NSInteger area = r.pixelsWide * r.pixelsHigh;
        if (area > bestArea) {
          bestArea = area;
          bestRep = r;
        }
      }
      if (bestRep && bestRep.pixelsWide > 0 && bestRep.pixelsHigh > 0) {
        CGFloat pixRatio = (CGFloat)bestRep.pixelsWide / (CGFloat)bestRep.pixelsHigh;
        if (fabs(oldRatio - pixRatio) / pixRatio > 0.03) {
          CGFloat maxDim = fmin(400.0, fmax(oldW, oldH));
          if (pixRatio >= 1.0) {
            targetW = round(maxDim);
            targetH = round(maxDim / pixRatio);
          } else {
            targetH = round(maxDim);
            targetW = round(maxDim * pixRatio);
          }
          shouldResize = (targetW >= 12.0 && targetH >= 12.0);
        }
      }
    }

    if (getenv("SAFARIUM_DRAG_DEBUG")) {
      fprintf(stderr,
              "[DragFix] old=%.1fx%.1f nat=%.0fx%.0f box=%.0fx%.0f fit=%s -> new=%.1fx%.1f resize=%d\n",
              oldW, oldH, natW, natH, boxW, boxH, objectFit.UTF8String, targetW, targetH, shouldResize ? 1 : 0);
      fflush(stderr);
    }

    if (shouldResize) {
      NSSize newSize = NSMakeSize(targetW, targetH);
      NSImage *fixed = SXCreateUnstretchedDragImage(img, newSize, backingScale);
      CGFloat relX = oldFrame.size.width > 0 ? fmin(1.0, fmax(0.0, (mousePt.x - oldFrame.origin.x) / oldFrame.size.width)) : 0.5;
      CGFloat relY = oldFrame.size.height > 0 ? fmin(1.0, fmax(0.0, (mousePt.y - oldFrame.origin.y) / oldFrame.size.height)) : 0.5;
      NSRect newFrame = NSMakeRect(
          round(mousePt.x - relX * targetW),
          round(mousePt.y - relY * targetH),
          targetW,
          targetH);
      [item setDraggingFrame:newFrame contents:fixed];
    }
  }

  return gSXOrigWebContentsBeginDrag(self, _cmd, items, event, source);
}

static BOOL SXSafeMSVCheckEntitlement(id self,
                                      SEL _cmd,
                                      NSString *entitlement,
                                      NSString *group,
                                      BOOL shouldLog) {
  if (entitlement.length == 0) {
    return NO;
  }
  SecTaskRef task = SecTaskCreateFromSelf(kCFAllocatorDefault);
  if (!task) {
    return NO;
  }
  BOOL entitled = NO;
  CFErrorRef error = NULL;
  if (group.length > 0) {
    CFTypeRef value =
        SecTaskCopyValueForEntitlement(task, (__bridge CFStringRef)group, &error);
    if (value) {
      if (CFGetTypeID(value) == CFArrayGetTypeID()) {
        entitled = [(__bridge NSArray *)value containsObject:entitlement];
      }
      CFRelease(value);
    }
  } else {
    CFTypeRef value =
        SecTaskCopyValueForEntitlement(task, (__bridge CFStringRef)entitlement, &error);
    if (value) {
      if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
        entitled = CFBooleanGetValue((CFBooleanRef)value) ? YES : NO;
      }
      CFRelease(value);
    }
  }
  if (error) {
    // Release exactly once (macOS MediaServices double-releases error when non-NULL).
    CFRelease(error);
  }
  CFRelease(task);
  return entitled;
}

static void SXInstallMediaServicesEntitlementCrashGuard(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    // macOS MediaServices +[MSVEntitlementUtilities _checkBooleanEntitlement:task:] and
    // _checkArrayEntitlement:group:task: double-release the CFErrorRef returned by
    // SecTaskCopyValueForEntitlement (ARC __bridge_transfer + manual CFRelease), causing
    // SIGSEGV in -[_EntitlementCheckResult .cxx_destruct] on MediaRemote artwork threads.
    Class cls = NSClassFromString(@"MSVEntitlementUtilities");
    if (!cls) {
      dlopen("/System/Library/PrivateFrameworks/MediaServices.framework/MediaServices",
             RTLD_LAZY | RTLD_LOCAL);
      cls = NSClassFromString(@"MSVEntitlementUtilities");
    }
    if (!cls) return;
    SEL sel = NSSelectorFromString(@"_checkEntitlement:inGroup:shouldLogForMissingEntitlement:");
    Method m = class_getClassMethod(cls, sel);
    if (m) {
      method_setImplementation(m, (IMP)SXSafeMSVCheckEntitlement);
    }
  });
}

static void (*gSXOrigNowPlayingSetThumbnail)(id, SEL, NSImage *) = NULL;

static BOOL SXIsChromiumDefaultLogoImage(NSImage *image) {
  if (!image) return NO;
  NSRect rect = NSMakeRect(0, 0, image.size.width, image.size.height);
  CGImageRef cg = [image CGImageForProposedRect:&rect context:nil hints:nil];
  if (!cg) return NO;
  size_t w = CGImageGetWidth(cg);
  size_t h = CGImageGetHeight(cg);
  if (w != h || w < 64 || w > 512) return NO;

  size_t bpr = w * 4;
  std::vector<uint8_t> buf(bpr * h, 0);
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef ctx = CGBitmapContextCreate(
      buf.data(), w, h, 8, bpr, cs,
      (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
  CGColorSpaceRelease(cs);
  if (!ctx) return NO;
  CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), cg);
  CGContextRelease(ctx);

  // Fast exact match for Chromium's 256x256 product logo bitmap.
  if (w == 256) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(buf.data(), (CC_LONG)buf.size(), digest);
    static const unsigned char kChromiumLogo256SHA256[CC_SHA256_DIGEST_LENGTH] = {
        0x5e, 0xd9, 0x35, 0x73, 0xe8, 0x1f, 0x43, 0x00,
        0x3f, 0x84, 0xf8, 0x6d, 0x43, 0x37, 0x7e, 0x16,
        0xa0, 0x58, 0x51, 0xe4, 0x0f, 0x1d, 0x8f, 0x40,
        0x73, 0x3f, 0x67, 0x26, 0x6e, 0xc0, 0x4a, 0x1d,
    };
    if (memcmp(digest, kChromiumLogo256SHA256, CC_SHA256_DIGEST_LENGTH) == 0) {
      return YES;
    }
  }

  // Structural fallback for other Chromium versions/scales (circular 3-tone blue logo with white inner ring).
  auto px = [&](size_t x, size_t y, uint8_t &r, uint8_t &g, uint8_t &b, uint8_t &a) {
    size_t idx = (y * w + x) * 4;
    r = buf[idx]; g = buf[idx + 1]; b = buf[idx + 2]; a = buf[idx + 3];
  };
  auto isTransparent = [&](size_t x, size_t y) {
    uint8_t r, g, b, a; px(x, y, r, g, b, a); return a == 0;
  };
  auto isWhite = [&](size_t x, size_t y) {
    uint8_t r, g, b, a; px(x, y, r, g, b, a);
    return a > 240 && r > 240 && g > 240 && b > 240;
  };
  auto isChromiumBlue = [&](size_t x, size_t y) {
    uint8_t r, g, b, a; px(x, y, r, g, b, a);
    return a > 240 && b > 180 && b > r + 40;
  };

  if (!isTransparent(0, 0) || !isTransparent(w - 1, 0) ||
      !isTransparent(0, h - 1) || !isTransparent(w - 1, h - 1)) {
    return NO;
  }
  size_t cx = w / 2, cy = h / 2;
  if (!isChromiumBlue(cx, cy)) return NO;
  size_t rWhite = (w * 23) / 100;
  if (!isWhite(cx, cy - rWhite) || !isWhite(cx, cy + rWhite) ||
      !isWhite(cx - rWhite, cy) || !isWhite(cx + rWhite, cy)) {
    return NO;
  }
  size_t rOuter = (w * 38) / 100;
  return isChromiumBlue(cx, cy - rOuter) &&
         isChromiumBlue(cx - rOuter, cy) &&
         isChromiumBlue(cx + rOuter, cy);
}

static NSImage *SXSafariumNowPlayingAppIcon(void) {
  static NSImage *cachedIcon = nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSImage *appIcon = [NSApp applicationIconImage];
    if (!appIcon) return;
    NSSize outSize = NSMakeSize(512, 512);
    cachedIcon = [NSImage imageWithSize:outSize
                                flipped:NO
                         drawingHandler:^BOOL(NSRect dstRect) {
                           [[NSColor whiteColor] setFill];
                           NSRectFill(dstRect);
                           // Strip .icns outer transparent padding & drop shadow (~10.5% per side)
                           // so the compass icon fills Now Playing / Live Activities cleanly.
                           NSSize srcSize = appIcon.size;
                           CGFloat insetX = srcSize.width * 0.105;
                           CGFloat insetY = srcSize.height * 0.105;
                           NSRect srcRect = NSMakeRect(insetX, insetY,
                                                       srcSize.width - insetX * 2.0,
                                                       srcSize.height - insetY * 2.0);
                           [appIcon drawInRect:dstRect
                                      fromRect:srcRect
                                     operation:NSCompositingOperationSourceOver
                                      fraction:1.0];
                           return YES;
                         }];
  });
  return cachedIcon;
}

static void SXNowPlayingSetThumbnail(id self, SEL _cmd, NSImage *image) {
  NSImage *effectiveImage = image;
  BOOL replaced = NO;
  if (SXIsChromiumDefaultLogoImage(image)) {
    NSImage *appIcon = SXSafariumNowPlayingAppIcon();
    if (appIcon) {
      effectiveImage = appIcon;
      replaced = YES;
    }
  }
  if (getenv("SAFARIUM_NOWPLAYING_DEBUG")) {
    fprintf(stderr,
            "[NowPlaying] setThumbnail: input=%.0fx%.0f replaced=%d output=%.0fx%.0f\n",
            image.size.width, image.size.height, replaced ? 1 : 0,
            effectiveImage.size.width, effectiveImage.size.height);
    fflush(stderr);
  }
  if (gSXOrigNowPlayingSetThumbnail) {
    gSXOrigNowPlayingSetThumbnail(self, _cmd, effectiveImage);
  }
}

static void SXInstallNowPlayingArtworkHook(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    Class cls = NSClassFromString(@"NowPlayingInfoCenterDelegateCocoa");
    if (!cls) return;
    SEL sel = @selector(setThumbnail:);
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return;
    gSXOrigNowPlayingSetThumbnail =
        (void (*)(id, SEL, NSImage *))method_setImplementation(m, (IMP)SXNowPlayingSetThumbnail);
  });
}

static void SXInstallWebContentsDragHook(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    Class cls = NSClassFromString(@"WebContentsViewCocoa");
    if (!cls) return;
    SEL sel = @selector(beginDraggingSessionWithItems:event:source:);
    Method m = class_getInstanceMethod(cls, sel);
    if (!m) return;
    IMP hook = (IMP)SXWebContentsBeginDraggingSession;
    IMP inherited = method_getImplementation(m);
    if (class_addMethod(cls, sel, hook, method_getTypeEncoding(m))) {
      gSXOrigWebContentsBeginDrag = (id (*)(id, SEL, NSArray<NSDraggingItem *> *, NSEvent *, id<NSDraggingSource>))inherited;
    } else {
      gSXOrigWebContentsBeginDrag = (id (*)(id, SEL, NSArray<NSDraggingItem *> *, NSEvent *, id<NSDraggingSource>))method_setImplementation(m, hook);
    }
  });
}

static void SXInstallRenderWidgetVisibilityHook(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    Class cls = NSClassFromString(@"RenderWidgetHostViewCocoa");
    if (!cls) return;
    // Override on RenderWidgetHostViewCocoa only (never swap NSView's own implementation).
    {
      SEL sel = @selector(processedOverscroll:);
      Method m = class_getInstanceMethod(cls, sel);
      if (m) {
        IMP hook = (IMP)SXRWHVProcessedOverscroll;
        IMP inherited = method_getImplementation(m);
        if (class_addMethod(cls, sel, hook, method_getTypeEncoding(m))) {
          gSXOrigRWHVProcessedOverscroll = (void (*)(id, SEL, const void *))inherited;
        } else {
          gSXOrigRWHVProcessedOverscroll = (void (*)(id, SEL, const void *))method_setImplementation(m, hook);
        }
      }
    }
    {
      SEL sel = @selector(setHidden:);
      Method m = class_getInstanceMethod(cls, sel);
      if (m) {
        IMP hook = (IMP)SXRWHVSetHidden;
        IMP inherited = method_getImplementation(m);
        if (class_addMethod(cls, sel, hook, method_getTypeEncoding(m))) {
          gSXOrigRWHVSetHidden = (void (*)(id, SEL, BOOL))inherited;
        } else {
          gSXOrigRWHVSetHidden = (void (*)(id, SEL, BOOL))method_setImplementation(m, hook);
        }
      }
    }
    {
      SEL sel = @selector(removeFromSuperview);
      Method m = class_getInstanceMethod(cls, sel);
      if (m) {
        IMP hook = (IMP)SXRWHVRemoveFromSuperview;
        IMP inherited = method_getImplementation(m);
        if (class_addMethod(cls, sel, hook, method_getTypeEncoding(m))) {
          gSXOrigRWHVRemoveFromSuperview = (void (*)(id, SEL))inherited;
        } else {
          gSXOrigRWHVRemoveFromSuperview = (void (*)(id, SEL))method_setImplementation(m, hook);
        }
      }
    }
    // Keep SafariShell's exact NativePullToRefreshController and SwipeNavigationController
    // in control so no duplicate CEF overlay classes interfere.
    setenv("SAFARIUM_SHELL_OWNS_SWIPE", "1", 1);
    if (Class ptrCls = NSClassFromString(@"SXCEFPullToRefreshOverlay")) {
      IMP noop3 = imp_implementationWithBlock(^(id _s, CGFloat _y, BOOL _d, void *_r) {});
      IMP noop1 = imp_implementationWithBlock(^(id _s, void *_r) {});
      if (Method m1 = class_getInstanceMethod(ptrCls, @selector(updateOverscrollY:directTouch:rwhv:))) {
        method_setImplementation(m1, noop3);
      }
      if (Method m2 = class_getInstanceMethod(ptrCls, @selector(handleDirectTouchEndedForRwhv:))) {
        method_setImplementation(m2, noop1);
      }
    }
    {
      struct { SEL sel; IMP hook; void (**orig)(id, SEL, NSEvent *); } mouseHooks[] = {
        { @selector(mouseDown:), (IMP)SXRWHVMouseDown, &gSXOrigRWHVMouseDown },
        { @selector(mouseDragged:), (IMP)SXRWHVMouseDragged, &gSXOrigRWHVMouseDragged },
        { @selector(mouseUp:), (IMP)SXRWHVMouseUp, &gSXOrigRWHVMouseUp },
        { @selector(mouseMoved:), (IMP)SXRWHVMouseMoved, &gSXOrigRWHVMouseMoved },
        { @selector(mouseEntered:), (IMP)SXRWHVMouseEntered, &gSXOrigRWHVMouseEntered },
        { @selector(mouseExited:), (IMP)SXRWHVMouseExited, &gSXOrigRWHVMouseExited },
        { @selector(cursorUpdate:), (IMP)SXRWHVCursorUpdate, &gSXOrigRWHVCursorUpdate },
      };
      for (size_t i = 0; i < sizeof(mouseHooks) / sizeof(mouseHooks[0]); i++) {
        Method m = class_getInstanceMethod(cls, mouseHooks[i].sel);
        if (!m) continue;
        IMP inherited = method_getImplementation(m);
        if (class_addMethod(cls, mouseHooks[i].sel, mouseHooks[i].hook, method_getTypeEncoding(m))) {
          *(mouseHooks[i].orig) = (void (*)(id, SEL, NSEvent *))inherited;
        } else {
          *(mouseHooks[i].orig) = (void (*)(id, SEL, NSEvent *))method_setImplementation(m, mouseHooks[i].hook);
        }
      }
    }
  });
}

#pragma mark - SXBrowserTab

static dispatch_queue_t SXPreviewSnapshotDecodeQueue(void) {
  static dispatch_queue_t queue = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
    queue = dispatch_queue_create("com.safarium.previewSnapshotDecode", attr);
  });
  return queue;
}

static NSImage * _Nullable SXDecodeDownscaledPreviewImage(NSData *jpegData,
                                                          NSSize logicalSize) {
  if (!jpegData || jpegData.length == 0) {
    return nil;
  }
  CGImageSourceRef source =
      CGImageSourceCreateWithData((__bridge CFDataRef)jpegData, NULL);
  if (!source) {
    return nil;
  }
  // Downscale to <=1280px max dimension and force eager off-main-thread decompression
  // so Tab Overview frame 0 has zero JPEG decode stall and uses ~4-6x less RAM/VRAM.
  NSDictionary *thumbOpts = @{
    (__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways : @YES,
    (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize : @(1280),
    (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform : @YES,
    (__bridge NSString *)kCGImageSourceShouldCacheImmediately : @YES,
  };
  CGImageRef cgImg = CGImageSourceCreateThumbnailAtIndex(
      source, 0, (__bridge CFDictionaryRef)thumbOpts);
  CFRelease(source);
  if (!cgImg) {
    return nil;
  }
  // Always preserve the bitmap's true pixel aspect ratio so a background tab resized before
  // snapshot capture never gets stretched in Tab Overview.
  size_t pxW = CGImageGetWidth(cgImg);
  size_t pxH = CGImageGetHeight(cgImg);
  NSSize pointSize;
  if (logicalSize.width >= 2.0 && pxW > 0 && pxH > 0) {
    pointSize = NSMakeSize(logicalSize.width, round(logicalSize.width * ((double)pxH / (double)pxW)));
  } else {
    pointSize = NSMakeSize(pxW, pxH);
  }
  NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:cgImg];
  CGImageRelease(cgImg);
  if (!rep) {
    return nil;
  }
  NSImage *image = [[NSImage alloc] initWithSize:pointSize];
  [image addRepresentation:rep];
  return image;
}

static NSImage * _Nullable SXCreateDownscaledPreviewFromCGImage(CGImageRef full,
                                                                NSSize logicalSize) {
  if (!full) return nil;
  size_t srcW = CGImageGetWidth(full), srcH = CGImageGetHeight(full);
  if (srcW == 0 || srcH == 0) return nil;
  size_t maxDim = 1280;
  double scale = 1.0;
  size_t larger = srcW > srcH ? srcW : srcH;
  if (larger > maxDim) {
    scale = (double)maxDim / (double)larger;
  }
  size_t dstW = (size_t)fmax(1.0, round((double)srcW * scale));
  size_t dstH = (size_t)fmax(1.0, round((double)srcH * scale));
  CGColorSpaceRef cs = CGImageGetColorSpace(full);
  CGColorSpaceRef space = cs ? (CGColorSpaceRef)CFRetain(cs) : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(NULL, dstW, dstH, 8, dstW * 4, space,
                                           kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  if (!ctx && space) {
    CGColorSpaceRelease(space);
    space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    ctx = CGBitmapContextCreate(NULL, dstW, dstH, 8, dstW * 4, space,
                                kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  }
  if (space) CGColorSpaceRelease(space);
  if (!ctx) return nil;
  CGContextSetInterpolationQuality(ctx, kCGInterpolationMedium);
  CGContextDrawImage(ctx, CGRectMake(0, 0, dstW, dstH), full);
  CGImageRef thumb = CGBitmapContextCreateImage(ctx);
  CGContextRelease(ctx);
  if (!thumb) return nil;
  NSSize pointSize = (logicalSize.width >= 2.0 && srcW > 0 && srcH > 0)
                         ? NSMakeSize(logicalSize.width, round(logicalSize.width * ((double)srcH / (double)srcW)))
                         : NSMakeSize(dstW, dstH);
  NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:thumb];
  CGImageRelease(thumb);
  if (!rep) return nil;
  NSImage *image = [[NSImage alloc] initWithSize:pointSize];
  [image addRepresentation:rep];
  return image;
}

CefRefPtr<CefDictionaryValue> SXBuildPrivacyExtraInfoDictionary(bool isPrivate) {
  auto policySnap = sx::privacy::SXPrivacyEngine::Shared().Snapshot();
  CefRefPtr<CefDictionaryValue> extraInfo = CefDictionaryValue::Create();
  extraInfo->SetBool("sx_privacy_is_private", isPrivate);
  extraInfo->SetBool("sx_privacy_fp_enabled", policySnap->advanced_fingerprint);
  extraInfo->SetInt("sx_privacy_fp_scope", policySnap->advanced_fingerprint_scope);
  extraInfo->SetBool("sx_privacy_gpc_enabled", policySnap->global_privacy_control);
  extraInfo->SetInt("sx_privacy_level", policySnap->protection_level);
  extraInfo->SetInt("sx_privacy_cb_default", policySnap->content_blockers_default);
  extraInfo->SetInt("sx_privacy_mic_default", policySnap->microphone_default);
  extraInfo->SetInt("sx_privacy_cam_default", policySnap->camera_default);
  std::string salt = isPrivate
                         ? sx::privacy::SXPrivacyEngine::Shared().IncognitoSessionSalt()
                         : sx::privacy::SXPrivacyEngine::Shared().NormalSessionSalt();
  extraInfo->SetString("sx_privacy_session_salt", salt);
  auto setHostList = [&](const char* key, const std::unordered_set<std::string>& hosts) {
    CefRefPtr<CefListValue> list = CefListValue::Create();
    size_t idx = 0;
    for (const auto& h : hosts) {
      list->SetString(idx++, h);
    }
    extraInfo->SetList(key, list);
  };
  setHostList("sx_privacy_disabled_hosts", policySnap->content_blockers_disabled_hosts);
  setHostList("sx_privacy_enabled_hosts", policySnap->content_blockers_enabled_hosts);
  setHostList("sx_privacy_mic_allowed_hosts", policySnap->microphone_allowed_hosts);
  setHostList("sx_privacy_cam_allowed_hosts", policySnap->camera_allowed_hosts);
  return extraInfo;
}

CefRefPtr<CefDictionaryValue> SXBuildPrivacyConfigUpdateDictionary(bool isPrivate) {
  auto snap = sx::privacy::SXPrivacyEngine::Shared().Snapshot();
  CefRefPtr<CefDictionaryValue> cfg = CefDictionaryValue::Create();
  cfg->SetBool("is_private", isPrivate);
  cfg->SetBool("fp_enabled", snap->advanced_fingerprint);
  cfg->SetInt("fp_scope", snap->advanced_fingerprint_scope);
  cfg->SetBool("gpc_enabled", snap->global_privacy_control);
  cfg->SetInt("level", snap->protection_level);
  cfg->SetInt("cb_default", snap->content_blockers_default);
  cfg->SetInt("mic_default", snap->microphone_default);
  cfg->SetInt("cam_default", snap->camera_default);
  std::string salt = isPrivate
                         ? sx::privacy::SXPrivacyEngine::Shared().IncognitoSessionSalt()
                         : sx::privacy::SXPrivacyEngine::Shared().NormalSessionSalt();
  cfg->SetString("session_salt", salt);
  auto setHostList = [&](const char* key, const std::unordered_set<std::string>& hosts) {
    CefRefPtr<CefListValue> list = CefListValue::Create();
    size_t idx = 0;
    for (const auto& h : hosts) {
      list->SetString(idx++, h);
    }
    cfg->SetList(key, list);
  };
  setHostList("disabled_hosts", snap->content_blockers_disabled_hosts);
  setHostList("enabled_hosts", snap->content_blockers_enabled_hosts);
  setHostList("mic_allowed_hosts", snap->microphone_allowed_hosts);
  setHostList("cam_allowed_hosts", snap->camera_allowed_hosts);
  return cfg;
}

static void SXDisableChromiumAutofillInContext(CefRefPtr<CefRequestContext> ctx) {
  if (!ctx) return;
  auto setFalse = [&](const char *name) {
    CefRefPtr<CefValue> v = CefValue::Create();
    v->SetBool(false);
    CefString err;
    ctx->SetPreference(name, v, err);
  };
  // Disable all built-in Chromium password, address, payment, AI, and autocomplete autofill
  // so no browser autofill popups appear and third-party password managers (e.g. Bitwarden) are unaffected.
  setFalse("credentials_enable_service");
  setFalse("credentials_enable_autosignin");
  setFalse("profile.password_manager_enabled");
  setFalse("profile.password_manager_leak_detection");
  setFalse("autofill.enabled");
  setFalse("autofill.profile_enabled");
  setFalse("autofill.credit_card_enabled");
  setFalse("autofill.credit_card_fido_auth_enabled");
  setFalse("autofill.bnpl_enabled");
  setFalse("autofill.email_verification_enabled");
  setFalse("autofill.wallet_import_enabled");
  setFalse("autofill.payment_card_benefits");
  setFalse("autofill.payment_cvc_storage");
  setFalse("autofill.autofill_ai.identity_entities_enabled");
  setFalse("autofill.autofill_ai.shopping_entities_enabled");
  setFalse("autofill.autofill_ai.travel_entities_enabled");
  setFalse("autofill.gmail_otp_filling.enabled");
  setFalse("autofill.at_memory.double_ctrl_trigger_enabled");
  setFalse("payments.can_make_payment_enabled");
}

static void SXApplyPrivacySnapshotToContext(
    CefRefPtr<CefRequestContext> ctx,
    const std::shared_ptr<const sx::privacy::PolicySnapshot>& snap,
    bool isIncognito = false) {
  if (!ctx || !snap) return;
  auto setBoolPref = [&](const char *name, bool val) {
    CefRefPtr<CefValue> v = CefValue::Create();
    v->SetBool(val);
    CefString err;
    ctx->SetPreference(name, v, err);
  };
  auto setIntPref = [&](const char *name, int val) {
    CefRefPtr<CefValue> v = CefValue::Create();
    v->SetInt(val);
    CefString err;
    ctx->SetPreference(name, v, err);
  };
  auto setStrPref = [&](const char *name, const char *val) {
    CefRefPtr<CefValue> v = CefValue::Create();
    v->SetString(val);
    CefString err;
    ctx->SetPreference(name, v, err);
  };

  setBoolPref("enable_do_not_track", false);
  setIntPref("profile.default_content_setting_values.cookies", snap->block_all_cookies ? 2 : 1);
  setIntPref("profile.cookie_controls_mode", snap->prevent_cross_site_tracking ? 1 : 0);
  setBoolPref("privacy_sandbox.m1.topics_enabled", false);
  setBoolPref("privacy_sandbox.m1.fledge_enabled", false);
  setBoolPref("privacy_sandbox.m1.ad_measurement_enabled", false);
  SXDisableChromiumAutofillInContext(ctx);
  // Strictly block network prediction in Private Browsing (2 = NETWORK_PREDICTION_NEVER);
  // allow Speculation Rules prefetch/prerender and preconnect in standard profiles (0 = ALWAYS).
  setIntPref("net.network_prediction_options", isIncognito ? 2 : 0);
  setStrPref("webrtc.ip_handling_policy",
             snap->webrtc_ip_protection ? "default_public_interface_only" : "default");
}

static void SXApplyPreferencesDictionaryToContext(
    CefRefPtr<CefRequestContext> ctx,
    NSDictionary<NSString *, id> * _Nullable prefsCopy,
    bool isIncognito = false) {
  if (!ctx) return;
  auto snap = sx::privacy::SXPrivacyEngine::Shared().Snapshot();
  SXApplyPrivacySnapshotToContext(ctx, snap, isIncognito);
  if (!prefsCopy.count) return;

  auto setBool = [&](const char *name, NSString *key) {
    NSNumber *num = prefsCopy[key];
    if (![num isKindOfClass:[NSNumber class]]) return;
    CefRefPtr<CefValue> v = CefValue::Create();
    v->SetBool(num.boolValue ? true : false);
    CefString err;
    ctx->SetPreference(name, v, err);
  };
  auto setInt = [&](const char *name, int val) {
    CefRefPtr<CefValue> v = CefValue::Create();
    v->SetInt(val);
    CefString err;
    ctx->SetPreference(name, v, err);
  };
  auto setString = [&](const char *name, NSString *str) {
    if (![str isKindOfClass:[NSString class]] || str.length == 0) return;
    CefRefPtr<CefValue> v = CefValue::Create();
    v->SetString(CefString(str.UTF8String));
    CefString err;
    ctx->SetPreference(name, v, err);
  };

  setBool("safebrowsing.enabled", @"warnFraudulent");
  setBool("enable_do_not_track", @"preventCrossSiteTracking");
  setBool("webkit.webprefs.javascript_enabled", @"enableJavaScript");
  setBool("download.prompt_for_download", @"askForEachDownload");
  setBool("extensions.ui.developer_mode", @"allowUnsignedExtensions");
  // Keep all built-in Chromium autofill managers disabled regardless of stored shell preferences.
  SXDisableChromiumAutofillInContext(ctx);

  if ([prefsCopy[@"enableJavaScript"] isKindOfClass:[NSNumber class]]) {
    BOOL jsOn = [prefsCopy[@"enableJavaScript"] boolValue];
    setInt("profile.default_content_setting_values.javascript", jsOn ? 1 : 2);
  }
  if ([prefsCopy[@"blockAllCookies"] isKindOfClass:[NSNumber class]]) {
    BOOL blockAll = [prefsCopy[@"blockAllCookies"] boolValue];
    setInt("profile.default_content_setting_values.cookies", blockAll ? 2 : 1);
  }
  if ([prefsCopy[@"preventCrossSiteTracking"] isKindOfClass:[NSNumber class]]) {
    BOOL prevent3P = [prefsCopy[@"preventCrossSiteTracking"] boolValue];
    setInt("profile.cookie_controls_mode", prevent3P ? 1 : 0);
  }
  if ([prefsCopy[@"minimumFontSize"] isKindOfClass:[NSNumber class]]) {
    setInt("webkit.webprefs.minimum_font_size", [prefsCopy[@"minimumFontSize"] intValue]);
  }
  setString("webkit.webprefs.default_encoding", prefsCopy[@"defaultEncoding"]);
  setString("download.default_directory", prefsCopy[@"downloadDirectory"]);

  if ([prefsCopy[@"webrtcIPProtection"] isKindOfClass:[NSNumber class]]) {
    BOOL webrtcOn = [prefsCopy[@"webrtcIPProtection"] boolValue];
    setString("webrtc.ip_handling_policy",
              webrtcOn ? @"default_public_interface_only" : @"default");
  }
}

@interface SXEngineRuntime (SXIncognitoInternal)
- (CefRefPtr<CefRequestContext>)sharedIncognitoRequestContext;
- (nullable NSDictionary<NSString *, id> *)cachedPreferencesCopy;
- (BOOL)isReadyToCreateTabBrowsers;
- (void)notifyNavigationBurst;
- (void)noteScrollInteractionActiveChanged:(BOOL)active;
- (void)notePinchInteractionActiveChanged:(BOOL)active;
@end

@interface SXBrowserTab () {
  NSInteger _forceLookUpToken;
  BOOL _forceLookUpHitTestPending;  // the word/link hit test for the current press has not answered yet
  SXForceTouchLookUpDelegate *_forceLookUpDelegate;
  id _forceLookUpReveal;
  id _pendingForceLookUpReveal;
  NSRect _pendingForceLookUpRect;
  BOOL _pendingForceLookUpHasRect;
  BOOL _forceLookUpSuppressingMouse;
  BOOL _forceLookUpSwallowNextMouseUp;
  SXLookUpHighlightView *_forceLookUpHighlight;
  CefRefPtr<SXBrowserClient> _client;
  CefRefPtr<CefBrowser> _browser;
  CefRefPtr<CefBrowser> _devToolsFrontendBrowser;  // the DevTools page, for pushing dock state into its tab bar
  BOOL _applyingDockedDevToolsFrame;                 // our own setFrame: on the docked DevTools window is in progress
  CFTimeInterval _devToolsCorrectionWindowStart;     // rate limit for snapping a moved DevTools window back
  NSInteger _devToolsCorrectionCount;
  CefRefPtr<CefBrowser> _authPopupBrowser;
  CefRefPtr<CefClient> _authPopupClient;
  NSWindow *_authPopupWindow;
  NSSize _requestedAuthPopupSize;
  CFAbsoluteTime _lastAppleSignInIntentTime;
  BOOL _browserCreationRequested;
  BOOL _isClosed;
  BOOL _closeNotified;
  BOOL _incognito;
  BOOL _tabActiveState;
  BOOL _liveOverviewMirrorActive;
  BOOL _liveOverviewMirrorUnhidHost;
  BOOL _hasEverBeenActivated;
  BOOL _autoMutedForBackgroundLoad;
  NSMutableSet<NSString *> *_audibleFrameIDs;  // frames reporting a media element playing sound
  BOOL _mainFrameLoading;
  BOOL _pendingMainFrameNavigation;
  BOOL _scrollInteractionActive;
  BOOL _pinchInteractionActive;
  CGFloat _visualPageX;
  NSColor *_prePinchColor;
  NSColor *_projectedColor;
  CALayer *_pinchImage;
  CGPoint _pinchOrigin;
  BOOL _pinchCanPreview;
  BOOL _pendingOriginThemeReset;
  BOOL _pendingPageBackgroundReset;
  void (^_pendingFreezeStartAction)(void);
  NSString *_lastPrewarmedOrigin;
  CFTimeInterval _lastPrewarmedAt;
  dispatch_source_t _previewSnapshotTimer;
  BOOL _previewCaptureInFlight;
  CFTimeInterval _lastPreviewCaptureTime;
  NSMutableArray *_previewPiggybacks; // top-edge colour readbacks waiting for the next copy
  BOOL _pointerDownCaptureArmed;      // the capture being started is refreshSnapshotForPointerDown's
  CFTimeInterval _lastRouteChangeAt;  // last URL commit that changed the route (SPA or full load)
  NSUInteger _previewCaptureGeneration;
  // Navigation freeze frame (see "Navigation freeze frame" below).
  NSUInteger _freezeGeneration;
  id _freezeImage;                // CGImageRef of the page as it was on screen when the navigation started
  NSColor *_freezeCoverColor;     // departing page's background: covers a commit that beat the capture
  CGFloat _freezeImageScale;
  SXFreezeFrameView *_freezeOverlay;
  NSMutableArray<dispatch_block_t> *_heldChromeUpdates;
  CFTimeInterval _tabHiddenAt;  // toolbar colour updates held while frozen
  NSTimer *_freezeTimer;
  CFTimeInterval _freezeRequestedAt;
  CFTimeInterval _freezeCapturedAt;
  NSUInteger _freezeCommittedGeneration;
  NSUInteger _freezeIncomingGeneration;  // generation whose new document is known to be arriving
  BOOL _freezeIsTabShow;                 // YES when _freezeOverlay is covering a tab re-show
  NSUInteger _bfcacheBarrierGeneration;  // generation currently awaiting a CopyFromSurface Viz barrier
  BOOL _suppressColorSampleDuringTabShow;
  BOOL _deferredColorSampleAfterFreeze;  // defer top-edge screenshot capture while tab-show overlay awaits Viz
  BOOL _standbyDirtyFromScroll;          // scroll input arrived since _standbyImage was captured (async scrollY may still be in flight)
  NSString *_browserCreatedURLString;    // initial URL already passed to CefBrowserHost::CreateBrowser
  // Standing full-resolution copy of the active page, refreshed by the periodic preview captures. Used when the
  // view swap comes before a fresh copy exists (back/forward-cache restores swap within ~1 ms of the request).
  id _standbyImage;
  CGFloat _standbyScale;
  CFTimeInterval _standbyCapturedAt;
  CGFloat _standbyScrollY;
  NSInteger _standbyEntryID;
  BOOL _hasRendererScaleTelemetry;
  BOOL _layoutMetricsQueryInFlight;
}

@property (nonatomic, weak) SXEngineRuntime *runtime;
@property (nonatomic, strong, nullable) NSURL *pendingURL;
@property (nonatomic, copy, nullable) NSString *explicitExtensionPageURL;
@property (nonatomic, strong) SXBrowserHostView *hostView;
@property (nonatomic, readwrite, strong) NSView *authPopupContainerView;
@property (nonatomic, readwrite, strong, nullable) NSURL *activeAuthPopupURL;
@property (nonatomic, strong) SXTopEdgeColorSampler *colorSampler;
@property (nonatomic, readwrite) CGFloat currentOvershootScale;
@property (nonatomic, assign) NSUInteger overshootGeneration;
@property (nonatomic, assign) BOOL overshootReturning;
@property (nonatomic, assign) NSPoint overshootAnchor;
@property (nonatomic, assign) BOOL hasOvershootAnchor;
@property (nonatomic, weak, nullable) CALayer *overshootTargetLayer;
@property (nonatomic, assign) BOOL overshootModifiedMasksToBounds;
@property (nonatomic, assign) BOOL overshootSavedMasksToBounds;

@property (nonatomic, readwrite, copy) NSString *tabIdentifier;
@property (nonatomic, readwrite, strong, nullable) NSURL *currentURL;
@property (nonatomic, readwrite, copy) NSString *title;
@property (nonatomic, readwrite, getter=isLoading) BOOL loading;
@property (nonatomic, readwrite) double estimatedProgress;
@property (nonatomic, readwrite) BOOL canGoBack;
@property (nonatomic, readwrite) BOOL canGoForward;
@property (nonatomic, readwrite, strong, nullable) NSImage *favicon;
@property (nonatomic, readwrite) SXConnectionSecurityState connectionSecurityState;
@property (nonatomic, readwrite, copy, nullable) NSString *connectionSecurityHost;
@property (nonatomic, assign) NSUInteger faviconGeneration;
@property (nonatomic, readwrite) CGFloat scrollY;
@property (nonatomic, readwrite) CGFloat contentHeight;
@property (nonatomic, readwrite) CGFloat viewportHeight;
@property (nonatomic, readwrite) BOOL canInnerScrollUp;
@property (nonatomic, readwrite) BOOL canInnerScrollDown;
@property (nonatomic, readwrite) BOOL canScrollLeft;
@property (nonatomic, readwrite) BOOL canScrollRight;
@property (nonatomic, readwrite) BOOL pageConsumesPinchZoom;
@property (nonatomic, readwrite) CGFloat pageScale;
@property (nonatomic, readwrite) CGFloat overscrollY;
@property (nonatomic, readwrite, getter=isPullToRefreshArmed) BOOL pullToRefreshArmed;
@property (nonatomic, readwrite, strong, nullable) NSImage *cachedSnapshot;
@property (nonatomic, readwrite) NSInteger currentNavigationEntryID;
@property (nonatomic, readwrite) NSInteger previousNavigationEntryID;
@property (nonatomic, readwrite) NSInteger nextNavigationEntryID;
@property (nonatomic, readwrite, copy) NSArray<NSNumber *> *validNavigationEntryIDs;
@property (nonatomic, readwrite, strong, nullable) NSColor *pageBackgroundColor;
@property (nonatomic, readwrite, strong, nullable) NSColor *lastSampledTopEdgeColor;
@property (nonatomic, readwrite, strong, nullable) NSColor *fixedHeaderColor;
@property (nonatomic, assign) CFTimeInterval domFixedHeaderChangedAt;
@property (nonatomic) BOOL viewportOverlay;
@property (nonatomic, strong, nullable) NSColor *domFixedHeaderColor;
/// Solid colour of the content under the toolbar seam per the renderer's DOM probe (nil = not a flat colour).
@property (nonatomic, strong, nullable) NSColor *domEdgeColor;
@property (nonatomic, assign) CFTimeInterval domEdgeChangedAt;
/// Set when a pixel sample contradicted the DOM edge colour on this document: only pixels count until it navigates.
@property (nonatomic, assign) BOOL domEdgeUntrusted;
/// DOM edge colours (packed 8-bit RGB) a pixel sample has confirmed on this document; reset on navigation.
@property (nonatomic, strong) NSMutableSet<NSNumber *> *domEdgeConfirmedKeys;
@property (nonatomic, strong, nullable) dispatch_source_t scrollSnapshotTimer;
@property (nonatomic, assign) CGFloat lastSnapshotScrollY;
@property (nonatomic, assign) NSInteger lastSnapshotEntryID;
@property (nonatomic, strong, nullable) NSWindow *devToolsWindow;
@property (nonatomic, strong, nullable) id<NSWindowDelegate> devToolsWindowDelegate;
@property (nonatomic, assign) SXDevToolsDockMode devToolsDockMode;
@property (nonatomic, assign) NSWindowStyleMask originalDevToolsStyleMask;
@property (nonatomic, strong, nullable) NSTitlebarAccessoryViewController *devToolsTitlebarAccessory;
@property (nonatomic, weak, nullable) NSWindow *observedHostWindow;
@property (nonatomic, strong, nullable) NSTimer *devToolsCaptureTimer;
@property (nonatomic, strong, nullable) id devToolsMouseMonitor;
@property (nonatomic, assign) double dragImgNaturalWidth;
@property (nonatomic, assign) double dragImgNaturalHeight;
@property (nonatomic, assign) double dragImgBoxWidth;
@property (nonatomic, assign) double dragImgBoxHeight;
@property (nonatomic, copy, nullable) NSString *dragImgObjectFit;
@property (nonatomic, assign) CFTimeInterval dragImgTimestamp;
@property (nonatomic, assign) BOOL suppressFreezeForActiveNavigation;
- (void)handleDevToolsCreatedWithWindow:(NSWindow *)devWindow;
- (void)syncDockedDevToolsWindowFrame;
- (void)noteDevToolsFrontendBrowser:(CefRefPtr<CefBrowser>)browser;
- (void)observeDevToolsHostWindow:(nullable NSWindow *)win;
- (void)pushDevToolsDockStateToFrontend;
- (void)handleDevToolsFrontendAction:(NSString *)action;

@end

namespace {

class SXDevToolsClient : public CefClient,
                         public CefLifeSpanHandler,
                         public CefLoadHandler,
                         public CefDisplayHandler {
 public:
  explicit SXDevToolsClient(SXBrowserTab *tab) : tab_(tab) {}

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }

  // The close and dock buttons the theme puts in the DevTools tab bar report clicks as "__sxdt:<action>".
  bool OnConsoleMessage(CefRefPtr<CefBrowser> browser,
                        cef_log_severity_t level,
                        const CefString& message,
                        const CefString& source,
                        int line) override {
    (void)browser;
    (void)level;
    (void)line;
    static const std::string kPrefix = "__sxdt:";
    const std::string text = message.ToString();
    if (text.rfind(kPrefix, 0) != 0 || source.ToString().rfind("devtools://", 0) != 0) return false;
    NSString *action = [NSString stringWithUTF8String:text.substr(kPrefix.size()).c_str()];
    SXBrowserTab *strongTab = tab_;
    if (strongTab && action.length > 0) {
      dispatch_async(dispatch_get_main_queue(), ^{
        [strongTab handleDevToolsFrontendAction:action];
      });
    }
    return true;
  }

  void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int httpStatusCode) override {
    (void)browser;
    (void)httpStatusCode;
    // Safari Web Inspector look (SXDevToolsTheme.h). The script is idempotent; the frontend can reload itself.
    if (frame && frame->IsMain() && frame->GetURL().ToString().rfind("devtools://", 0) == 0) {
      frame->ExecuteJavaScript(kSXDevToolsThemeJS, frame->GetURL(), 0);
      SXBrowserTab *strongTab = tab_;
      [strongTab noteDevToolsFrontendBrowser:browser];
      [strongTab pushDevToolsDockStateToFrontend];
    }
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    [[SXEngineRuntime sharedRuntime] noteBrowserCreated];
    if (!browser || !browser->GetHost()) return;
    NSView *devView = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
    SXBrowserTab *strongTab = tab_;
    if (devView && strongTab) {
      dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow *devWin = devView.window;
        if (devWin) {
          [strongTab handleDevToolsCreatedWithWindow:devWin];
        }
      });
    }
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
    (void)browser;
    [[SXEngineRuntime sharedRuntime] noteBrowserClosed];
    SXBrowserTab *strongTab = tab_;
    if (strongTab) {
      dispatch_async(dispatch_get_main_queue(), ^{
        [strongTab handleDevToolsClosed];
      });
    }
  }

 private:
  __weak SXBrowserTab *tab_;
  IMPLEMENT_REFCOUNTING(SXDevToolsClient);
};

class SXAuthPopupClient : public CefClient,
                          public CefLifeSpanHandler,
                          public CefDisplayHandler,
                          public CefLoadHandler {
 public:
  explicit SXAuthPopupClient(SXBrowserTab *tab)
      : tab_(tab), pending_parent_view_(tab ? tab.authPopupContainerView : nil) {}

  ~SXAuthPopupClient() override {
    if (pending_parent_view_) {
      NSView *v = pending_parent_view_;
      pending_parent_view_ = nil;
      if (!NSThread.isMainThread) {
        dispatch_async(dispatch_get_main_queue(), ^{ (void)v; });
      }
    }
  }

  void DetachTab() { tab_ = nil; }

  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                CefProcessId source_process,
                                CefRefPtr<CefProcessMessage> message) override {
    (void)browser;
    (void)frame;
    (void)source_process;
    if (!message) return false;
    if (message->GetName().ToString() == "sx.auth_event") {
      CefRefPtr<CefListValue> args = message->GetArgumentList();
      if (!args || args->GetSize() < 1) return true;
      std::string payload = args->GetString(0).ToString();
      NSString *jsonStr = [NSString stringWithUTF8String:payload.c_str()] ?: @"";
      SXBrowserTab *strongTab = tab_;
      if (strongTab) {
        dispatch_async(dispatch_get_main_queue(), ^{
          [strongTab handleAuthEventJSON:jsonStr];
        });
      }
      return true;
    }
    return false;
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    NSView *retainedParent = pending_parent_view_;
    pending_parent_view_ = nil;
    (void)retainedParent;
    [[SXEngineRuntime sharedRuntime] noteBrowserCreated];
    SXBrowserTab *strongTab = tab_;
    if (strongTab) {
      [strongTab handleAuthPopupBrowserCreated:browser];
    } else if (browser && browser->GetHost()) {
      NSView *cefView = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
      if (cefView && cefView.superview) {
        [cefView removeFromSuperview];
      }
      browser->GetHost()->SetFocus(false);
      browser->GetHost()->CloseBrowser(true);
    }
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
    (void)frame;
    (void)popup_id;
    (void)target_frame_name;
    (void)target_disposition;
    (void)user_gesture;
    (void)popupFeatures;
    (void)windowInfo;
    (void)client;
    (void)settings;
    (void)extra_info;
    (void)no_javascript_access;
    std::string urlStr = target_url.ToString();
    if (!urlStr.empty() && browser && browser->GetMainFrame()) {
      browser->GetMainFrame()->LoadURL(target_url);
    }
    return true;
  }

  bool DoClose(CefRefPtr<CefBrowser> browser) override {
    bool stillAttachedToWindow = false;
    if (browser && browser->GetHost()) {
      NSView *cefView = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
      if (cefView && cefView.superview) {
        [cefView removeFromSuperview];
      }
      stillAttachedToWindow = (cefView && cefView.window != nil);
    }
    return stillAttachedToWindow;
  }

  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    [[SXEngineRuntime sharedRuntime] noteBrowserClosed];
    SXBrowserTab *strongTab = tab_;
    if (strongTab) {
      dispatch_async(dispatch_get_main_queue(), ^{
        [strongTab handleAuthPopupClosed:browser];
      });
    }
  }

  void OnAddressChange(CefRefPtr<CefBrowser> browser,
                       CefRefPtr<CefFrame> frame,
                       const CefString& url) override {
    (void)browser;
    if (!frame || !frame->IsMain()) return;
    std::string u = url.ToString();
    NSString *nsStr = u.empty() ? @"" : [NSString stringWithUTF8String:u.c_str()];
    NSURL *nsURL = nsStr.length > 0 ? [NSURL URLWithString:nsStr] : nil;
    SXBrowserTab *strongTab = tab_;
    if (strongTab && nsURL) {
      dispatch_async(dispatch_get_main_queue(), ^{
        [strongTab handleAuthPopupURLChanged:nsURL];
      });
    }
  }

  void OnLoadStart(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   TransitionType transition_type) override {
    (void)browser;
    (void)transition_type;
    if (!frame || !frame->IsMain()) return;
    std::string u = frame->GetURL().ToString();
    if (u.rfind("chrome-error://", 0) == 0) return;
    if (suppress_next_load_start_clear_) {
      suppress_next_load_start_clear_ = false;
      return;
    }
    SXBrowserTab *strongTab = tab_;
    if (strongTab) {
      dispatch_async(dispatch_get_main_queue(), ^{
        [strongTab handleAuthPopupLoadStarted];
      });
    }
  }

  void OnLoadEnd(CefRefPtr<CefBrowser> browser,
                 CefRefPtr<CefFrame> frame,
                 int httpStatusCode) override {
    (void)browser;
    if (!frame) return;
    std::string u = frame->GetURL().ToString();
    if (httpStatusCode == 0 || u.rfind("chrome-error://", 0) == 0) {
      SXEraseChromiumErrorPageInFrame(frame);
    }
  }

  void OnLoadError(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   ErrorCode errorCode,
                   const CefString& errorText,
                   const CefString& failedUrl) override {
    (void)browser;
    if (!frame || !frame->IsMain() || errorCode == ERR_ABORTED) return;
    suppress_next_load_start_clear_ = true;
    SXEraseChromiumErrorPageInFrame(frame);
    std::string errUtf8 = errorText.ToString();
    std::string urlUtf8 = failedUrl.ToString();
    NSString *errText = [NSString stringWithUTF8String:errUtf8.c_str()] ?: @"";
    NSString *urlStr = [NSString stringWithUTF8String:urlUtf8.c_str()] ?: @"";
    NSURL *url = urlStr.length > 0 ? [NSURL URLWithString:urlStr] : nil;
    NSInteger code = (NSInteger)errorCode;
    SXBrowserTab *strongTab = tab_;
    if (strongTab) {
      dispatch_async(dispatch_get_main_queue(), ^{
        [strongTab handleAuthPopupLoadError:code errorText:errText failedURL:url];
      });
    }
  }

 private:
  __weak SXBrowserTab *tab_;
  NSView *pending_parent_view_ = nil;
  bool suppress_next_load_start_clear_ = false;
  IMPLEMENT_REFCOUNTING(SXAuthPopupClient);
};

}  // namespace

@interface SXNativeLoadErrorOverlayView : NSView
@property (nonatomic, strong) NSTextField *headingLabel;
@property (nonatomic, strong) NSTextField *detailLabel;
- (void)configureWithErrorCode:(NSInteger)errorCode
                     errorText:(nullable NSString *)errorText
                     failedURL:(nullable NSURL *)failedURL;
@end

static NSString *SXAppDisplayName(void) {
  return [[NSUserDefaults standardUserDefaults] boolForKey:@"Safarium.Pref.UseSafariAppName"]
      ? @"Safari"
      : @"Safarium";
}

static NSString *SXNativeLoadErrorDetailText(NSInteger errorCode,
                                             NSString * _Nullable errorText,
                                             NSURL * _Nullable failedURL) {
  NSString *appName = SXAppDisplayName();
  NSString *rawURL = failedURL.absoluteString ?: @"";
  NSString *urlDisplay = [rawURL stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"/"]];
  NSString *scheme = failedURL.scheme.lowercaseString ?: @"";
  NSString *host = failedURL.host.length > 0 ? failedURL.host : urlDisplay;

  switch (errorCode) {
    case -20:   // ERR_BLOCKED_BY_CLIENT
    case -27:   // ERR_BLOCKED_BY_RESPONSE
    case -30:   // ERR_BLOCKED_BY_CSP
      if ([scheme isEqualToString:@"chrome-extension"]) {
        return [NSString stringWithFormat:@"%@ can’t open this extension page because access to it was blocked.", appName];
      }
      if (urlDisplay.length > 0) {
        return [NSString stringWithFormat:@"%@ can’t open the page “%@” because access to this page was blocked.", appName, urlDisplay];
      }
      return [NSString stringWithFormat:@"%@ can’t open this page because access to it was blocked.", appName];
    case -105:
    case -137:
      return [NSString stringWithFormat:@"%@ can’t open the page “%@” because %@ can’t find the server “%@”.", appName, urlDisplay, appName, host];
    case -106:
      return [NSString stringWithFormat:@"%@ can’t open the page “%@” because your Mac is not connected to the Internet.", appName, urlDisplay];
    case -102:
      return [NSString stringWithFormat:@"%@ can’t open the page “%@” because %@ can’t connect to the server “%@”.", appName, urlDisplay, appName, host];
    case -118:
    case -7:
      return [NSString stringWithFormat:@"%@ can’t open the page “%@” because the server where this page is located isn’t responding.", appName, urlDisplay];
    case -100:
    case -101:
    case -103:
    case -104:
    case -324:
      return [NSString stringWithFormat:@"%@ can’t open the page “%@” because the server unexpectedly dropped the connection. This sometimes occurs when the server is busy. Wait for a few minutes, and then try again.", appName, urlDisplay];
    case -310:
      return [NSString stringWithFormat:@"%@ can’t open the page “%@” because too many redirects occurred trying to open “%@”.", appName, urlDisplay, urlDisplay];
    case -300:
    case -301:
    case -302:
      return [NSString stringWithFormat:@"%@ can’t open “%@” because macOS doesn’t recognize Internet addresses starting with “%@”.", appName, urlDisplay, scheme];
    default:
      if ((errorCode >= -217 && errorCode <= -200) || errorCode == -107 || errorCode == -113 || errorCode == -117) {
        return [NSString stringWithFormat:@"%@ can’t open the page “%@” because %@ can’t establish a secure connection to the server “%@”.", appName, urlDisplay, appName, host];
      }
      break;
  }

  NSString *cleaned = [errorText stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] ?: @"";
  if ([scheme isEqualToString:@"chrome-extension"]) {
    return [NSString stringWithFormat:@"%@ can’t open this extension page because access to it was blocked.", appName];
  }
  if (cleaned.length == 0 || [cleaned rangeOfString:@"BLOCKED" options:NSCaseInsensitiveSearch].location != NSNotFound) {
    if (urlDisplay.length > 0) {
      return [NSString stringWithFormat:@"%@ can’t open the page “%@” because access to this page was blocked.", appName, urlDisplay];
    }
    return [NSString stringWithFormat:@"%@ can’t open this page right now.", appName];
  }
  if (urlDisplay.length > 0) {
    return [NSString stringWithFormat:@"%@ can’t open the page “%@” because an error occurred (%@).", appName, urlDisplay, cleaned];
  }
  return [NSString stringWithFormat:@"%@ can’t open this page because an error occurred (%@).", appName, cleaned];
}

@implementation SXNativeLoadErrorOverlayView

- (instancetype)initWithFrame:(NSRect)frameRect {
  self = [super initWithFrame:frameRect];
  if (self) {
    self.wantsLayer = YES;
    self.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSStackView *stack = [[NSStackView alloc] initWithFrame:NSZeroRect];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeCenterX;
    stack.spacing = 12.0;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self addSubview:stack];

    _headingLabel = [NSTextField labelWithString:[NSString stringWithFormat:@"%@ Can’t Open the Page", SXAppDisplayName()]];
    _headingLabel.font = [NSFont systemFontOfSize:22.0 weight:NSFontWeightBold];
    _headingLabel.alignment = NSTextAlignmentCenter;
    _headingLabel.lineBreakMode = NSLineBreakByWordWrapping;
    _headingLabel.maximumNumberOfLines = 2;

    _detailLabel = [NSTextField wrappingLabelWithString:@""];
    _detailLabel.font = [NSFont systemFontOfSize:13.5 weight:NSFontWeightRegular];
    _detailLabel.alignment = NSTextAlignmentCenter;
    _detailLabel.lineBreakMode = NSLineBreakByWordWrapping;
    _detailLabel.maximumNumberOfLines = 6;
    [_detailLabel setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                           forOrientation:NSLayoutConstraintOrientationHorizontal];

    [stack addArrangedSubview:_headingLabel];
    [stack addArrangedSubview:_detailLabel];

    [NSLayoutConstraint activateConstraints:@[
      [stack.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
      [stack.centerYAnchor constraintEqualToAnchor:self.centerYAnchor constant:4.0],
      [stack.widthAnchor constraintLessThanOrEqualToConstant:480.0],
      [stack.leadingAnchor constraintGreaterThanOrEqualToAnchor:self.leadingAnchor constant:28.0],
      [stack.trailingAnchor constraintLessThanOrEqualToAnchor:self.trailingAnchor constant:-28.0],
      [_detailLabel.widthAnchor constraintLessThanOrEqualToConstant:440.0],
    ]];
    [self syncColors];
  }
  return self;
}

- (void)viewDidChangeEffectiveAppearance {
  [super viewDidChangeEffectiveAppearance];
  [self syncColors];
}

- (void)layout {
  [super layout];
  CGFloat w = self.bounds.size.width;
  CGFloat headingSize = (w >= 560.0) ? 26.0 : ((w >= 420.0) ? 22.0 : 19.0);
  if (fabs(_headingLabel.font.pointSize - headingSize) > 0.1) {
    _headingLabel.font = [NSFont systemFontOfSize:headingSize weight:NSFontWeightBold];
  }
}

- (void)syncColors {
  NSAppearanceName match = [self.effectiveAppearance bestMatchFromAppearancesWithNames:@[
    NSAppearanceNameDarkAqua, NSAppearanceNameAqua
  ]];
  BOOL isDark = [match isEqualToString:NSAppearanceNameDarkAqua];
  NSColor *bg = isDark
                    ? [NSColor colorWithSRGBRed:30.0 / 255.0 green:30.0 / 255.0 blue:30.0 / 255.0 alpha:1.0]
                    : [NSColor colorWithSRGBRed:0.965 green:0.965 blue:0.965 alpha:1.0];
  NSColor *ink = isDark
                     ? [NSColor colorWithSRGBRed:0.60 green:0.60 blue:0.62 alpha:1.0]
                     : [NSColor colorWithSRGBRed:0.495 green:0.495 blue:0.498 alpha:1.0];
  self.layer.backgroundColor = bg.CGColor;
  _headingLabel.textColor = ink;
  if (_detailLabel.stringValue.length > 0) {
    NSMutableParagraphStyle *para = [[NSMutableParagraphStyle alloc] init];
    para.alignment = NSTextAlignmentCenter;
    para.lineSpacing = 3.0;
    _detailLabel.attributedStringValue = [[NSAttributedString alloc]
        initWithString:_detailLabel.stringValue
            attributes:@{
              NSFontAttributeName : [NSFont systemFontOfSize:13.5 weight:NSFontWeightRegular],
              NSForegroundColorAttributeName : ink,
              NSParagraphStyleAttributeName : para,
            }];
  } else {
    _detailLabel.textColor = ink;
  }
}

- (void)configureWithErrorCode:(NSInteger)errorCode
                     errorText:(nullable NSString *)errorText
                     failedURL:(nullable NSURL *)failedURL {
  _headingLabel.stringValue = [NSString stringWithFormat:@"%@ Can’t Open the Page", SXAppDisplayName()];
  _detailLabel.stringValue = SXNativeLoadErrorDetailText(errorCode, errorText, failedURL);
  [self syncColors];
}

@end

void SXShowNativeLoadErrorOverlay(NSView * _Nullable hostView,
                                  NSInteger errorCode,
                                  NSString * _Nullable errorText,
                                  NSURL * _Nullable failedURL) {
  if (!hostView) return;
  void (^present)(void) = ^{
    SXNativeLoadErrorOverlayView *overlay = nil;
    for (NSView *sub in hostView.subviews) {
      if ([sub isKindOfClass:[SXNativeLoadErrorOverlayView class]]) {
        overlay = (SXNativeLoadErrorOverlayView *)sub;
        break;
      }
    }
    if (!overlay) {
      overlay = [[SXNativeLoadErrorOverlayView alloc] initWithFrame:hostView.bounds];
      [hostView addSubview:overlay positioned:NSWindowAbove relativeTo:nil];
    } else {
      overlay.frame = hostView.bounds;
      if (hostView.subviews.lastObject != overlay) {
        [overlay removeFromSuperview];
        [hostView addSubview:overlay positioned:NSWindowAbove relativeTo:nil];
      }
    }
    overlay.hidden = NO;
    [overlay configureWithErrorCode:errorCode errorText:errorText failedURL:failedURL];
  };
  if (NSThread.isMainThread) {
    present();
  } else {
    dispatch_async(dispatch_get_main_queue(), present);
  }
}

void SXHideNativeLoadErrorOverlay(NSView * _Nullable hostView) {
  if (!hostView) return;
  void (^hide)(void) = ^{
    for (NSView *sub in [hostView.subviews copy]) {
      if ([sub isKindOfClass:[SXNativeLoadErrorOverlayView class]]) {
        [sub removeFromSuperview];
      }
    }
  };
  if (NSThread.isMainThread) {
    hide();
  } else {
    dispatch_async(dispatch_get_main_queue(), hide);
  }
}

void SXEraseChromiumErrorPageInFrame(CefRefPtr<CefFrame> frame) {
  if (!frame || !frame->IsValid()) return;
  static const char kWipeJS[] =
      "(function(){try{"
      "if((location.protocol||'')!=='chrome-error:')return;"
      "var d=window.matchMedia&&window.matchMedia('(prefers-color-scheme:dark)').matches;"
      "var bg=d?'#1E1E1E':'#F6F6F6';"
      "document.documentElement.innerHTML='<head></head><body style=\"margin:0;background:'+bg+';\"></body>';"
      "}catch(_){}})();";
  frame->ExecuteJavaScript(kWipeJS, frame->GetURL(), 0);
}

@interface SXDevToolsWindowDelegate : NSObject <NSWindowDelegate>
@property (nonatomic, weak, nullable) SXBrowserTab *ownerTab;
@end

@implementation SXDevToolsWindowDelegate
- (void)windowWillClose:(NSNotification *)notification {
  (void)notification;
  [self.ownerTab closeDevTools];
}
@end

@interface SXSaveFormatAccessoryController : NSObject
@property (nonatomic, weak, nullable) NSSavePanel *panel;
@property (nonatomic, strong) NSPopUpButton *formatPopup;
@property (nonatomic, strong) NSView *accessoryView;
- (instancetype)initWithPanel:(NSSavePanel *)panel;
- (void)formatChanged:(id)sender;
@end

@implementation SXSaveFormatAccessoryController

- (instancetype)initWithPanel:(NSSavePanel *)panel {
  if ((self = [super init])) {
    _panel = panel;
    NSView *container = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 320, 44)];
    NSTextField *label = [NSTextField labelWithString:@"Format:"];
    label.font = [NSFont systemFontOfSize:13.0];
    label.alignment = NSTextAlignmentRight;
    label.frame = NSMakeRect(16, 12, 64, 20);
    [container addSubview:label];

    NSPopUpButton *popup = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(88, 9, 212, 26) pullsDown:NO];
    [popup addItemWithTitle:@"Page Source"];
    [popup addItemWithTitle:@"PDF"];
    [popup selectItemAtIndex:0];
    popup.target = self;
    popup.action = @selector(formatChanged:);
    [container addSubview:popup];

    _formatPopup = popup;
    _accessoryView = container;
  }
  return self;
}

- (void)formatChanged:(id)sender {
  (void)sender;
  NSSavePanel *panel = self.panel;
  if (!panel) return;
  BOOL isPDF = (self.formatPopup.indexOfSelectedItem == 1);
  if (@available(macOS 11.0, *)) {
    panel.allowedContentTypes = isPDF ? @[UTTypePDF] : @[UTTypeHTML];
  } else {
    panel.allowedFileTypes = isPDF ? @[@"pdf"] : @[@"html", @"htm"];
  }
  NSString *currentName = panel.nameFieldStringValue ?: @"Untitled";
  NSString *stem = currentName;
  NSString *lowerExt = currentName.pathExtension.lowercaseString;
  if ([lowerExt isEqualToString:@"html"] || [lowerExt isEqualToString:@"htm"] || [lowerExt isEqualToString:@"pdf"]) {
    stem = [currentName stringByDeletingPathExtension];
  }
  if (stem.length == 0) stem = @"Untitled";
  panel.nameFieldStringValue = [stem stringByAppendingPathExtension:(isPDF ? @"pdf" : @"html")];
}

@end

@implementation SXBrowserTab

- (instancetype)initWithRuntime:(SXEngineRuntime *)runtime
                     initialURL:(nullable NSURL *)initialURL
                     parentView:(nullable NSView *)parentView
                       delegate:(nullable id<SXBrowserTabDelegate>)delegate
                      incognito:(BOOL)incognito {
  return [self initWithRuntime:runtime
                    initialURL:initialURL
                    parentView:parentView
                      delegate:delegate
                     incognito:incognito
                        active:YES];
}

- (instancetype)initWithRuntime:(SXEngineRuntime *)runtime
                     initialURL:(nullable NSURL *)initialURL
                     parentView:(nullable NSView *)parentView
                       delegate:(nullable id<SXBrowserTabDelegate>)delegate
                      incognito:(BOOL)incognito
                         active:(BOOL)active {
  self = [super init];
  if (self) {
    _runtime = runtime;
    _incognito = incognito;
    _topContentInset = 52.0;  // SafariMetrics.toolbarHeight; the shell updates it (e.g. Soft Edge / separate tab strip)
    _tabActiveState = active;
    _hasEverBeenActivated = active;
    _tabIdentifier = [[NSUUID UUID] UUIDString];
    _delegate = delegate;
    _pendingURL = initialURL;
    _currentURL = initialURL;
    if (initialURL && [initialURL.scheme.lowercaseString isEqualToString:@"chrome-extension"]) {
      _explicitExtensionPageURL = [initialURL.absoluteString copy];
    }
    _title = @"";
    _pageScale = 1.0;
    _currentOvershootScale = 1.0;
    _automaticTopEdgeSamplingEnabled = YES;
    _topEdgeSampleHeightPoints = 3.0;

    NSRect initialFrame = parentView ? parentView.bounds : NSMakeRect(0, 0, 1280, 800);
    if (initialFrame.size.width < 1 || initialFrame.size.height < 1) {
      initialFrame = NSMakeRect(0, 0, 1280, 800);
    }
    _hostView = [[SXBrowserHostView alloc] initWithFrame:initialFrame];
    _hostView.ownerTab = self;
    _hostView.wantsLayer = YES;
    _hostView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _hostView.hidden = !active;
    _hostView.alphaValue = active ? 1.0 : 0.0;
    _hostView.layer.hidden = !active;
    [self syncHostCanvasBackgroundColor];

    _authPopupContainerView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 440, 500)];
    _authPopupContainerView.wantsLayer = YES;
    _authPopupContainerView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    _client = new SXBrowserClient(self);

    __weak SXBrowserTab *weakSelf = self;
    SXRegisterDevToolsDragDebugTab(self);
    _colorSampler = [[SXTopEdgeColorSampler alloc]
        initWithWidthProvider:^CGFloat {
          SXBrowserTab *s = weakSelf;
          return s ? s.hostView.bounds.size.width : 1024.0;
        }
        readbackProvider:^(void (^resultHandler)(NSData * _Nullable imageData)) {
          SXBrowserTab *s = weakSelf;
          if (!s || !s->_client || !s->_browser || s->_isClosed || !s->_tabActiveState || s.hostView.isHidden) {
            resultHandler(nil);
            return;
          }
          // Soft Edge needs contrast as soon as input settles. Share a capture
          // already in flight, but never wait for the 900 ms thumbnail timer.
          if (s->_previewCaptureInFlight || (s->_scrollSnapshotTimer && !s.softEdgeToolbar)) {
            // A copy is due or under way: read the strip from it (see deliverPreviewPiggybacks:).
            __block BOOL answered = NO;
            void (^once)(NSData *) = [^(NSData *data) {
              if (answered) return;
              answered = YES;
              resultHandler(data);
            } copy];
            if (!s->_previewPiggybacks) s->_previewPiggybacks = [NSMutableArray array];
            [s->_previewPiggybacks addObject:once];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
              SXBrowserTab *t = weakSelf;
              if (t) [t->_previewPiggybacks removeObjectIdenticalTo:once];
              once(nil);
            });
            return;
          }
          s->_client->CaptureSurfaceForTopEdgeSample(
              [resultHandler](const std::string& imageBytes) {
                NSData *data = !imageBytes.empty()
                                   ? [NSData dataWithBytes:imageBytes.data()
                                                    length:imageBytes.size()]
                                   : nil;
                resultHandler(data);
              });
        }];
    _colorSampler.automaticSamplingEnabled = _automaticTopEdgeSamplingEnabled;
    _colorSampler.stripHeightPoints = _topEdgeSampleHeightPoints;
    _colorSampler.backingScaleProvider = ^CGFloat {
      SXBrowserTab *s = weakSelf;
      if (s && s.hostView.window && s.hostView.window.backingScaleFactor >= 1.0) {
        return s.hostView.window.backingScaleFactor;
      }
      return [NSScreen mainScreen] ? [NSScreen mainScreen].backingScaleFactor : 2.0;
    };
    _colorSampler.topOffsetPointsProvider = ^CGFloat {
      SXBrowserTab *s = weakSelf;
      if (!s) return 0.0;
      CGFloat zoom = s.usesNativeTopContentInset ? 1 : MAX(0.1, s.pageZoomFactor);
      CGFloat inset = MAX(0, s->_topContentInset * zoom);
      return round([s samplesBehindToolbar] ? inset * 0.5 : inset);
    };
    _colorSampler.automaticSampleSkipProvider = ^BOOL {
      SXBrowserTab *s = weakSelf;
      return s && !s->_isClosed && [s domEdgeColorIsConfirmed];
    };
    _colorSampler.onColorSampled = ^(NSColor *color, double luminance) {
      SXBrowserTab *s = weakSelf;
      if (!s || s->_isClosed) return;
      if ([s pixelSampleConfirmsDOMEdgeColor:color]) {
        // The exact DOM colour is already on the toolbar; the JPEG estimate of it would only nudge it.
        return;
      }
      s.lastSampledTopEdgeColor = color;
      if (s->_projectedColor && s.pageScale > 1.001) s->_projectedColor = color;
      [s reconcileFixedHeaderColorWithPixelSample];
      __weak SXBrowserTab *weakTab = s;
      [s deliverChromeUpdate:^{
        SXBrowserTab *t = weakTab;
        if (t && [t.delegate respondsToSelector:@selector(browserTab:didSampleTopEdgeColor:relativeLuminance:)]) {
          [t.delegate browserTab:t didSampleTopEdgeColor:color relativeLuminance:luminance];
        }
      }];
    };

    if (parentView) {
      [self attachToParentView:parentView];
    }
    [self startPreviewSnapshotTimer];
  }
  return self;
}


- (void)dealloc {
  if (_previewSnapshotTimer) {
    dispatch_source_cancel(_previewSnapshotTimer);
    _previewSnapshotTimer = nil;
  }
  _cachedSnapshot = nil;
  [_colorSampler invalidate];
  _colorSampler = nil;
  [self stopOvershootAnimation];
  _authPopupClient = nullptr;
  _authPopupBrowser = nullptr;
  if (_client) {
    _client->DetachTab();
    _client = nullptr;
  }
  _browser = nullptr;
}

- (void)setAutomaticTopEdgeSamplingEnabled:(BOOL)automaticTopEdgeSamplingEnabled {
  _automaticTopEdgeSamplingEnabled = automaticTopEdgeSamplingEnabled;
  self.colorSampler.automaticSamplingEnabled = automaticTopEdgeSamplingEnabled;
}

- (void)setTopEdgeSampleHeightPoints:(CGFloat)topEdgeSampleHeightPoints {
  _topEdgeSampleHeightPoints = MAX(2.0, MIN(4.0, topEdgeSampleHeightPoints));
  self.colorSampler.stripHeightPoints = _topEdgeSampleHeightPoints;
}

- (NSView *)contentView {
  return self.hostView;
}

- (BOOL)isScrolledToTop {
  return self.scrollY <= 0.5;
}

- (int)chromiumBrowserIdentifier {
  return _browser ? _browser->GetIdentifier() : 1;
}

- (int)authPopupBrowserIdentifier {
  return _authPopupBrowser ? _authPopupBrowser->GetIdentifier() : -1;
}

- (void)attachToParentView:(NSView *)parentView {
  if (!parentView) {
    return;
  }
  if (self.hostView.superview != parentView) {
    // Reparent directly via addSubview: without removeFromSuperview first. Detaching to window=nil
    // triggers a spurious document.visibilityState="hidden"->"visible" flicker in Chromium, which
    // pauses visibility-aware feed players (e.g. Reddit shreddit-player) on fullscreen enter/exit.
    self.hostView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [parentView addSubview:self.hostView];
    if (!NSEqualRects(self.hostView.frame, parentView.bounds)) {
      self.hostView.frame = parentView.bounds;
    }
  } else if (!NSEqualRects(self.hostView.frame, parentView.bounds)) {
    self.hostView.frame = parentView.bounds;
  }
  SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, self.hostView.isHidden);
  [self createChromiumBrowserIfNeeded];
  if (_browser && _browser->GetHost()) {
    _browser->GetHost()->NotifyScreenInfoChanged();
  }
}

- (void)detachFromParentView {
  [self.colorSampler notifyScrollGestureActive:NO];
  if (_browser && _browser->GetHost()) {
    _browser->GetHost()->SetFocus(false);
  }
  [self.hostView removeFromSuperview];
}

- (void)pushBackgroundMediaGateToMainFrame {
  if (_isClosed || !_browser) return;
  BOOL deferMedia = (!_tabActiveState && !_hasEverBeenActivated);
  std::vector<CefString> frameIDs;
  _browser->GetFrameIdentifiers(frameIDs);
  if (frameIDs.empty()) {
    if (CefRefPtr<CefFrame> main = _browser->GetMainFrame()) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.bg_media_gate");
      msg->GetArgumentList()->SetBool(0, deferMedia ? true : false);
      main->SendProcessMessage(PID_RENDERER, msg);
    }
    return;
  }
  for (const CefString &fid : frameIDs) {
    CefRefPtr<CefFrame> frame = _browser->GetFrameByIdentifier(fid);
    if (frame && frame->IsValid()) {
      CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.bg_media_gate");
      msg->GetArgumentList()->SetBool(0, deferMedia ? true : false);
      frame->SendProcessMessage(PID_RENDERER, msg);
    }
  }
}

- (void)clearAutoMuteIfNeeded {
  if (_autoMutedForBackgroundLoad && _browser && _browser->GetHost()) {
    _autoMutedForBackgroundLoad = NO;
    _browser->GetHost()->SetAudioMuted(false);
  }
}

- (BOOL)hasBlankMainFrame {
  if (!_browser || _isClosed) return NO;
  auto frame = _browser->GetMainFrame();
  if (!frame || !frame->IsValid()) return NO;
  const std::string url = frame->GetURL().ToString();
  return url.empty() || url == "about:blank";
}

- (BOOL)isTabActive {
  return _tabActiveState;
}

- (BOOL)isSurfaceWarm {
  return !_isClosed && _hasEverBeenActivated && !self.hostView.isHidden;
}

- (void)setTabActive:(BOOL)active {
  [self setTabActive:active keepSurfaceWarm:NO];
}

- (void)setTabActive:(BOOL)active keepSurfaceWarm:(BOOL)keepSurfaceWarm {
  if (_isClosed) {
    return;
  }
  _liveOverviewMirrorActive = NO;
  _liveOverviewMirrorUnhidHost = NO;
  BOOL keepWarm = (!active && keepSurfaceWarm && _hasEverBeenActivated);
  BOOL currentlyVisible = !self.hostView.isHidden &&
                          self.hostView.alphaValue > 0.99 &&
                          !self.hostView.layer.hidden;
  if (active) {
    if (currentlyVisible && _tabActiveState) {
      // Already active & visible: ensure host audio/visibility gate is released without triggering
      // redundant needsDisplay / NotifyScreenInfoChanged / colorSampler thrash on link clicks.
      _hasEverBeenActivated = YES;
      [self clearAutoMuteIfNeeded];
      if (_browser && _browser->GetHost()) {
        _browser->GetHost()->WasHidden(false);
      }
      [self pushBackgroundMediaGateToMainFrame];
      if (_currentOvershootScale < 0.9995) {
        [self stopOvershootAnimation];
        [self applyHostOvershootTransform:1.0];
      }
      if (self.hostView.superview) {
        if (!NSEqualRects(self.hostView.frame, self.hostView.superview.bounds)) {
          self.hostView.frame = self.hostView.superview.bounds;
        }
        SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, NO);
        if (_browser && _browser->GetHost()) {
          _browser->GetHost()->WasResized();
        }
      }
      return;
    }
    BOOL wasAlreadyWarm = currentlyVisible && _hasEverBeenActivated;
    BOOL hostWasHidden = self.hostView.isHidden;
    _hasEverBeenActivated = YES;
    _tabActiveState = YES;
    [self clearAutoMuteIfNeeded];
    _suppressFreezeForActiveNavigation = NO;
    SXFreezeLog(@"tabActive=1 warm=%d url=%@", wasAlreadyWarm ? 1 : 0, self.currentURL.host);

    if (wasAlreadyWarm) {
      // Fast path: Chromium's RenderWidgetHostViewCocoa and CALayerHost stayed live in GPU memory
      // while behind the opaque divider view. Zero re-render, zero standby screenshot cover, zero blink.
      BOOL didResize = NO;
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      if (self.hostView.superview && !NSEqualRects(self.hostView.frame, self.hostView.superview.bounds)) {
        self.hostView.frame = self.hostView.superview.bounds;
        didResize = YES;
      }
      if (didResize) {
        SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, NO);
      }
      [CATransaction commit];

      if (_browser && _browser->GetHost()) {
        if (didResize) {
          _browser->GetHost()->WasResized();
          _browser->GetHost()->NotifyScreenInfoChanged();
        }
        _browser->GetHost()->SetFocus(true);
      }
      if (_currentOvershootScale < 0.9995) {
        [self stopOvershootAnimation];
        [self applyHostOvershootTransform:1.0];
      }
      NSWindow *window = self.hostView.window;
      if (window) {
        NSResponder *currentFR = window.firstResponder;
        BOOL isEditingText = [currentFR isKindOfClass:[NSText class]] ||
                             [currentFR isKindOfClass:[NSTextField class]];
        if (!isEditingText) {
          NSView *rwhv = SXFindFocusableWebView(self.hostView, self.hostView.devToolsContainer);
          if (rwhv) {
            [window makeFirstResponder:rwhv];
          }
        }
      }
      if (self.hostView.devToolsDocked) {
        [self syncDockedDevToolsWindowFrame];
      }
      [self.colorSampler notifyTabActivated];
      [self.runtime scheduleMessagePumpWorkWithDelayMs:0];
      [[SXExtensionManager sharedManager] notifyActiveTabChanged];
      return;
    }

    // Cold path: unvisited tab or tab previously evicted from the warm pool.
    _suppressColorSampleDuringTabShow = YES;
    BOOL didResize = NO;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (self.hostView.superview && !NSEqualRects(self.hostView.frame, self.hostView.superview.bounds)) {
      self.hostView.frame = self.hostView.superview.bounds;
      didResize = YES;
    }
    self.hostView.hidden = NO;
    self.hostView.alphaValue = 1.0;
    self.hostView.layer.hidden = NO;
    SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, NO);
    [self presentStandbyForTabShow];
    [CATransaction commit];
    _suppressColorSampleDuringTabShow = NO;

    if (_browser && _browser->GetHost()) {
      _browser->GetHost()->WasHidden(false);
      if (didResize) {
        _browser->GetHost()->WasResized();
      }
    }
    [self pushBackgroundMediaGateToMainFrame];
    if (_currentOvershootScale < 0.9995) {
      [self stopOvershootAnimation];
      [self applyHostOvershootTransform:1.0];
    }
    if (!hostWasHidden) {
      [self handleHostViewVisibilityChanged:NO];
    }
    if (_freezeOverlay) {
      _deferredColorSampleAfterFreeze = YES;
    } else {
      [self.colorSampler notifyTabActivated];
    }
    [self.runtime scheduleMessagePumpWorkWithDelayMs:0];
    [[SXExtensionManager sharedManager] notifyActiveTabChanged];
    return;
  }

  // Deactivating (`active == NO`):
  if (!keepWarm && !currentlyVisible && !_tabActiveState) {
    if (!_hasEverBeenActivated) {
      [self pushBackgroundMediaGateToMainFrame];
    }
    return;
  }
  if (keepWarm && currentlyVisible && !_tabActiveState) {
    return;
  }
  _tabActiveState = NO;
  [self sx_dismissActiveLookUp];
  [self sx_clearForceLookUpMouseSuppression];
  SXFreezeLog(@"tabActive=0 warm=%d url=%@", keepWarm ? 1 : 0, self.currentURL.host);

  // Keep the standing copy only when it still matches the tab's current document, scroll offset,
  // and zoom level; never preserve a stale surface that would flash if later evicted to cold.
  id standby = _standbyImage;
  BOOL standbyValid = standby != nil &&
                      self.pageScale <= 1.01 &&
                      fabs(_standbyScrollY - self.scrollY) <= 4.0 &&
                      (_standbyEntryID <= 0 || self.currentNavigationEntryID <= 0 ||
                       _standbyEntryID == self.currentNavigationEntryID);
  BOOL cachedValid = self.cachedSnapshot != nil &&
                     self.pageScale <= 1.01 &&
                     fabs(self.lastSnapshotScrollY - self.scrollY) <= 4.0 &&
                     (self.lastSnapshotEntryID <= 0 || self.currentNavigationEntryID <= 0 ||
                      self.lastSnapshotEntryID == self.currentNavigationEntryID);
  [self discardFreezeFrame];
  if (standbyValid) {
    _standbyImage = standby;
  } else {
    _standbyEntryID = 0;
  }
  if (!cachedValid) {
    self.cachedSnapshot = nil;
  }
  [self.colorSampler notifyTabDeactivated];

  if (keepWarm) {
    // Keep hostView & Chromium RenderWidgetHostViewCocoa unhidden in GPU memory behind the opaque
    // divider view. Release focus & docked DevTools child window without tearing down the compositor.
    if (_browser && _browser->GetHost()) {
      _browser->GetHost()->SetFocus(false);
    }
    NSWindow *window = self.hostView.window;
    if (window && [window.firstResponder isKindOfClass:[NSView class]]) {
      NSView *frView = (NSView *)window.firstResponder;
      if ([frView isDescendantOf:self.hostView]) {
        [window makeFirstResponder:nil];
      }
    }
    if (self.hostView.devToolsDocked) {
      [self syncDockedDevToolsWindowFrame];
    }
    // If the user scrolled or navigated since the last snapshot, capture the warm GPU surface now
    // while it is still unhidden behind the divider so Tab Overview and hover previews match live scroll.
    if (!standbyValid || !cachedValid) {
      _lastPreviewCaptureTime = 0.0;
      [self capturePeriodicPreviewIfEligibleForce:YES];
    }
    [[SXExtensionManager sharedManager] notifyActiveTabChanged];
    return;
  }

  CFTimeInterval hiddenAt = CACurrentMediaTime();
  _tabHiddenAt = hiddenAt;
  __weak SXBrowserTab *weakSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(600.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    SXBrowserTab *strongSelf = weakSelf;
    if (strongSelf && !strongSelf->_tabActiveState && strongSelf->_tabHiddenAt == hiddenAt) {
      strongSelf->_standbyImage = nil;  // long in the background: free the memory
      strongSelf->_standbyEntryID = 0;
    }
  });

  BOOL hostWasHidden = self.hostView.isHidden;
  self.hostView.hidden = YES;
  self.hostView.alphaValue = 0.0;
  self.hostView.layer.hidden = YES;
  SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, YES);
  if (!_hasEverBeenActivated && _browser && _browser->GetHost()) {
    _browser->GetHost()->WasHidden(true);
    if (!_browser->GetHost()->IsAudioMuted()) {
      _browser->GetHost()->SetAudioMuted(true);
      _autoMutedForBackgroundLoad = YES;
    }
  }
  [self pushBackgroundMediaGateToMainFrame];
  if (!hostWasHidden) {
    // SXBrowserHostView.setHidden:YES already called handleHostViewVisibilityChanged:YES.
  } else {
    [self handleHostViewVisibilityChanged:YES];
  }
  if (self.hostView.devToolsDocked) {
    [self syncDockedDevToolsWindowFrame];
  }
  // Switching to a native page (Start Page) activates no web tab, so refresh badges on the way out too.
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)focusWebContent {
  if (_isClosed || !_tabActiveState || self.hostView.isHidden) {
    return;
  }
  NSWindow *window = self.hostView.window;
  NSView *rwhv = SXFindFocusableWebView(self.hostView, self.hostView.devToolsContainer);
  if (window && rwhv) {
    [window makeFirstResponder:rwhv];
  }
  if (_browser && _browser->GetHost()) {
    _browser->GetHost()->SetFocus(true);
  }
}

- (void)handleHostViewVisibilityChanged:(BOOL)hidden {
  if (_isClosed) {
    return;
  }
  if (hidden) {
    if (_currentOvershootScale < 0.9995 || _overshootReturning) {
      [self stopOvershootAnimation];
      [self applyHostOvershootTransform:1.0];
    }
    if (_browser && _browser->GetHost()) {
      _browser->GetHost()->SetFocus(false);
    }
    NSWindow *window = self.hostView.window;
    if (window && [window.firstResponder isKindOfClass:[NSView class]]) {
      NSView *frView = (NSView *)window.firstResponder;
      if ([frView isDescendantOf:self.hostView]) {
        [window makeFirstResponder:nil];
      }
    }
  } else {
    // Only a truly activated tab may transition out of background-deferred media / unmute / take focus.
    // Temporary unhides (e.g. overview live mirroring or snapshot capture) must never wake or play media
    // in a background tab the user has not switched to.
    if (!_tabActiveState) {
      return;
    }
    _hasEverBeenActivated = YES;
    if (_browser && _browser->GetHost()) {
      _browser->GetHost()->WasHidden(false);
      [self clearAutoMuteIfNeeded];
      _browser->GetHost()->NotifyScreenInfoChanged();
      _browser->GetHost()->SetFocus(true);
    }
    [self pushBackgroundMediaGateToMainFrame];
    // Restore first responder to Chromium's RenderWidgetHostViewCocoa unless the user
    // is actively typing in an AppKit text field (such as the address bar or search bar).
    NSWindow *window = self.hostView.window;
    if (window) {
      NSResponder *currentFR = window.firstResponder;
      BOOL isEditingText = [currentFR isKindOfClass:[NSText class]] ||
                           [currentFR isKindOfClass:[NSTextField class]];
      if (!isEditingText) {
        NSView *rwhv = SXFindFocusableWebView(self.hostView);
        if (rwhv) {
          [window makeFirstResponder:rwhv];
        }
      }
    }
    if (_suppressColorSampleDuringTabShow || _freezeOverlay) {
      // Defer the top-edge screenshot sample until the tab-show/navigation Viz barrier finishes so
      // it never contends ahead of CopyFromSurface on the per-tab serial capture queue.
      _deferredColorSampleAfterFreeze = YES;
    } else {
      [self.colorSampler notifyTabActivated];
    }
  }
}

- (void)handleHostViewFrameChanged {
  if (_isClosed) {
    return;
  }
  // A colour cover has no image and fits any size (it autoresizes with the host).
  BOOL colorCoverOnly = _freezeOverlay && !_freezeOverlay.layer.contents;
  if ((_freezeOverlay || _freezeImage) && !colorCoverOnly) {
    NSRect webRect = [self.hostView webContentRectForBounds:self.hostView.bounds];
    CGFloat scale = self.hostView.window.backingScaleFactor ?: 2.0;
    id img = _freezeOverlay ? _freezeOverlay.layer.contents : _freezeImage;
    if (!img || fabs((CGFloat)SXFreezeImageWidth(img) - webRect.size.width * scale) > 2.0 ||
        fabs((CGFloat)SXFreezeImageHeight(img) - webRect.size.height * scale) > 2.0) {
      [self discardFreezeFrame];
    }
  }
  [self.colorSampler notifyResizeActivity];
  if (_browser && _browser->GetHost()) {
    _browser->GetHost()->NotifyScreenInfoChanged();
    // Resize the renderer explicitly: in a run of quick size changes (Web Inspector splitter drag) the view's own
    // bounds notification could leave the renderer one step behind the final size, and the page then drew
    // permanently offset (viewport a few points short, content shifted under the toolbar).
    _browser->GetHost()->WasResized();
  }
}

- (void)requestRedrawForLayoutChange {
  if (_isClosed) {
    return;
  }
  if (self.hostView.superview && !NSEqualRects(self.hostView.frame, self.hostView.superview.bounds)) {
    self.hostView.frame = self.hostView.superview.bounds;
  }
  [self.hostView syncLayoutAndVisibility];
  [self pushTopContentInsetToMainFrame];
  [self.hostView setNeedsLayout:YES];
  [self.hostView layoutSubtreeIfNeeded];
  [self.hostView setNeedsDisplay:YES];
  [self.hostView.layer setNeedsDisplay];
  NSView *rwhv = SXFindFocusableWebView(self.hostView, self.hostView.devToolsContainer);
  if (rwhv) {
    [rwhv setNeedsLayout:YES];
    [rwhv setNeedsDisplay:YES];
    [rwhv.layer setNeedsDisplay];
  }
  if (_tabActiveState) {
    [self.colorSampler notifyResizeActivity];
  }
  if (_browser && _browser->GetHost()) {
    _browser->GetHost()->NotifyScreenInfoChanged();
    _browser->GetHost()->WasResized();
    _browser->GetHost()->Invalidate(PET_VIEW);
  }
  [self.runtime scheduleMessagePumpWorkWithDelayMs:0];
}

- (void)createChromiumBrowserIfNeeded {
  if (_browserCreationRequested || _isClosed) {
    return;
  }
  if (![self.runtime isReadyToCreateTabBrowsers]) {
    return;
  }
  _browserCreationRequested = YES;

  NSRect bounds = self.hostView.bounds;
  if (bounds.size.width < 1 || bounds.size.height < 1) {
    bounds = NSMakeRect(0, 0, 1280, 800);
    self.hostView.frame = bounds;
  }

  CefWindowInfo windowInfo;
  CefRect cefBounds(0, 0, (int)std::round(bounds.size.width),
                    (int)std::round(bounds.size.height));
  // Embeds Chromium's RenderWidgetHostViewCocoa directly into SafariShell's NSView
  // without Chrome's own toolbar/tabstrip, running inside CEF 156's Chrome runtime.
  windowInfo.SetAsChild(CAST_NSVIEW_TO_CEF_WINDOW_HANDLE(self.hostView), cefBounds);

  CefBrowserSettings browserSettings;
  // Match macOS Safari's exact default web font families and sizes.
  CefString(&browserSettings.standard_font_family).FromASCII("Times");
  CefString(&browserSettings.serif_font_family).FromASCII("Times");
  CefString(&browserSettings.sans_serif_font_family).FromASCII("Helvetica");
  CefString(&browserSettings.fixed_font_family).FromASCII("Courier");
  CefString(&browserSettings.cursive_font_family).FromASCII("Apple Chancery");
  CefString(&browserSettings.fantasy_font_family).FromASCII("Papyrus");
  browserSettings.default_font_size = 16;
  browserSettings.default_fixed_font_size = 13;
  // Always keep Blink's default document canvas base background white (#FFFFFF), matching Safari/Chrome.
  // Pages without an explicit html/body background-color (e.g. Cloudflare 5xx error pages, plain HTML)
  // rely on a white canvas for dark body text; setting a dark base here paints dark-on-dark text.
  // Pages opting into `color-scheme: dark` still paint their dark CSS Canvas automatically.
  browserSettings.background_color = CefColorSetARGB(0xFF, 0xFF, 0xFF, 0xFF);
  NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
  if ([ud objectForKey:@"Safarium.Pref.EnableJavaScript"] != nil &&
      ![ud boolForKey:@"Safarium.Pref.EnableJavaScript"]) {
    browserSettings.javascript = STATE_DISABLED;
  }
  if ([ud boolForKey:@"Safarium.Pref.MinFontEnabled"]) {
    static const int kMinSizes[] = {9, 10, 11, 12, 14, 16, 18, 24};
    NSInteger idx = [ud integerForKey:@"Safarium.Pref.MinFontSize"];
    if (idx < 0) idx = 0;
    if (idx > 7) idx = 7;
    browserSettings.minimum_font_size = kMinSizes[idx];
  }
  static const char *kEncodings[] = {"UTF-8", "ISO-8859-1", "windows-1252", "ISO-8859-2", "Shift_JIS"};
  NSInteger encIdx = [ud integerForKey:@"Safarium.Pref.DefaultEncoding"];
  if (encIdx >= 0 && encIdx < 5) {
    CefString(&browserSettings.default_encoding).FromASCII(kEncodings[encIdx]);
  }

  CefRefPtr<CefRequestContext> requestContext = nullptr;
  if (_incognito && _runtime) {
    requestContext = [_runtime sharedIncognitoRequestContext];
  }

  CefRefPtr<CefDictionaryValue> extraInfo =
      SXBuildPrivacyExtraInfoDictionary(_incognito ? true : false);
  if (extraInfo) {
    int rendererInset = self.usesNativeTopContentInset ? 0 : (int)lround(_topContentInset);
    extraInfo->SetInt("sx_top_inset", rendererInset);
    extraInfo->SetBool("sx_native_top_inset", self.usesNativeTopContentInset ? true : false);
    extraInfo->SetInt("sx_native_top_inset_px", self.usesNativeTopContentInset ? (int)lround(_topContentInset) : 0);
    extraInfo->SetBool("sx_glass_mode", _refractiveGlassToolbar ? true : false);
    extraInfo->SetBool("sx_defer_media", (!_tabActiveState && !_hasEverBeenActivated) ? true : false);
  }

  NSString *urlStr = self.pendingURL.absoluteString ?: @"about:blank";
  _browserCreatedURLString = [urlStr copy];
  _client->HoldPendingParentView(self.hostView);
  BOOL created = CefBrowserHost::CreateBrowser(
      windowInfo, _client, CefString(urlStr.UTF8String), browserSettings,
      extraInfo, requestContext);
  if (!created) {
    _client->HoldPendingParentView(nil);
  }
  if (getenv("SAFARIUM_CEF_DEBUG")) {
    fprintf(stderr, "[BrowserCore] CreateBrowser(%s) -> %d (bounds %.0fx%.0f)\n",
            urlStr.UTF8String, created ? 1 : 0, bounds.size.width,
            bounds.size.height);
    fflush(stderr);
  }
}

- (void)handleBrowserCreated:(CefRefPtr<CefBrowser>)browser {
  SXInstallRenderWidgetVisibilityHook();
  SXInstallWebContentsDragHook();
  SXInstallNowPlayingArtworkHook();
  if (self.hostView) {
    [SXHostViewTabMap() setObject:self forKey:self.hostView];
  }
  if (_isClosed) {
    // The tab was closed while CreateBrowser was still pending: tear the late browser down instead of leaking a
    // live, hidden WebContents that keeps loading (and playing audio) with no tab attached.
    if (browser && browser->GetHost()) {
      browser->GetHost()->SetFocus(false);
      browser->GetHost()->CloseBrowser(true);
    }
    return;
  }
  _browser = browser;
  if (browser && browser->GetHost()) {
    NSView *cefView =
        CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
    if (cefView) {
      cefView.frame = self.hostView.bounds;
      cefView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
      cefView.hidden = self.hostView.isHidden;
      cefView.alphaValue = self.hostView.isHidden ? 0.0 : 1.0;
      cefView.layer.hidden = self.hostView.isHidden;
    }
    [self syncNativeTopContentInsetIfNeeded];
    browser->GetHost()->NotifyScreenInfoChanged();
    if (!self.hostView.isHidden || _tabActiveState || _hasEverBeenActivated) {
      _hasEverBeenActivated = YES;
      _autoMutedForBackgroundLoad = NO;
      browser->GetHost()->WasHidden(false);
      if (!self.hostView.isHidden) {
        browser->GetHost()->SetFocus(true);
      }
    } else {
      browser->GetHost()->SetFocus(false);
      browser->GetHost()->WasHidden(true);
      if (!browser->GetHost()->IsAudioMuted()) {
        browser->GetHost()->SetAudioMuted(true);
        _autoMutedForBackgroundLoad = YES;
      }
    }
  }
  [self pushTopContentInsetToMainFrame];
  [self pushBackgroundMediaGateToMainFrame];
  if (self.pendingURL && _browser && _browser->GetMainFrame()) {
    NSString *pendingStr = self.pendingURL.absoluteString;
    NSString *current = [NSString
        stringWithUTF8String:_browser->GetMainFrame()->GetURL().ToString().c_str()];
    // CreateBrowser already initiated loading _browserCreatedURLString; calling LoadURL again before
    // commit (while GetURL() is still empty) would abort that in-flight load and restart from scratch.
    BOOL alreadyStartedAtCreate = (_browserCreatedURLString != nil &&
                                   [pendingStr isEqualToString:_browserCreatedURLString]);
    if (!alreadyStartedAtCreate && ![current isEqualToString:pendingStr]) {
      _browser->GetMainFrame()->LoadURL(
          CefString(pendingStr.UTF8String));
    }
  }
}

- (void)handleBrowserClosing {
  [self stopPreviewSnapshotTimerAndReleaseCache];
  [self.colorSampler invalidate];
  [self.hostView removeFromSuperview];
}

- (void)handleBrowserClosed {
  _isClosed = YES;
  _browser = nullptr;
  if (_closeNotified) return;  // closeTab (pending creation) and the late browser's OnBeforeClose both end up here
  _closeNotified = YES;
  [self stopPreviewSnapshotTimerAndReleaseCache];
  [self.colorSampler invalidate];
  [self.hostView removeFromSuperview];
  [self.runtime tabDidClose:self];
  if ([self.delegate respondsToSelector:@selector(browserTabDidClose:)]) {
    [self.delegate browserTabDidClose:self];
  }
}

- (void)closeTab {
  if (_isClosed) {
    return;
  }
  if (_scrollInteractionActive) {
    _scrollInteractionActive = NO;
    [self.runtime noteScrollInteractionActiveChanged:NO];
  }
  if (_pinchInteractionActive) {
    _pinchInteractionActive = NO;
    [self.runtime notePinchInteractionActiveChanged:NO];
  }
  [self discardFreezeFrame];
  [self sx_dismissActiveLookUp];
  [self sx_clearForceLookUpMouseSuppression];
  _isClosed = YES;
  [self closeAuthPopup];
  [self closeDevTools];
  [self stopPreviewSnapshotTimerAndReleaseCache];
  [self.colorSampler invalidate];
  if (_browser && _browser->GetHost()) {
    _browser->GetHost()->SetFocus(false);
    // Detach hostView BEFORE CloseBrowser(true) so CEF tears down only this tab's
    // WebContents and can never send performClose: to the host NSWindow.
    [self.hostView removeFromSuperview];
    _browser->GetHost()->CloseBrowser(true);
  } else {
    [self handleBrowserClosed];
  }
}

#pragma mark Navigation

- (NSColor *)defaultPrepaintCanvasColor {
  BOOL preferDark = _incognito;
  if (!preferDark) {
    NSAppearance *app = self.hostView.effectiveAppearance ?: (NSApp ? NSApp.effectiveAppearance : nil);
    if (app) {
      NSAppearanceName best = [app bestMatchFromAppearancesWithNames:@[NSAppearanceNameDarkAqua, NSAppearanceNameAqua]];
      preferDark = [best isEqualToString:NSAppearanceNameDarkAqua];
    }
  }
  return preferDark
      ? [NSColor colorWithSRGBRed:(28.0 / 255.0) green:(28.0 / 255.0) blue:(30.0 / 255.0) alpha:1.0]
      : [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:1.0];
}

- (void)syncHostCanvasBackgroundColor {
  if (!self.hostView) return;
  self.hostView.wantsLayer = YES;
  NSColor *target = self.pageBackgroundColor ?: self.lastSampledTopEdgeColor ?: [self defaultPrepaintCanvasColor];
  NSColor *srgb = [target colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: target;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  self.hostView.layer.backgroundColor = srgb.CGColor;
  [CATransaction commit];
}

- (void)handleHostEffectiveAppearanceChanged {
  if (!self.pageBackgroundColor) {
    [self syncHostCanvasBackgroundColor];
  }
}

- (void)flushPendingOriginThemeResetIfNeeded {
  if (_pendingPageBackgroundReset) {
    _pendingPageBackgroundReset = NO;
    self.pageBackgroundColor = nil;
    [self syncHostCanvasBackgroundColor];
  }
  if (!_pendingOriginThemeReset) return;
  _pendingOriginThemeReset = NO;
  self.viewportOverlay = NO;
  self.domFixedHeaderColor = nil;
  if (self.fixedHeaderColor != nil) {
    self.fixedHeaderColor = nil;
    __weak SXBrowserTab *weakSelf = self;
    [self deliverChromeUpdate:^{
      SXBrowserTab *t = weakSelf;
      if (t && [t.delegate respondsToSelector:@selector(browserTab:didUpdateFixedHeaderColor:)]) {
        [t.delegate browserTab:t didUpdateFixedHeaderColor:nil];
      }
    }];
  }
}

+ (NSURL *)externalApplicationForURL:(NSURL *)url {
  NSString *scheme = url.scheme.lowercaseString;
  if (!scheme.length) return nil;
  static NSSet<NSString *> *internal;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    internal = [NSSet setWithArray:@[@"http", @"https", @"file", @"ftp", @"ws", @"wss",
        @"about", @"data", @"javascript", @"blob", @"filesystem", @"view-source",
        @"chrome", @"chrome-extension", @"chrome-error", @"chrome-untrusted", @"devtools", @"safarium"]];
  });
  if ([internal containsObject:scheme]) return nil;

  NSWorkspace *workspace = NSWorkspace.sharedWorkspace;
  NSURL *app = [workspace URLForApplicationToOpenURL:url];
  if (!app || [app isEqual:NSBundle.mainBundle.bundleURL]) return nil;
  return app;
}

+ (void)openExternalURL:(NSURL *)url withApplication:(NSURL *)app {
  [NSWorkspace.sharedWorkspace openURLs:@[url] withApplicationAtURL:app
        configuration:[NSWorkspaceOpenConfiguration configuration]
    completionHandler:^(NSRunningApplication *running, NSError *error) {
      if (error) dispatch_async(dispatch_get_main_queue(), ^{ [NSApp presentError:error]; });
    }];
}

+ (BOOL)promptForExternalURL:(NSURL *)url inWindow:(NSWindow *)window {
  if (!window.isVisible) return NO;
  NSURL *app = [self externalApplicationForURL:url];
  if (!app) return NO;
  NSString *scheme = url.scheme.lowercaseString;
  if (window.attachedSheet) return YES;

  NSAlert *alert = [NSAlert new];
  NSString *name = [NSFileManager.defaultManager displayNameAtPath:app.path];
  alert.messageText = [NSString stringWithFormat:@"Open %@?", name];
  alert.informativeText = [NSString stringWithFormat:@"This will send the “%@” link to %@.", scheme, name];
  NSButton *openButton = [alert addButtonWithTitle:@"Open"];
  openButton.keyEquivalent = @"\r";
  NSButton *cancelButton = [alert addButtonWithTitle:@"Cancel"];
  cancelButton.keyEquivalent = @"\033";
  [alert beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
    if (response != NSAlertFirstButtonReturn) return;
    [self openExternalURL:url withApplication:app];
  }];
  return YES;
}

- (void)loadURL:(NSURL *)url {
  if (!url) {
    return;
  }
  NSString *prevHost = self.currentURL.host.lowercaseString ?: @"";
  NSString *newHost = url.host.lowercaseString ?: @"";
  NSString *prevScheme = self.currentURL.scheme.lowercaseString ?: @"";
  NSString *newScheme = url.scheme.lowercaseString ?: @"";
  BOOL originChanged = ![prevHost isEqualToString:newHost] || ![prevScheme isEqualToString:newScheme];

  [self.runtime notifyNavigationBurst];
  [self.colorSampler notifyNavigationStarted];
  [self sx_dismissActiveLookUp];
  self.domEdgeUntrusted = NO;
  [self.domEdgeConfirmedKeys removeAllObjects];
  self.domEdgeColor = nil;
  self.pendingURL = url;
  self.currentURL = url;
  self.explicitExtensionPageURL = [newScheme isEqualToString:@"chrome-extension"] ? url.absoluteString : nil;
  self.estimatedProgress = 0.0;
  self.loading = YES;
  self.viewportOverlay = NO;
  self.domFixedHeaderColor = nil;
  if (self.fixedHeaderColor != nil) {
    // Defer clearing fixedHeaderColor until the incoming document commits/reveals so
    // toolbar tint transitions once in lockstep with page reveal rather than snapping twice.
    _pendingOriginThemeReset = YES;
  }
  if (originChanged) {
    _previewCaptureGeneration += 1;  // invalidate any snapshot still decoding for the previous page
    _pendingPageBackgroundReset = YES;
    self.faviconGeneration += 1;
    if (self.favicon != nil) {
      self.favicon = nil;
      if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateFavicon:)]) {
        [self.delegate browserTab:self didUpdateFavicon:nil];
      }
    }
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateProgress:)]) {
    [self.delegate browserTab:self didUpdateProgress:0.0];
  }
  if (_browser && _browser->GetMainFrame()) {
    [self handleMainFrameNavigationWillStartSuppressingFreeze:NO];
    _browser->GetMainFrame()->LoadURL(CefString(url.absoluteString.UTF8String));
  }
}

- (void)loadURLString:(NSString *)urlString {
  if (urlString.length == 0) {
    return;
  }
  NSString *trimmed =
      [urlString stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
  NSURL *url = [NSURL URLWithString:trimmed];
  if (!url || !url.scheme) {
    url = [NSURL URLWithString:[@"https://" stringByAppendingString:trimmed]];
  }
  if (url) {
    [self loadURL:url];
  }
}

- (void)prewarmOrigin:(NSURL *)url {
  if (_isClosed || _incognito || !url || !_browser || !_browser->GetMainFrame()) {
    return;
  }
  NSString *scheme = url.scheme.lowercaseString;
  NSString *host = url.host.lowercaseString;
  if (!host.length || !([scheme isEqualToString:@"https"] || [scheme isEqualToString:@"http"])) {
    return;
  }
  NSCharacterSet *unsafe = [NSCharacterSet characterSetWithCharactersInString:@"\"'<>\\ \t\r\n"];
  if ([host rangeOfCharacterFromSet:unsafe].location != NSNotFound) {
    return;
  }
  NSString *origin = url.port ? [NSString stringWithFormat:@"%@://%@:%@", scheme, host, url.port]
                              : [NSString stringWithFormat:@"%@://%@", scheme, host];
  CFTimeInterval now = CACurrentMediaTime();
  if (_lastPrewarmedOrigin && [_lastPrewarmedOrigin isEqualToString:origin] && (now - _lastPrewarmedAt) < 15.0) {
    return;
  }
  _lastPrewarmedOrigin = [origin copy];
  _lastPrewarmedAt = now;
  NSString *js = [NSString stringWithFormat:
      @"(function(){try{var h=document.head||document.documentElement;if(!h)return;"
      @"var id='__sx_pw_'+btoa('%@').replace(/[^a-zA-Z0-9]/g,'');if(document.getElementById(id))return;"
      @"var l=document.createElement('link');l.id=id;l.rel='preconnect';l.href='%@';l.crossOrigin='anonymous';"
      @"h.appendChild(l);}catch(_){}})();",
      origin, origin];
  _browser->GetMainFrame()->ExecuteJavaScript(CefString(js.UTF8String), CefString(), 0);
}

- (BOOL)usesNativeTopContentInset {
  return SXSupportsNativeTopContentInset();
}

- (void)syncNativeTopContentInsetIfNeeded {
  SXInstallLookUpInsetFixIfNeeded();
  if (self.hostView) {
    if (!_forceLookUpDelegate) {
      _forceLookUpDelegate = [[SXForceTouchLookUpDelegate alloc] init];
      _forceLookUpDelegate.tab = self;
    }
    SXInstallForceTouchLookUp(self.hostView, _forceLookUpDelegate);
  }
  if (_isClosed || !SXSupportsNativeTopContentInset() || !self.hostView) {
    return;
  }
  CGFloat effectiveInset = MAX(0.0, round(_topContentInset));
  SXApplyNativeTopInsetInSubtree(self.hostView, self.hostView.devToolsContainer, effectiveInset);
}

- (void)pushTopContentInsetToMainFrame {
  [self syncNativeTopContentInsetIfNeeded];
  if (_browser && _browser->GetMainFrame() && _browser->GetMainFrame()->IsValid()) {
    int rendererInset = self.usesNativeTopContentInset ? 0 : (int)lround(_topContentInset);
    CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.top_inset");
    msg->GetArgumentList()->SetInt(0, rendererInset);
    msg->GetArgumentList()->SetBool(1, _refractiveGlassToolbar ? true : false);
    msg->GetArgumentList()->SetInt(2, self.usesNativeTopContentInset ? (int)lround(_topContentInset) : 0);
    _browser->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
  }
}

- (void)probeScrollStateAtCSSPoint:(NSPoint)point {
  if (_isClosed || !_browser || !_browser->GetMainFrame() || !_browser->GetMainFrame()->IsValid()) {
    return;
  }
  _standbyDirtyFromScroll = YES;
  CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.probe_point");
  msg->GetArgumentList()->SetInt(0, (int)lround(point.x));
  msg->GetArgumentList()->SetInt(1, (int)lround(point.y));
  _browser->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
}

- (void)scrollToY:(CGFloat)scrollY {
  if (_isClosed || !_browser || !_browser->GetMainFrame() || !_browser->GetMainFrame()->IsValid()) {
    return;
  }
  _standbyDirtyFromScroll = YES;
  CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx.scroll_to");
  msg->GetArgumentList()->SetDouble(0, (double)MAX(0.0, scrollY));
  _browser->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
}

- (void)setTopContentInset:(CGFloat)topContentInset {
  CGFloat v = MAX(0.0, round(topContentInset));
  if (fabs(v - _topContentInset) < 0.5) return;
  _topContentInset = v;
  [self pushTopContentInsetToMainFrame];
  if (_incognito) {
    [[SXExtensionManager sharedManager] updateExtensionPageOverlayInsetForTab:self];
  }
}

// A docked bar or an empty inset takes its color from the page edge.
// Once content covers the controls, the page below can be a different color.
- (BOOL)samplesBehindToolbar {
  if (!_softEdgeToolbar || _topContentInset <= 0) return NO;
  if (self.pageScale > 1.001) return YES;
  if (self.domFixedHeaderColor || self.viewportOverlay) return NO;
  CGFloat zoom = self.usesNativeTopContentInset ? MAX(0.1, self.pageZoomFactor) : 1;
  return self.scrollY * zoom >= _topContentInset * 0.5;
}

- (void)setSoftEdgeToolbar:(BOOL)enabled {
  if (_softEdgeToolbar == enabled) return;
  _softEdgeToolbar = enabled;
  _projectedColor = _prePinchColor = nil;
  if (!enabled) [self removePinchImage];
  [self.colorSampler notifyPageZoomed:(!enabled && self.pageScale > 1.01)];
  if (self.scrollY > 0) [self.colorSampler notifyScrollOffsetChanged];
}

- (void)setRefractiveGlassToolbar:(BOOL)refractiveGlassToolbar {
  if (_refractiveGlassToolbar == refractiveGlassToolbar) return;
  _refractiveGlassToolbar = refractiveGlassToolbar;
  [self pushTopContentInsetToMainFrame];
}

- (void)goBack {
  [self goBackSkippingFreezeOverlay:NO];
}

- (void)runAfterFreezePinnedOrTimeout:(void (^)(void))action {
  if (!action) return;
  if (_freezeOverlay || _suppressFreezeForActiveNavigation || ![self freezeFrameEligibleForCapture]) {
    action();
    return;
  }
  NSUInteger gen = _freezeGeneration;
  __block BOOL fired = NO;
  void (^fireOnce)(void) = ^{
    if (fired) return;
    fired = YES;
    action();
  };
  _pendingFreezeStartAction = fireOnce;
  __weak SXBrowserTab *weakSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(55 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
    SXBrowserTab *strongSelf = weakSelf;
    if (strongSelf && strongSelf->_freezeGeneration == gen && strongSelf->_pendingFreezeStartAction == fireOnce) {
      strongSelf->_pendingFreezeStartAction = nil;
    }
    fireOnce();
  });
}

- (void)goBackSkippingFreezeOverlay:(BOOL)skipFreeze {
  if (_browser && _browser->CanGoBack()) {
    [self.runtime notifyNavigationBurst];
    [self.colorSampler notifyNavigationStarted];
    self.domEdgeUntrusted = NO;
    [self.domEdgeConfirmedKeys removeAllObjects];
    self.domEdgeColor = nil;
    self.viewportOverlay = NO;
    self.domFixedHeaderColor = nil;
    if (self.fixedHeaderColor != nil) {
      _pendingOriginThemeReset = YES;
    }
    self.estimatedProgress = 0.0;
    [self handleMainFrameNavigationWillStartSuppressingFreeze:skipFreeze];
    if (!skipFreeze) {
      // Back/forward-cache restores swap views within ~1 ms of this call, before any fresh copy could exist:
      // pin the standing copy (identical to the screen) right away.
      [self presentFreezeFrameIfReady];
    }
    __weak SXBrowserTab *weakSelf = self;
    [self runAfterFreezePinnedOrTimeout:^{
      SXBrowserTab *strongSelf = weakSelf;
      if (strongSelf && !strongSelf->_isClosed && strongSelf->_browser && strongSelf->_browser->CanGoBack()) {
        strongSelf->_browser->GoBack();
      }
    }];
  }
}

- (void)goForward {
  [self goForwardSkippingFreezeOverlay:NO];
}

- (void)goForwardSkippingFreezeOverlay:(BOOL)skipFreeze {
  if (_browser && _browser->CanGoForward()) {
    [self.runtime notifyNavigationBurst];
    [self.colorSampler notifyNavigationStarted];
    self.domEdgeUntrusted = NO;
    [self.domEdgeConfirmedKeys removeAllObjects];
    self.domEdgeColor = nil;
    self.viewportOverlay = NO;
    self.domFixedHeaderColor = nil;
    if (self.fixedHeaderColor != nil) {
      _pendingOriginThemeReset = YES;
    }
    self.estimatedProgress = 0.0;
    [self handleMainFrameNavigationWillStartSuppressingFreeze:skipFreeze];
    if (!skipFreeze) {
      // Back/forward-cache restores swap views within ~1 ms of this call, before any fresh copy could exist:
      // pin the standing copy (identical to the screen) right away.
      [self presentFreezeFrameIfReady];
    }
    __weak SXBrowserTab *weakSelf = self;
    [self runAfterFreezePinnedOrTimeout:^{
      SXBrowserTab *strongSelf = weakSelf;
      if (strongSelf && !strongSelf->_isClosed && strongSelf->_browser && strongSelf->_browser->CanGoForward()) {
        strongSelf->_browser->GoForward();
      }
    }];
  }
}

- (NSArray<SXNavigationHistoryEntry *> *)navigationHistoryEntries {
  if (_isClosed || !_browser || !_browser->GetHost()) {
    return @[];
  }
  CefRefPtr<SXHistorySnapshotVisitor> visitor = new SXHistorySnapshotVisitor();
  _browser->GetHost()->GetNavigationEntries(visitor, false);
  return visitor->entries();
}

- (void)goToNavigationOffset:(NSInteger)offset {
  if (offset == 0 || _isClosed || !_browser) {
    return;
  }
  if (offset == -1) {
    [self goBackSkippingFreezeOverlay:NO];
    return;
  }
  if (offset == 1) {
    [self goForwardSkippingFreezeOverlay:NO];
    return;
  }
  if (offset < 0 && !_browser->CanGoBack()) {
    return;
  }
  if (offset > 0 && !_browser->CanGoForward()) {
    return;
  }

  [self.runtime notifyNavigationBurst];
  [self.colorSampler notifyNavigationStarted];
  [self sx_dismissActiveLookUp];
  self.domEdgeUntrusted = NO;
  [self.domEdgeConfirmedKeys removeAllObjects];
  self.domEdgeColor = nil;
  self.viewportOverlay = NO;
  self.domFixedHeaderColor = nil;
  if (self.fixedHeaderColor != nil) {
    _pendingOriginThemeReset = YES;
  }
  self.estimatedProgress = 0.0;
  [self handleMainFrameNavigationWillStartSuppressingFreeze:NO];
  [self presentFreezeFrameIfReady];

  __weak SXBrowserTab *weakSelf = self;
  [self runAfterFreezePinnedOrTimeout:^{
    SXBrowserTab *strongSelf = weakSelf;
    if (!strongSelf || strongSelf->_isClosed || !strongSelf->_browser) {
      return;
    }
    auto fallbackJS = ^{
      SXBrowserTab *inner = weakSelf;
      if (!inner || inner->_isClosed || !inner->_browser) return;
      CefRefPtr<CefFrame> frame = inner->_browser->GetMainFrame();
      if (frame) {
        std::string js = "window.history.go(" + std::to_string((long)offset) + ");";
        frame->ExecuteJavaScript(js, "", 0);
      }
    };
    [strongSelf sendDevToolsMethod:@"Page.getNavigationHistory"
                        paramsJSON:nil
                           timeout:1.5
                        completion:^(BOOL ok, NSString *resultJSON) {
      SXBrowserTab *inner = weakSelf;
      if (!inner || inner->_isClosed || !inner->_browser) return;
      if (!ok || resultJSON.length == 0) {
        fallbackJS();
        return;
      }
      NSData *data = [resultJSON dataUsingEncoding:NSUTF8StringEncoding];
      NSDictionary *dict = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
      if (![dict isKindOfClass:[NSDictionary class]]) {
        fallbackJS();
        return;
      }
      NSNumber *currentIndexNum = dict[@"currentIndex"];
      NSArray *entries = dict[@"entries"];
      if (![currentIndexNum isKindOfClass:[NSNumber class]] || ![entries isKindOfClass:[NSArray class]]) {
        fallbackJS();
        return;
      }
      NSInteger targetIdx = currentIndexNum.integerValue + offset;
      if (targetIdx < 0 || targetIdx >= (NSInteger)entries.count) {
        return;
      }
      NSDictionary *entryDict = entries[targetIdx];
      NSNumber *entryID = [entryDict isKindOfClass:[NSDictionary class]] ? entryDict[@"id"] : nil;
      if (![entryID isKindOfClass:[NSNumber class]]) {
        fallbackJS();
        return;
      }
      NSString *params = [NSString stringWithFormat:@"{\"entryId\":%ld}", (long)entryID.integerValue];
      [inner sendDevToolsMethod:@"Page.navigateToHistoryEntry"
                     paramsJSON:params
                        timeout:1.5
                     completion:^(BOOL navOK, NSString *navJSON) {
        (void)navJSON;
        if (!navOK) {
          fallbackJS();
        }
      }];
    }];
  }];
}

- (void)beginPendingMainFrameReloadSuppressingFreeze:(BOOL)suppressFreeze {
  _pendingMainFrameNavigation = YES;
  self.estimatedProgress = 0.0;
  self.loading = YES;
  [self handleMainFrameNavigationWillStartSuppressingFreeze:suppressFreeze];
  if (!suppressFreeze) {
    [self presentFreezeFrameIfReady];
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didChangeLoadingState:canGoBack:canGoForward:)]) {
    [self.delegate browserTab:self
        didChangeLoadingState:YES
                    canGoBack:self.canGoBack
                 canGoForward:self.canGoForward];
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateProgress:)]) {
    [self.delegate browserTab:self didUpdateProgress:0.0];
  }
}

- (void)reload {
  if (_incognito && [[SXExtensionManager sharedManager] reloadExtensionPageOverlayForTab:self ignoreCache:NO]) {
    return;
  }
  if (_browser) {
    [self beginPendingMainFrameReloadSuppressingFreeze:NO];
    __weak SXBrowserTab *weakSelf = self;
    [self runAfterFreezePinnedOrTimeout:^{
      SXBrowserTab *strongSelf = weakSelf;
      if (strongSelf && !strongSelf->_isClosed && strongSelf->_browser) {
        strongSelf->_browser->Reload();
      }
    }];
  }
}

- (void)reloadIgnoringCache {
  if (_incognito && [[SXExtensionManager sharedManager] reloadExtensionPageOverlayForTab:self ignoreCache:YES]) {
    return;
  }
  if (_browser) {
    [self beginPendingMainFrameReloadSuppressingFreeze:NO];
    __weak SXBrowserTab *weakSelf = self;
    [self runAfterFreezePinnedOrTimeout:^{
      SXBrowserTab *strongSelf = weakSelf;
      if (strongSelf && !strongSelf->_isClosed && strongSelf->_browser) {
        strongSelf->_browser->ReloadIgnoreCache();
      }
    }];
  }
}

- (void)reloadAfterRenderProcessTermination {
  if (!_browser || _isClosed) return;
  CefRefPtr<CefNavigationEntry> entry = _browser->GetHost() ? _browser->GetHost()->GetVisibleNavigationEntry() : nullptr;
  BOOL hasEntry = entry && entry->IsValid() && !entry->GetURL().empty();
  if (hasEntry) {
    [self beginPendingMainFrameReloadSuppressingFreeze:YES];
    _browser->Reload();
  } else if (self.currentURL) {
    [self loadURL:self.currentURL];
  }
}

- (void)terminateUnresponsiveRenderer {
  if (_client) {
    _client->TerminateUnresponsiveRenderer();
  }
}

- (void)stopLoading {
  _pendingMainFrameNavigation = NO;
  if (_browser) {
    _browser->StopLoad();
  }
}

static const void *kSXDockedDevToolsKeyWindowFlag = &kSXDockedDevToolsKeyWindowFlag;
static NSMutableSet<NSString *> *SXSwizzledDevToolsWindowClasses(void) {
  static NSMutableSet<NSString *> *set = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{ set = [NSMutableSet set]; });
  return set;
}

static void SXEnsureBorderlessWindowCanBecomeKey(NSWindow *win) {
  if (!win) return;
  objc_setAssociatedObject(win, kSXDockedDevToolsKeyWindowFlag, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
  Class cls = [win class];
  NSString *clsName = NSStringFromClass(cls);
  NSMutableSet<NSString *> *done = SXSwizzledDevToolsWindowClasses();
  if ([done containsObject:clsName]) return;
  [done addObject:clsName];

  // 1. Allow borderless docked DevTools window to become key and receive clicks/typing
  {
    SEL sel = @selector(canBecomeKeyWindow);
    Method m = class_getInstanceMethod(cls, sel);
    if (m) {
      BOOL (*origIMP)(id, SEL) = (BOOL (*)(id, SEL))method_getImplementation(m);
      IMP newIMP = imp_implementationWithBlock(^BOOL(id selfObj) {
        if ([objc_getAssociatedObject(selfObj, kSXDockedDevToolsKeyWindowFlag) boolValue]) {
          return YES;
        }
        return origIMP ? origIMP(selfObj, sel) : NO;
      });
      if (!class_addMethod(cls, sel, newIMP, method_getTypeEncoding(m))) {
        method_setImplementation(m, newIMP);
      }
    }
  }

  // 2. Prevent Chrome's BrowserWindow minSize / contentMinSize (~300px) from clamping docked frames above the control bar
  {
    SEL sel = @selector(minSize);
    Method m = class_getInstanceMethod(cls, sel);
    if (m) {
      NSSize (*origIMP)(id, SEL) = (NSSize (*)(id, SEL))method_getImplementation(m);
      IMP newIMP = imp_implementationWithBlock(^NSSize(id selfObj) {
        if ([objc_getAssociatedObject(selfObj, kSXDockedDevToolsKeyWindowFlag) boolValue]) {
          return NSMakeSize(100.0, 80.0);
        }
        return origIMP ? origIMP(selfObj, sel) : NSMakeSize(100.0, 80.0);
      });
      if (!class_addMethod(cls, sel, newIMP, method_getTypeEncoding(m))) {
        method_setImplementation(m, newIMP);
      }
    }
  }
  {
    SEL sel = @selector(contentMinSize);
    Method m = class_getInstanceMethod(cls, sel);
    if (m) {
      NSSize (*origIMP)(id, SEL) = (NSSize (*)(id, SEL))method_getImplementation(m);
      IMP newIMP = imp_implementationWithBlock(^NSSize(id selfObj) {
        if ([objc_getAssociatedObject(selfObj, kSXDockedDevToolsKeyWindowFlag) boolValue]) {
          return NSMakeSize(100.0, 80.0);
        }
        return origIMP ? origIMP(selfObj, sel) : NSMakeSize(100.0, 80.0);
      });
      if (!class_addMethod(cls, sel, newIMP, method_getTypeEncoding(m))) {
        method_setImplementation(m, newIMP);
      }
    }
  }

  // 3. Bypass screen/titlebar frame clamping when docked inside the browser window
  {
    SEL sel = @selector(constrainFrameRect:toScreen:);
    Method m = class_getInstanceMethod(cls, sel);
    if (m) {
      NSRect (*origIMP)(id, SEL, NSRect, NSScreen *) = (NSRect (*)(id, SEL, NSRect, NSScreen *))method_getImplementation(m);
      IMP newIMP = imp_implementationWithBlock(^NSRect(id selfObj, NSRect frameRect, NSScreen *screen) {
        if ([objc_getAssociatedObject(selfObj, kSXDockedDevToolsKeyWindowFlag) boolValue]) {
          return frameRect;
        }
        return origIMP ? origIMP(selfObj, sel, frameRect, screen) : frameRect;
      });
      if (!class_addMethod(cls, sel, newIMP, method_getTypeEncoding(m))) {
        method_setImplementation(m, newIMP);
      }
    }
  }
}

static void SXApplyDockedDevToolsCornerMask(NSWindow *devWindow, SXDevToolsDockMode mode, NSSize size) {
  if (!devWindow) return;
  NSView *cv = devWindow.contentView;
  if (!cv) return;
  cv.wantsLayer = YES;
  CALayer *layer = cv.layer;
  if (!layer) return;

  if (mode == SXDevToolsDockSeparate || size.width < 10 || size.height < 10) {
    layer.mask = nil;
    return;
  }

  CGFloat r = 16.0;
  CGFloat rBL = (mode == SXDevToolsDockBottom || mode == SXDevToolsDockLeft) ? r : 0.0;
  CGFloat rBR = (mode == SXDevToolsDockBottom || mode == SXDevToolsDockRight) ? r : 0.0;
  CGFloat w = size.width;
  CGFloat h = size.height;

  CGMutablePathRef path = CGPathCreateMutable();
  // Start at top-left (non-flipped layer coords: y = h is top, y = 0 is bottom)
  CGPathMoveToPoint(path, NULL, 0, h);
  CGPathAddLineToPoint(path, NULL, w, h);
  if (rBR > 0) {
    CGPathAddLineToPoint(path, NULL, w, rBR);
    CGPathAddArcToPoint(path, NULL, w, 0, w - rBR, 0, rBR);
  } else {
    CGPathAddLineToPoint(path, NULL, w, 0);
  }
  if (rBL > 0) {
    CGPathAddLineToPoint(path, NULL, rBL, 0);
    CGPathAddArcToPoint(path, NULL, 0, 0, 0, rBL, rBL);
  } else {
    CGPathAddLineToPoint(path, NULL, 0, 0);
  }
  CGPathCloseSubpath(path);

  CAShapeLayer *mask = [layer.mask isKindOfClass:[CAShapeLayer class]]
                           ? (CAShapeLayer *)layer.mask
                           : [CAShapeLayer layer];
  mask.frame = CGRectMake(0, 0, w, h);
  mask.path = path;
  layer.mask = mask;
  CGPathRelease(path);
}

- (void)devToolsNativeWindowWillClose:(NSNotification *)notification {
  if (notification.object == self.devToolsWindow) {
    [self handleDevToolsClosed];
  }
}

- (SXDevToolsDockMode)resolvedPreferredDevToolsDockMode {
  NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
  if ([ud boolForKey:@"Safarium.Pref.DevSeparateDevTools"]) {
    return SXDevToolsDockSeparate;
  }
  if ([ud objectForKey:@"Safarium.Pref.DevToolsDockMode"] != nil) {
    NSInteger saved = [ud integerForKey:@"Safarium.Pref.DevToolsDockMode"];
    if (saved == SXDevToolsDockLeft || saved == SXDevToolsDockRight || saved == SXDevToolsDockBottom) {
      return (SXDevToolsDockMode)saved;
    }
  }
  return SXDevToolsDockBottom;
}

- (void)ensureDockedViewsInstalledForMode:(SXDevToolsDockMode)mode {
  NSString *hostTitle = self.currentURL.host.length > 0 ? self.currentURL.host : (self.title.length > 0 ? self.title : @"Page");
  NSString *barTitle = [NSString stringWithFormat:@"Web Inspector — %@", hostTitle];

  if (!self.hostView.devToolsContainer) {
    NSView *container = [[NSView alloc] initWithFrame:NSZeroRect];
    container.wantsLayer = YES;
    [self.hostView addSubview:container];
    self.hostView.devToolsContainer = container;
  }
  if (!self.hostView.devToolsControlBar) {
    SXDevToolsControlBarView *bar = [[SXDevToolsControlBarView alloc] initWithFrame:NSZeroRect showCloseButton:YES];
    bar.ownerTab = self;
    [self.hostView addSubview:bar];
    self.hostView.devToolsControlBar = bar;
  }
  if (!self.hostView.devToolsSplitter) {
    SXDevToolsSplitterView *splitter = [[SXDevToolsSplitterView alloc] initWithFrame:NSZeroRect];
    splitter.hostView = self.hostView;
    [self.hostView addSubview:splitter];
    self.hostView.devToolsSplitter = splitter;
  }

  self.hostView.devToolsDockMode = mode;
  self.hostView.devToolsDocked = YES;
  self.hostView.devToolsControlBar.inspectorTitle = barTitle;
  [self.hostView.devToolsControlBar updateActiveMode:mode];
  [self.hostView syncLayoutAndVisibility];
  [self handleHostViewFrameChanged];
}

- (void)removeDockedViewsFromHost {
  if (!self.hostView.devToolsDocked) return;
  self.hostView.devToolsDocked = NO;
  [self.hostView.devToolsContainer removeFromSuperview];
  [self.hostView.devToolsControlBar removeFromSuperview];
  [self.hostView.devToolsSplitter removeFromSuperview];
  self.hostView.devToolsContainer = nil;
  self.hostView.devToolsControlBar = nil;
  self.hostView.devToolsSplitter = nil;
  [self.hostView syncLayoutAndVisibility];
  [self handleHostViewFrameChanged];
}

- (void)removeSeparateTitlebarAccessoryFromWindow:(NSWindow *)win {
  if (self.devToolsTitlebarAccessory && win) {
    NSUInteger idx = [win.titlebarAccessoryViewControllers indexOfObject:self.devToolsTitlebarAccessory];
    if (idx != NSNotFound) {
      [win removeTitlebarAccessoryViewControllerAtIndex:idx];
    }
  }
  self.devToolsTitlebarAccessory = nil;
}

- (void)installSeparateTitlebarAccessoryOnWindow:(NSWindow *)win {
  [self removeSeparateTitlebarAccessoryFromWindow:win];
  if (!win) return;
  NSTitlebarAccessoryViewController *acc = [[NSTitlebarAccessoryViewController alloc] init];
  SXDevToolsControlBarView *bar = [[SXDevToolsControlBarView alloc] initWithFrame:NSMakeRect(0, 0, 122, 26) showCloseButton:NO];
  bar.ownerTab = self;
  [bar updateActiveMode:SXDevToolsDockSeparate];
  acc.view = bar;
  acc.layoutAttribute = NSLayoutAttributeTrailing;
  [win addTitlebarAccessoryViewController:acc];
  self.devToolsTitlebarAccessory = acc;
}

- (void)applyDockModeToCurrentDevToolsWindow {
  NSWindow *devWindow = self.devToolsWindow;
  if (!devWindow) return;

  NSString *hostTitle = self.currentURL.host.length > 0 ? self.currentURL.host : (self.title.length > 0 ? self.title : @"Page");
  if (self.devToolsDockMode == SXDevToolsDockSeparate) {
    if (self.devToolsMouseMonitor) {
      [NSEvent removeMonitor:self.devToolsMouseMonitor];
      self.devToolsMouseMonitor = nil;
    }
    [self observeDevToolsHostWindow:nil];
    if (devWindow.parentWindow) {
      [devWindow.parentWindow removeChildWindow:devWindow];
    }
    [self removeDockedViewsFromHost];

    objc_setAssociatedObject(devWindow, kSXDockedDevToolsKeyWindowFlag, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    NSWindowStyleMask restoredStyle = self.originalDevToolsStyleMask;
    if (restoredStyle == 0 || restoredStyle == NSWindowStyleMaskBorderless) {
      restoredStyle = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                      NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    }
    devWindow.styleMask = restoredStyle;
    devWindow.opaque = YES;
    devWindow.backgroundColor = [NSColor windowBackgroundColor];
    devWindow.minSize = NSMakeSize(420.0, 260.0);
    devWindow.contentMinSize = NSMakeSize(420.0, 260.0);
    SXApplyDockedDevToolsCornerMask(devWindow, SXDevToolsDockSeparate, NSZeroSize);
    devWindow.hasShadow = YES;
    devWindow.movable = YES;
    devWindow.titleVisibility = NSWindowTitleVisible;
    devWindow.titlebarAppearsTransparent = NO;
    devWindow.ignoresMouseEvents = NO;
    devWindow.alphaValue = 1.0;
    devWindow.title = [NSString stringWithFormat:@"Web Inspector — %@", hostTitle];
    // The dock buttons live at the start of the DevTools tab bar (SXDevToolsTheme.h), as in Safari's detached inspector.
    [self removeSeparateTitlebarAccessoryFromWindow:devWindow];

    NSWindow *mainWin = self.hostView.window ?: NSApp.keyWindow;
    if (mainWin) {
      NSRect mf = mainWin.frame;
      NSRect df = NSMakeRect(mf.origin.x + 48, fmax(40, mf.origin.y + 36), 980, 680);
      [devWindow setFrame:df display:YES];
    }
    [devWindow makeKeyAndOrderFront:nil];
  } else {
    [self removeSeparateTitlebarAccessoryFromWindow:devWindow];
    [self ensureDockedViewsInstalledForMode:self.devToolsDockMode];

    SXEnsureBorderlessWindowCanBecomeKey(devWindow);
    devWindow.styleMask = NSWindowStyleMaskBorderless;
    devWindow.opaque = NO;
    devWindow.backgroundColor = [NSColor clearColor];
    devWindow.minSize = NSMakeSize(100.0, 80.0);
    devWindow.contentMinSize = NSMakeSize(100.0, 80.0);
    devWindow.hasShadow = NO;
    devWindow.movable = NO;
    devWindow.acceptsMouseMovedEvents = YES;
    devWindow.ignoresMouseEvents = NO;
    devWindow.titleVisibility = NSWindowTitleHidden;
    devWindow.titlebarAppearsTransparent = YES;
    devWindow.collectionBehavior =
        NSWindowCollectionBehaviorTransient |
        NSWindowCollectionBehaviorIgnoresCycle |
        NSWindowCollectionBehaviorFullScreenAuxiliary;
    devWindow.excludedFromWindowsMenu = YES;

    NSWindow *mainWin = self.hostView.window ?: NSApp.keyWindow;
    if (mainWin) {
      [self observeDevToolsHostWindow:mainWin];
      if (devWindow.parentWindow != mainWin) {
        [mainWin addChildWindow:devWindow ordered:NSWindowAbove];
      }
    }

    if (!self.devToolsMouseMonitor) {
      __weak SXBrowserTab *weakSelf = self;
      self.devToolsMouseMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)
                                                                        handler:^NSEvent * _Nullable(NSEvent *ev) {
        SXBrowserTab *s = weakSelf;
        if (!s || s.devToolsDockMode == SXDevToolsDockSeparate || !s.devToolsWindow) return ev;
        if (ev.window == s.devToolsWindow && !s.devToolsWindow.isKeyWindow) {
          [s.devToolsWindow makeKeyWindow];
        }
        return ev;
      }];
    }

    [self syncDockedDevToolsWindowFrame];
    [devWindow makeKeyAndOrderFront:nil];
    __weak SXBrowserTab *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.10 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
      [weakSelf syncDockedDevToolsWindowFrame];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.30 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
      [weakSelf syncDockedDevToolsWindowFrame];
    });
  }
  [self pushDevToolsDockStateToFrontend];
}

- (void)noteDevToolsFrontendBrowser:(CefRefPtr<CefBrowser>)browser {
  _devToolsFrontendBrowser = browser;
}

- (void)pushDevToolsDockStateToFrontend {
  if (!_devToolsFrontendBrowser) return;
  CefRefPtr<CefFrame> frame = _devToolsFrontendBrowser->GetMainFrame();
  if (!frame) return;
  const char *mode = "bottom";
  switch (self.devToolsDockMode) {
    case SXDevToolsDockLeft: mode = "left"; break;
    case SXDevToolsDockRight: mode = "right"; break;
    case SXDevToolsDockSeparate: mode = "separate"; break;
    default: break;
  }
  std::string js = std::string("window.__sxDevToolsDock && window.__sxDevToolsDock('") + mode + "');";
  frame->ExecuteJavaScript(js, frame->GetURL(), 0);
}

- (void)handleDevToolsFrontendAction:(NSString *)action {
  if (_isClosed || !self.devToolsWindow) return;
  if ([action isEqualToString:@"close"]) {
    [self closeDevTools];
  } else if ([action isEqualToString:@"left"]) {
    [self setDevToolsDockMode:SXDevToolsDockLeft];
  } else if ([action isEqualToString:@"bottom"]) {
    [self setDevToolsDockMode:SXDevToolsDockBottom];
  } else if ([action isEqualToString:@"right"]) {
    [self setDevToolsDockMode:SXDevToolsDockRight];
  } else if ([action isEqualToString:@"separate"]) {
    [self setDevToolsDockMode:SXDevToolsDockSeparate];
  }
}

- (void)setDevToolsDockMode:(SXDevToolsDockMode)mode {
  NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
  BOOL isSep = (mode == SXDevToolsDockSeparate);
  [ud setBool:isSep forKey:@"Safarium.Pref.DevSeparateDevTools"];
  if (!isSep) {
    [ud setInteger:mode forKey:@"Safarium.Pref.DevToolsDockMode"];
  }
  _devToolsDockMode = mode;
  if (self.devToolsWindow) {
    [self applyDockModeToCurrentDevToolsWindow];
  } else if (!isSep && self.hostView.devToolsDocked) {
    [self ensureDockedViewsInstalledForMode:mode];
  }
}

- (void)handleDevToolsCreatedWithWindow:(NSWindow *)devWindow {
  if (!devWindow || _isClosed) return;
  if (self.devToolsWindow == devWindow) {
    [self syncDockedDevToolsWindowFrame];
    return;
  }
  [self.devToolsCaptureTimer invalidate];
  self.devToolsCaptureTimer = nil;

  self.devToolsWindow = devWindow;
  self.originalDevToolsStyleMask = devWindow.styleMask;
  [[NSNotificationCenter defaultCenter] addObserver:self
                                           selector:@selector(devToolsNativeWindowWillClose:)
                                               name:NSWindowWillCloseNotification
                                             object:devWindow];
  // Anything else that moves the docked inspector (Chromium restoring its own window placement, AppKit dragging a
  // child window along with a resizing parent) leaves it floating over the page; put it back on its slot.
  [[NSNotificationCenter defaultCenter] addObserver:self
                                           selector:@selector(dockedDevToolsWindowFrameDidChange:)
                                               name:NSWindowDidMoveNotification
                                             object:devWindow];
  [[NSNotificationCenter defaultCenter] addObserver:self
                                           selector:@selector(dockedDevToolsWindowFrameDidChange:)
                                               name:NSWindowDidResizeNotification
                                             object:devWindow];
  [self applyDockModeToCurrentDevToolsWindow];
}

- (void)observeDevToolsHostWindow:(NSWindow *)win {
  if (self.observedHostWindow == win) return;
  NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
  NSArray<NSNotificationName> *names = @[ NSWindowDidMoveNotification, NSWindowDidResizeNotification,
                                          NSWindowDidEndLiveResizeNotification, NSWindowDidChangeScreenNotification ];
  if (self.observedHostWindow) {
    for (NSNotificationName n in names) [nc removeObserver:self name:n object:self.observedHostWindow];
  }
  self.observedHostWindow = win;
  if (win) {
    for (NSNotificationName n in names) [nc addObserver:self selector:@selector(syncDockedDevToolsWindowFrame) name:n object:win];
  }
}

- (void)dockedDevToolsWindowFrameDidChange:(NSNotification *)note {
  if (_applyingDockedDevToolsFrame || note.object != self.devToolsWindow) return;
  if (self.devToolsDockMode == SXDevToolsDockSeparate || !self.hostView.devToolsDocked) return;
  // Rate-limited, in case something keeps fighting the frame: at most 10 corrections a second.
  CFTimeInterval now = CACurrentMediaTime();
  if (now - _devToolsCorrectionWindowStart > 1.0) {
    _devToolsCorrectionWindowStart = now;
    _devToolsCorrectionCount = 0;
  }
  if (++_devToolsCorrectionCount > 10) return;
  NSLog(@"[Safarium] docked DevTools window moved to %@ outside our sync; snapping it back",
        NSStringFromRect(self.devToolsWindow.frame));
  if (getenv("SAFARIUM_SCROLL_DEBUG")) {
    FILE *f = fopen("/tmp/safarium-scroll.log", "a");
    if (f) {
      fprintf(f, "dtsnap frame=%s t=%.4f\n", NSStringFromRect(self.devToolsWindow.frame).UTF8String, CACurrentMediaTime());
      fclose(f);
    }
  }
  __weak SXBrowserTab *weakSelf = self;
  dispatch_async(dispatch_get_main_queue(), ^{
    [weakSelf syncDockedDevToolsWindowFrame];
  });
}

- (void)syncDockedDevToolsWindowFrame {
  if (self.devToolsDockMode == SXDevToolsDockSeparate || !self.devToolsWindow || !self.hostView.devToolsDocked || !self.hostView.devToolsContainer) {
    return;
  }
  NSWindow *mainWin = self.hostView.window;
  if (!mainWin || !_tabActiveState || self.hostView.isHidden || !mainWin.isVisible || mainWin.isMiniaturized) {
    if (self.devToolsWindow.parentWindow) {
      [self.devToolsWindow.parentWindow removeChildWindow:self.devToolsWindow];
    }
    [self.devToolsWindow setAlphaValue:0.0];
    [self.devToolsWindow setIgnoresMouseEvents:YES];
    [self.devToolsWindow orderOut:nil];
    return;
  }
  SXEnsureBorderlessWindowCanBecomeKey(self.devToolsWindow);
  if (self.devToolsWindow.styleMask != NSWindowStyleMaskBorderless) {
    self.devToolsWindow.styleMask = NSWindowStyleMaskBorderless;
    self.devToolsWindow.opaque = NO;
    self.devToolsWindow.backgroundColor = [NSColor clearColor];
    self.devToolsWindow.minSize = NSMakeSize(100.0, 80.0);
    self.devToolsWindow.contentMinSize = NSMakeSize(100.0, 80.0);
    self.devToolsWindow.hasShadow = NO;
    self.devToolsWindow.movable = NO;
  }
  self.devToolsWindow.acceptsMouseMovedEvents = YES;
  if (self.devToolsWindow.parentWindow != mainWin) {
    [self.devToolsWindow.parentWindow removeChildWindow:self.devToolsWindow];
    [mainWin addChildWindow:self.devToolsWindow ordered:NSWindowAbove];
  }
  // The tab can change windows (tab moved to another window, fullscreen video and back): follow the one it is in.
  [self observeDevToolsHostWindow:mainWin];
  NSRect rectInWin = [self.hostView.devToolsContainer convertRect:self.hostView.devToolsContainer.bounds toView:nil];
  NSRect rectScreen = [mainWin convertRectToScreen:rectInWin];
  // Snap to integer points so Chromium's compositor surface & rounded corner mask stay razor-sharp
  rectScreen = NSMakeRect(round(rectScreen.origin.x),
                          round(rectScreen.origin.y),
                          round(rectScreen.size.width),
                          round(rectScreen.size.height));
  if (rectScreen.size.width >= 20 && rectScreen.size.height >= 20) {
    if (!NSEqualRects(self.devToolsWindow.frame, rectScreen)) {
      // Not -setFrame:display:animate: — even with NO it asks WindowServer which Spaces the window is on
      // (~1 ms of IPC), once per splitter drag step.
      _applyingDockedDevToolsFrame = YES;
      [self.devToolsWindow setFrame:rectScreen display:YES];
      _applyingDockedDevToolsFrame = NO;
    }
    SXApplyDockedDevToolsCornerMask(self.devToolsWindow, self.devToolsDockMode, rectScreen.size);
    if (self.devToolsWindow.alphaValue != 1.0) [self.devToolsWindow setAlphaValue:1.0];
    if (self.devToolsWindow.ignoresMouseEvents) [self.devToolsWindow setIgnoresMouseEvents:NO];
  }
}

- (void)handleDevToolsClosed {
  _devToolsFrontendBrowser = nullptr;
  [self.devToolsCaptureTimer invalidate];
  self.devToolsCaptureTimer = nil;
  if (self.devToolsMouseMonitor) {
    [NSEvent removeMonitor:self.devToolsMouseMonitor];
    self.devToolsMouseMonitor = nil;
  }
  if (_client) {
    _client->SetDevToolsOpen(false);
  }
  [self observeDevToolsHostWindow:nil];
  [self removeDockedViewsFromHost];
  if (self.devToolsWindow) {
    NSWindow *w = self.devToolsWindow;
    self.devToolsWindow = nil;
    self.devToolsWindowDelegate = nil;
    [self removeSeparateTitlebarAccessoryFromWindow:w];
    objc_setAssociatedObject(w, kSXDockedDevToolsKeyWindowFlag, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [[NSNotificationCenter defaultCenter] removeObserver:self name:NSWindowWillCloseNotification object:w];
    [[NSNotificationCenter defaultCenter] removeObserver:self name:NSWindowDidMoveNotification object:w];
    [[NSNotificationCenter defaultCenter] removeObserver:self name:NSWindowDidResizeNotification object:w];
    if (w.parentWindow) {
      [w.parentWindow removeChildWindow:w];
    }
    w.delegate = nil;
  }
}

- (void)closeDevTools {
  if (_browser && _browser->GetHost() && _browser->GetHost()->HasDevTools()) {
    _browser->GetHost()->CloseDevTools();
  }
  [self handleDevToolsClosed];
}

- (void)showDevTools {
  [self showDevToolsAtPoint:NSZeroPoint];
}

- (void)startPollingForDevToolsWindowExcluding:(NSSet<NSWindow *> *)existingWindows {
  [self.devToolsCaptureTimer invalidate];
  __weak SXBrowserTab *weakSelf = self;
  __block int attempts = 0;
  self.devToolsCaptureTimer = [NSTimer scheduledTimerWithTimeInterval:0.02
                                                              repeats:YES
                                                                block:^(NSTimer *timer) {
    SXBrowserTab *strongSelf = weakSelf;
    if (!strongSelf || strongSelf->_isClosed || strongSelf.devToolsWindow != nil) {
      [timer invalidate];
      if (strongSelf) strongSelf.devToolsCaptureTimer = nil;
      return;
    }
    attempts++;
    for (NSWindow *win in NSApp.windows) {
      if ([existingWindows containsObject:win]) continue;
      if ([win isKindOfClass:[NSPanel class]]) continue;
      NSString *cls = NSStringFromClass([win class]);
      NSString *title = win.title ?: @"";
      BOOL isChromeDevWin = [cls containsString:@"NativeWidget"] ||
                            [cls containsString:@"Browser"] ||
                            [cls containsString:@"Chrome"] ||
                            [title rangeOfString:@"DevTools" options:NSCaseInsensitiveSearch].location != NSNotFound;
      if (isChromeDevWin && win.frame.size.width > 100 && win.frame.size.height > 100) {
        [timer invalidate];
        strongSelf.devToolsCaptureTimer = nil;
        [strongSelf handleDevToolsCreatedWithWindow:win];
        return;
      }
    }
    if (attempts >= 100) {
      [timer invalidate];
      strongSelf.devToolsCaptureTimer = nil;
    }
  }];
}

- (void)showDevToolsAtPoint:(NSPoint)point {
  if (!_browser || !_browser->GetHost()) {
    return;
  }

  SXDevToolsDockMode desiredMode = [self resolvedPreferredDevToolsDockMode];
  CefPoint inspectAt((int)std::round(point.x), (int)std::round(point.y));

  if (_browser->GetHost()->HasDevTools()) {
    if (self.devToolsDockMode != desiredMode) {
      [self setDevToolsDockMode:desiredMode];
    } else if (desiredMode == SXDevToolsDockSeparate && self.devToolsWindow) {
      [self.devToolsWindow makeKeyAndOrderFront:nil];
    } else {
      [self syncDockedDevToolsWindowFrame];
    }
    if (point.x > 0 || point.y > 0) {
      CefWindowInfo dummyWin;
      dummyWin.parent_view = nullptr;
      dummyWin.runtime_style = CEF_RUNTIME_STYLE_CHROME;
      CefBrowserSettings dummySettings;
      _browser->GetHost()->ShowDevTools(dummyWin, nullptr, dummySettings, inspectAt);
    }
    return;
  }

  if (_client) {
    _client->SetDevToolsOpen(true);
  }
  _devToolsDockMode = desiredMode;

  NSSet<NSWindow *> *beforeWindows = [NSSet setWithArray:NSApp.windows];

  if (desiredMode != SXDevToolsDockSeparate) {
    [self ensureDockedViewsInstalledForMode:desiredMode];
  }

  [self startPollingForDevToolsWindowExcluding:beforeWindows];

  CefWindowInfo devWin;
  devWin.parent_view = nullptr;
  devWin.runtime_style = CEF_RUNTIME_STYLE_CHROME;
  CefBrowserSettings devSettings;
  CefRefPtr<CefClient> devClient = new SXDevToolsClient(self);
  _browser->GetHost()->ShowDevTools(devWin, devClient, devSettings, inspectAt);
}

namespace {
class SXPdfPrintCallback : public CefPdfPrintCallback {
 public:
  explicit SXPdfPrintCallback(void (^completion)(BOOL)) : completion_([completion copy]) {}
  void OnPdfPrintFinished(const CefString& path, bool ok) override {
    (void)path;
    if (completion_) {
      void (^cb)(BOOL) = completion_;
      dispatch_async(dispatch_get_main_queue(), ^{
        cb(ok ? YES : NO);
      });
    }
  }
 private:
  void (^completion_)(BOOL);
  IMPLEMENT_REFCOUNTING(SXPdfPrintCallback);
};

class SXPageSourceVisitor : public CefStringVisitor {
 public:
  explicit SXPageSourceVisitor(void (^completion)(NSString * _Nullable))
      : completion_([completion copy]) {}
  void Visit(const CefString& string) override {
    if (!completion_) return;
    std::string utf8 = string.ToString();
    NSString *html = [[NSString alloc] initWithBytes:utf8.data()
                                              length:utf8.size()
                                            encoding:NSUTF8StringEncoding];
    if (!html) {
      html = [NSString stringWithUTF8String:utf8.c_str()] ?: @"";
    }
    void (^cb)(NSString * _Nullable) = completion_;
    dispatch_async(dispatch_get_main_queue(), ^{
      cb(html);
    });
  }
 private:
  void (^completion_)(NSString * _Nullable);
  IMPLEMENT_REFCOUNTING(SXPageSourceVisitor);
};
}  // namespace

- (void)executeJavaScript:(NSString *)script {
  if (!_browser || script.length == 0) {
    return;
  }
  CefRefPtr<CefFrame> mainFrame = _browser->GetMainFrame();
  if (mainFrame && mainFrame->IsValid()) {
    mainFrame->ExecuteJavaScript(CefString(script.UTF8String), mainFrame->GetURL(), 0);
  }
}

- (void)executeJavaScriptInAllFrames:(NSString *)script {
  if (script.length == 0) {
    return;
  }
  CefString js(script.UTF8String);
  if (_browser) {
    std::vector<CefString> ids;
    _browser->GetFrameIdentifiers(ids);
    for (const auto& fid : ids) {
      CefRefPtr<CefFrame> f = _browser->GetFrameByIdentifier(fid);
      if (f && f->IsValid()) {
        f->ExecuteJavaScript(js, f->GetURL(), 0);
      }
    }
  }
  if (_authPopupBrowser) {
    std::vector<CefString> pids;
    _authPopupBrowser->GetFrameIdentifiers(pids);
    for (const auto& fid : pids) {
      CefRefPtr<CefFrame> f = _authPopupBrowser->GetFrameByIdentifier(fid);
      if (f && f->IsValid()) {
        f->ExecuteJavaScript(js, f->GetURL(), 0);
      }
    }
  }
}

- (void)executeJavaScriptInAuthPopup:(NSString *)script {
  if (!_authPopupBrowser || script.length == 0) {
    return;
  }
  CefString js(script.UTF8String);
  std::vector<CefString> ids;
  _authPopupBrowser->GetFrameIdentifiers(ids);
  for (const auto& fid : ids) {
    CefRefPtr<CefFrame> f = _authPopupBrowser->GetFrameByIdentifier(fid);
    if (f && f->IsValid()) {
      f->ExecuteJavaScript(js, f->GetURL(), 0);
    }
  }
}

- (BOOL)hasActiveAuthPopup {
  return _authPopupBrowser != nullptr;
}

- (void)closeAuthPopup {
  [self dismissAuthPopupWindow];
  CefRefPtr<CefBrowser> popup = _authPopupBrowser;
  _authPopupBrowser = nullptr;
  _authPopupClient = nullptr;
  self.activeAuthPopupURL = nil;
  if (popup && popup->GetHost()) {
    popup->GetHost()->SetFocus(false);
    NSView *cefView = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(popup->GetHost()->GetWindowHandle());
    if (cefView && cefView.superview) {
      [cefView removeFromSuperview];
    }
    popup->GetHost()->CloseBrowser(true);
  }
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)printPage {
  if (!_browser || !_browser->GetHost()) {
    return;
  }
  _browser->GetHost()->Print();
}

- (void)exportToPDFAtPath:(NSString *)filePath
               completion:(nullable void (^)(BOOL success))completion {
  if (!_browser || !_browser->GetHost() || filePath.length == 0) {
    if (completion) {
      dispatch_async(dispatch_get_main_queue(), ^{ completion(NO); });
    }
    return;
  }
  CefPdfPrintSettings settings;
  settings.print_background = 1;
  settings.prefer_css_page_size = 1;
  CefRefPtr<CefPdfPrintCallback> cb = new SXPdfPrintCallback(completion);
  _browser->GetHost()->PrintToPDF(CefString(filePath.UTF8String), settings, cb);
}

- (void)getPageSourceWithCompletion:(void (^)(NSString * _Nullable htmlSource))completion {
  if (!completion) return;
  if (_isClosed || !_browser) {
    dispatch_async(dispatch_get_main_queue(), ^{ completion(nil); });
    return;
  }
  CefRefPtr<CefBrowser> targetBrowser = _browser;
  void (^cb)(NSString * _Nullable) = [completion copy];
  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      ^(CefRefPtr<CefBrowser> b) {
        CefRefPtr<CefFrame> mainFrame = b ? b->GetMainFrame() : nullptr;
        if (!mainFrame || !mainFrame->IsValid()) {
          dispatch_async(dispatch_get_main_queue(), ^{ cb(nil); });
          return;
        }
        mainFrame->GetSource(new SXPageSourceVisitor(cb));
      },
      targetBrowser)));
}

static NSString *SXSanitizedSaveFileBaseName(NSString * _Nullable title, NSURL * _Nullable url) {
  NSString *candidate = [title stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
  if (candidate.length == 0) {
    NSString *last = url.lastPathComponent;
    if (last.length > 0 && ![last isEqualToString:@"/"]) {
      candidate = last;
    } else if (url.host.length > 0) {
      candidate = url.host;
    } else {
      candidate = @"Untitled";
    }
  }
  NSString *ext = candidate.pathExtension.lowercaseString;
  if ([ext isEqualToString:@"html"] || [ext isEqualToString:@"htm"] || [ext isEqualToString:@"pdf"]) {
    NSString *stripped = [candidate stringByDeletingPathExtension];
    if (stripped.length > 0) candidate = stripped;
  }
  NSMutableCharacterSet *illegal = [NSMutableCharacterSet characterSetWithCharactersInString:@"/:\\?%*|\"<>"];
  [illegal formUnionWithCharacterSet:[NSCharacterSet controlCharacterSet]];
  [illegal formUnionWithCharacterSet:[NSCharacterSet newlineCharacterSet]];
  NSArray<NSString *> *parts = [candidate componentsSeparatedByCharactersInSet:illegal];
  NSString *clean = [[parts componentsJoinedByString:@"-"]
      stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
  while ([clean hasPrefix:@"."]) {
    clean = [clean substringFromIndex:1];
  }
  if (clean.length > 120) {
    clean = [clean substringToIndex:120];
  }
  return clean.length > 0 ? clean : @"Untitled";
}

- (void)savePageWithPanelForWindow:(nullable NSWindow *)window
                        completion:(nullable void (^)(BOOL saved, NSURL * _Nullable savedURL))completion {
  if (_isClosed || !_browser) {
    if (completion) {
      dispatch_async(dispatch_get_main_queue(), ^{ completion(NO, nil); });
    }
    return;
  }

  dispatch_block_t presentPanel = ^{
    if (self->_isClosed || !self->_browser) {
      if (completion) completion(NO, nil);
      return;
    }
    NSSavePanel *panel = [NSSavePanel savePanel];
    panel.canCreateDirectories = YES;
    panel.extensionHidden = NO;
    NSString *baseName = SXSanitizedSaveFileBaseName(self.title, self.currentURL);
    panel.nameFieldStringValue = [baseName stringByAppendingPathExtension:@"html"];
    if (@available(macOS 11.0, *)) {
      panel.allowedContentTypes = @[UTTypeHTML];
    } else {
      panel.allowedFileTypes = @[@"html", @"htm"];
    }
    SXSaveFormatAccessoryController *accessory = [[SXSaveFormatAccessoryController alloc] initWithPanel:panel];
    panel.accessoryView = accessory.accessoryView;

    __weak SXBrowserTab *weakSelf = self;
    void (^handleResult)(NSModalResponse) = ^(NSModalResponse response) {
      SXBrowserTab *strongSelf = weakSelf;
      // Keep accessory alive until panel finishes.
      BOOL isPDF = (accessory.formatPopup.indexOfSelectedItem == 1);
      if (response != NSModalResponseOK || !panel.URL || !strongSelf || strongSelf->_isClosed) {
        if (completion) completion(NO, nil);
        return;
      }
      NSURL *destURL = panel.URL;
      if (isPDF || [destURL.pathExtension.lowercaseString isEqualToString:@"pdf"]) {
        [strongSelf exportToPDFAtPath:destURL.path completion:^(BOOL success) {
          if (completion) completion(success, success ? destURL : nil);
        }];
      } else {
        [strongSelf getPageSourceWithCompletion:^(NSString * _Nullable htmlSource) {
          if (!htmlSource) {
            if (completion) completion(NO, nil);
            return;
          }
          NSError *writeErr = nil;
          BOOL ok = [htmlSource writeToURL:destURL
                                atomically:YES
                                  encoding:NSUTF8StringEncoding
                                     error:&writeErr];
          if (completion) completion(ok, ok ? destURL : nil);
        }];
      }
    };

    NSWindow *targetWindow = window ?: self.hostView.window;
    if (targetWindow && targetWindow.isVisible) {
      [panel beginSheetModalForWindow:targetWindow completionHandler:handleResult];
    } else {
      NSModalResponse resp = [panel runModal];
      handleResult(resp);
    }
  };

  if ([NSThread isMainThread]) {
    presentPanel();
  } else {
    dispatch_async(dispatch_get_main_queue(), presentPanel);
  }
}

- (void)setAudioMuted:(BOOL)muted {
  BOOL was = self.isAudioMuted;
  _autoMutedForBackgroundLoad = NO;
  if (!_browser || !_browser->GetHost()) {
    return;
  }
  _browser->GetHost()->SetAudioMuted(muted ? true : false);
  if (was != self.isAudioMuted) [self notifyAudioStateChanged];
}

- (BOOL)isAudioMuted {
  if (!_browser || !_browser->GetHost() || _autoMutedForBackgroundLoad) {
    return NO;
  }
  return _browser->GetHost()->IsAudioMuted() ? YES : NO;
}

- (BOOL)isPlayingAudio {
  return _audibleFrameIDs.count > 0;
}

- (void)handleFrame:(NSString *)frameID audible:(BOOL)audible {
  if (_isClosed || frameID.length == 0) return;
  BOOL was = _audibleFrameIDs.count > 0;
  if (audible) {
    if (!_audibleFrameIDs) _audibleFrameIDs = [NSMutableSet set];
    [_audibleFrameIDs addObject:frameID];
  } else {
    [_audibleFrameIDs removeObject:frameID];
  }
  if (was != (_audibleFrameIDs.count > 0)) [self notifyAudioStateChanged];
}

- (void)clearAudibleFrames {
  if (_audibleFrameIDs.count == 0) return;
  [_audibleFrameIDs removeAllObjects];
  [self notifyAudioStateChanged];
}

- (void)notifyAudioStateChanged {
  if ([self.delegate respondsToSelector:@selector(browserTabDidChangeAudioState:)]) {
    [self.delegate browserTabDidChangeAudioState:self];
  }
}

#pragma mark Top-Edge Surface Sampling

- (void)sampleTopEdgeColorWithStripHeightPoints:(CGFloat)stripHeightPoints
                                     completion:(void (^)(NSColor * _Nullable color,
                                                          double relativeLuminance))completion {
  [self.colorSampler sampleNowWithStripHeightPoints:stripHeightPoints
                                         completion:completion];
}

#pragma mark Zoom, Pinch Scale, Downloads, Find, Snapshot

- (void)setPageZoomFactor:(double)zoomFactor {
  if (!_browser || !_browser->GetHost() || zoomFactor <= 0.0) {
    return;
  }
  // Chromium zoom level satisfies zoomFactor = 1.2 ^ zoomLevel.
  double zoomLevel = std::log(zoomFactor) / std::log(1.2);
  _browser->GetHost()->SetZoomLevel(zoomLevel);
}

- (double)pageZoomFactor {
  if (!_browser || !_browser->GetHost()) {
    return 1.0;
  }
  double zoomLevel = _browser->GetHost()->GetZoomLevel();
  return std::pow(1.2, zoomLevel);
}

- (void)setPageScale:(CGFloat)scale {
  CGFloat clamped = MAX(1.0, MIN(4.0, scale));
  _pageScale = clamped;
  if (_client && _browser && !_isClosed) {
    if (clamped <= 1.001) {
      _client->ResetPageScaleFactor();
    } else {
      _client->SetPageScaleFactor((double)clamped);
    }
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdatePageScale:isPinching:)]) {
    [self.delegate browserTab:self didUpdatePageScale:clamped isPinching:NO];
  }
}

- (CGFloat)applyPinchMagnification:(CGFloat)magnification
                           atPoint:(NSPoint)viewPoint
                        isPinching:(BOOL)isPinching {
  // Deprecated for live trackpad gestures: Chromium's native 120fps GPU compositor
  // (RenderWidgetHostViewCocoa) handles trackpad pinch-to-zoom directly with cursor anchor.
  // Do NOT drive live pinch through async CDP Emulation.setPageScaleFactor.
  (void)magnification;
  (void)viewPoint;
  (void)isPinching;
  return _pageScale > 0.01 ? _pageScale : 1.0;
}

- (void)resetPageScale {
  _pageScale = 1.0;
  // Preserve an active overshoot spring-back (e.g. residual micro-zoom release);
  // otherwise clear any static overshoot transform immediately (e.g. Cmd+0).
  if (!_overshootReturning) {
    [self applyHostOvershootTransform:1.0];
  }
  if (_client && _browser && !_isClosed) {
    _client->ResetPageScaleFactor();
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdatePageScale:isPinching:)]) {
    [self.delegate browserTab:self didUpdatePageScale:1.0 isPinching:NO];
  }
}

- (CGFloat)currentOvershootScale {
  // A second pinch can grab the spring at any displayed frame.
  if (_overshootReturning) {
    CALayer *visible = _overshootTargetLayer.presentationLayer;
    if (visible) return visible.sublayerTransform.m11;
  }
  return _currentOvershootScale;
}

- (void)stopOvershootAnimation {
  if (!_overshootReturning) return;
  _currentOvershootScale = self.currentOvershootScale;
  _overshootReturning = NO;
  ++_overshootGeneration;
  [_overshootTargetLayer removeAnimationForKey:@"sx.overshoot"];
}

- (nullable NSView *)overshootTargetView {
  SXBrowserHostView *host = self.hostView;
  if (!host) return nil;
  Class wcvCls = NSClassFromString(@"WebContentsViewCocoa");
  for (NSView *sub in host.subviews) {
    if (sub == host.devToolsContainer ||
        sub == host.devToolsSplitter ||
        sub == host.devToolsControlBar) {
      continue;
    }
    if (wcvCls && [sub isKindOfClass:wcvCls] && sub.layer) {
      return sub;
    }
  }
  return host;
}

- (void)clearOvershootLayerTransform:(nullable CALayer *)layer restoreMasks:(BOOL)restoreMasks {
  if (!layer) return;
  layer.sublayerTransform = CATransform3DIdentity;
  if (layer == self.hostView.layer) {
    layer.transform = CATransform3DIdentity;
  }
  if (restoreMasks && _overshootModifiedMasksToBounds) {
    layer.masksToBounds = _overshootSavedMasksToBounds;
    _overshootModifiedMasksToBounds = NO;
  }
}

- (void)applyHostOvershootTransform:(CGFloat)scale {
  CGFloat clamped = MAX(0.70, MIN(1.0, scale));
  _currentOvershootScale = (clamped >= 0.9995) ? 1.0 : clamped;

  NSView *targetView = [self overshootTargetView];
  CALayer *targetLayer = targetView.layer ?: self.hostView.layer;

  if (_currentOvershootScale >= 0.9995) {
    _hasOvershootAnchor = NO;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *prevLayer = _overshootTargetLayer;
    if (prevLayer) {
      [self clearOvershootLayerTransform:prevLayer restoreMasks:YES];
      _overshootTargetLayer = nil;
    }
    if (targetLayer && targetLayer != prevLayer) {
      [self clearOvershootLayerTransform:targetLayer restoreMasks:NO];
    }
    if (self.hostView.layer && self.hostView.layer != prevLayer && self.hostView.layer != targetLayer) {
      [self clearOvershootLayerTransform:self.hostView.layer restoreMasks:NO];
    }
    [CATransaction commit];
    return;
  }

  if (!targetView || !targetLayer) {
    return;
  }

  // Keep host canvas color synced to the page's background so surrounding gutters match seamlessly.
  if (self.hostView.layer && self.hostView.layer.backgroundColor == NULL) {
    [self syncHostCanvasBackgroundColor];
  }

  NSPoint localAnchor = NSZeroPoint;
  if (_hasOvershootAnchor) {
    localAnchor = (targetView == self.hostView)
        ? _overshootAnchor
        : [targetView convertPoint:_overshootAnchor fromView:self.hostView];
  }

  CGRect b = targetLayer.bounds;
  CGFloat ax = _hasOvershootAnchor
      ? MAX(CGRectGetMinX(b), MIN(CGRectGetMaxX(b), localAnchor.x))
      : CGRectGetMidX(b);
  CGFloat ay = _hasOvershootAnchor
      ? MAX(CGRectGetMinY(b), MIN(CGRectGetMaxY(b), localAnchor.y))
      : CGRectGetMidY(b);
  CGFloat ox = b.origin.x + targetLayer.anchorPoint.x * b.size.width;
  CGFloat oy = b.origin.y + targetLayer.anchorPoint.y * b.size.height;
  CGFloat dx = ax - ox;
  CGFloat dy = ay - oy;

  CATransform3D t = CATransform3DMakeTranslation(dx, dy, 0.0);
  t = CATransform3DScale(t, _currentOvershootScale, _currentOvershootScale, 1.0);
  t = CATransform3DTranslate(t, -dx, -dy, 0.0);

  // Pure browser-process 120Hz GPU compositor transform via `sublayerTransform`:
  // - Never triggers Blink layout, style recalc, or fixed-element containing-block detachment.
  // - AppKit never overwrites `sublayerTransform` during view layout passes.
  // - Leaves docked DevTools completely untouched when targeting `WebContentsViewCocoa`.
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  CALayer *prevLayer = _overshootTargetLayer;
  if (prevLayer && prevLayer != targetLayer) {
    [self clearOvershootLayerTransform:prevLayer restoreMasks:YES];
  }
  if (_overshootTargetLayer != targetLayer) {
    _overshootTargetLayer = targetLayer;
    if (targetView != self.hostView && !targetLayer.masksToBounds) {
      _overshootSavedMasksToBounds = targetLayer.masksToBounds;
      _overshootModifiedMasksToBounds = YES;
      targetLayer.masksToBounds = YES;
    } else {
      _overshootModifiedMasksToBounds = NO;
    }
  }
  if (self.hostView.layer && !CATransform3DIsIdentity(self.hostView.layer.transform)) {
    self.hostView.layer.transform = CATransform3DIdentity;
  }
  targetLayer.sublayerTransform = t;
  [CATransaction commit];
}

- (void)setPageOvershootScale:(CGFloat)scale {
  [self stopOvershootAnimation];
  _hasOvershootAnchor = NO;
  [self applyHostOvershootTransform:scale];
}

- (void)setPageOvershootScale:(CGFloat)scale anchorPoint:(NSPoint)anchorPoint {
  [self stopOvershootAnimation];
  _overshootAnchor = anchorPoint;
  _hasOvershootAnchor = YES;
  [self applyHostOvershootTransform:scale];
}

- (void)endPageOvershoot {
  [self endPageOvershootWithVelocity:0.0];
}

- (void)endPageOvershootWithVelocity:(CGFloat)velocity {
  [self stopOvershootAnimation];
  CGFloat from = _currentOvershootScale;
  if (from >= 0.9995) {
    [self applyHostOvershootTransform:1.0];
    return;
  }
  static const double kOmega = 18.0;
  double x0 = (double)(from - 1.0); // negative displacement from 1.0
  // Clamp outward velocity strictly below `-kOmega * x0` so critically-damped return
  // stays monotonic and never overshoots above 1.0x.
  double maxOutwardV = -kOmega * x0 * 0.85;
  double clampedV = std::isfinite((double)velocity)
      ? fmax(-0.85, fmin(maxOutwardV, (double)velocity))
      : 0.0;
  CALayer *layer = _overshootTargetLayer;
  if (!layer || !self.hostView.window) {
    [self applyHostOvershootTransform:1.0];
    return;
  }

  // Sample the same critically damped spring once. Interpolate the translation
  // with the scale so the point under the fingers stays fixed throughout.
  const CATransform3D start = layer.sublayerTransform;
  const double c2 = clampedV + kOmega * x0;
  NSMutableArray *frames = [NSMutableArray arrayWithCapacity:67];
  for (int i = 0; i <= 66; ++i) {
    double t = i / 120.0;
    double x = (x0 + c2 * t) * std::exp(-kOmega * t);
    if (x >= -0.0005 || i == 66) {
      [frames addObject:[NSValue valueWithCATransform3D:CATransform3DIdentity]];
      break;
    }
    x = fmax(-0.30, x);
    CATransform3D frame = CATransform3DMakeScale(1.0 + x, 1.0 + x, 1.0);
    frame.m41 = start.m41 * x / x0;
    frame.m42 = start.m42 * x / x0;
    [frames addObject:[NSValue valueWithCATransform3D:frame]];
  }
  CAKeyframeAnimation *spring = [CAKeyframeAnimation animationWithKeyPath:@"sublayerTransform"];
  spring.values = frames;
  spring.duration = (frames.count - 1) / 120.0;
  spring.preferredFrameRateRange = CAFrameRateRangeMake(80, 120, 120);
  NSUInteger generation = ++_overshootGeneration;
  _overshootReturning = YES;
  __weak SXBrowserTab *weakSelf = self;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  [CATransaction setCompletionBlock:^{
    SXBrowserTab *tab = weakSelf;
    if (!tab || tab->_overshootGeneration != generation) return;
    tab->_overshootReturning = NO;
    [tab applyHostOvershootTransform:1.0];
  }];
  layer.sublayerTransform = CATransform3DIdentity;
  [layer addAnimation:spring forKey:@"sx.overshoot"];
  [CATransaction commit];
}

- (void)notifyScrollPhase:(SXScrollPhase)phase {
  // No-op: native AppKit ElasticScrollEngine owns trackpad scroll phase tracking.
}

- (void)setScrollInteractionActive:(BOOL)active {
  if (_isClosed) return;
  if (_scrollInteractionActive != active) {
    _scrollInteractionActive = active;
    [self.runtime noteScrollInteractionActiveChanged:active];
  }
  [self.colorSampler notifyScrollGestureActive:active];
  if (active) {
    [self sx_dismissActiveLookUp];
    _standbyDirtyFromScroll = YES;
    [self cancelSettledScrollSnapshotTimer];
  } else if (!_mainFrameLoading && self.currentNavigationEntryID > 0 &&
             fabs(self.scrollY - self.lastSnapshotScrollY) > 1.0) {
    [self scheduleSettledScrollSnapshotCapture];
  }
}

- (void)removePinchImage {
  [_pinchImage removeFromSuperlayer];
  _pinchImage = nil;
  _pinchCanPreview = NO;
}

// Use the standing, unzoomed surface only for image pinches. Chromium keeps
// receiving every native delta while the GPU scales the existing pixels.
- (void)updatePinchImageAt:(CGPoint)origin scale:(CGFloat)scale onImage:(BOOL)onImage {
  if (!_pinchInteractionActive || !_pinchCanPreview || scale <= 1.001) return;
  if (!_pinchImage) {
    if (!onImage) return;
    id frame = self.currentFrameSurface;
    if (!frame || CACurrentMediaTime() - _standbyCapturedAt > 15) {
      _pinchCanPreview = NO;
      return;
    }
    _pinchImage = [CALayer layer];
    _pinchImage.contents = frame;
    _pinchImage.anchorPoint = CGPointZero;
    _pinchImage.bounds = self.hostView.bounds;
    [self.hostView.layer addSublayer:_pinchImage];
  }
  CGFloat dx = origin.x - _pinchOrigin.x;
  CGFloat dy = origin.y - _pinchOrigin.y;
  CGFloat h = self.hostView.bounds.size.height;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  _pinchImage.position = CGPointMake(-dx * scale, self.hostView.isFlipped ? -dy * scale : h * (1 - scale) + dy * scale);
  _pinchImage.transform = CATransform3DMakeScale(scale, scale, 1);
  [CATransaction commit];
}

- (void)updatePinchContrastAt:(CGPoint)origin scale:(CGFloat)scale {
  if (!_softEdgeToolbar || !_tabActiveState || _isClosed) return;
  NSColor *c = nil;
  if (scale > 1.001) {
    CGFloat inset = MAX(0, _topContentInset);
    CGRect strip = CGRectMake(origin.x, origin.y + 0.5 * inset / scale,
                              self.hostView.bounds.size.width / scale, 3 / scale);
    c = [self.colorSampler cachedPinchColorForStrip:strip];
    if (!c) return;
    double lum = SXRelativeLuminanceSRGB(c.redComponent, c.greenComponent, c.blueComponent);
    NSColor *prev = _projectedColor;
    prev = [prev colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
    if (prev) {
      double old = SXRelativeLuminanceSRGB(prev.redComponent, prev.greenComponent, prev.blueComponent);
      if ((old < 0.80 && lum <= 0.88) || (old > 0.88 && lum >= 0.80) ||
          (lum >= 0.80 && lum <= 0.88)) return;
    }
    if (!_projectedColor) _prePinchColor = self.lastSampledTopEdgeColor;
    _projectedColor = c;
  } else if (_projectedColor) {
    c = _prePinchColor;
    _projectedColor = _prePinchColor = nil;
  }
  if (!c) return;
  [self.colorSampler forgetLastEmittedColor];
  NSColor *rgb = [c colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
  if ([self.delegate respondsToSelector:@selector(browserTab:didSampleTopEdgeColor:relativeLuminance:)]) {
    [self.delegate browserTab:self didSampleTopEdgeColor:c
           relativeLuminance:SXRelativeLuminanceSRGB(rgb.redComponent, rgb.greenComponent, rgb.blueComponent)];
  }
}

- (void)setPinchInteractionActive:(BOOL)active {
  if (_isClosed) return;
  if (_pinchInteractionActive != active) {
    if (active) {
      _pinchCanPreview = _softEdgeToolbar && self.pageScale <= 1.001 && !self.pageConsumesPinchZoom;
      _pinchOrigin = CGPointMake(_visualPageX, self.scrollY * self.pageZoomFactor);
    } else {
      [self removePinchImage];
    }
    _pinchInteractionActive = active;
    [self.runtime notePinchInteractionActiveChanged:active];
  }
  [self.colorSampler notifyPinchActive:active];
  if (active) [self cancelSettledScrollSnapshotTimer];
  if (!_hasRendererScaleTelemetry) {
    [self refreshPageScaleFromEngine];
    if (!active) {
      __weak SXBrowserTab *weakSelf = self;
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.10 * NSEC_PER_SEC)),
                     dispatch_get_main_queue(), ^{
        [weakSelf refreshPageScaleFromEngine];
      });
    }
  }
}

- (void)refreshPageScaleFromEngine {
  if (_isClosed || !_client || !_browser || _hasRendererScaleTelemetry) return;
  if (_layoutMetricsQueryInFlight) return;
  _layoutMetricsQueryInFlight = YES;
  __weak SXBrowserTab *weakSelf = self;
  [self sendDevToolsMethod:@"Page.getLayoutMetrics"
                paramsJSON:nil
                   timeout:0.4
                completion:^(BOOL ok, NSString *resultJSON) {
    SXBrowserTab *strongSelf = weakSelf;
    if (!strongSelf) return;
    strongSelf->_layoutMetricsQueryInFlight = NO;
    if (!ok || resultJSON.length == 0 || strongSelf->_isClosed) return;
    NSData *data = [resultJSON dataUsingEncoding:NSUTF8StringEncoding];
    if (!data) return;
    NSDictionary *dict = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![dict isKindOfClass:[NSDictionary class]]) return;
    NSDictionary *vv = [dict[@"visualViewport"] isKindOfClass:[NSDictionary class]] ? dict[@"visualViewport"] : nil;
    if (!vv) return;
    NSNumber *scaleNum = [vv[@"scale"] isKindOfClass:[NSNumber class]] ? vv[@"scale"] : nil;
    if (!scaleNum) return;
    CGFloat s = (CGFloat)scaleNum.doubleValue;
    CGFloat normalizedScale = (s <= 1.001) ? 1.0 : s;
    CGFloat prevScale = strongSelf->_pageScale;
    strongSelf->_pageScale = normalizedScale;
    [strongSelf.colorSampler notifyPageZoomed:(!strongSelf.softEdgeToolbar && normalizedScale > 1.01)];
    if ((fabs(normalizedScale - prevScale) > 0.0005 || ((prevScale > 1.001) != (normalizedScale > 1.001))) &&
        [strongSelf.delegate respondsToSelector:@selector(browserTab:didUpdatePageScale:isPinching:)]) {
      [strongSelf.delegate browserTab:strongSelf
                   didUpdatePageScale:normalizedScale
                           isPinching:strongSelf->_pinchInteractionActive];
    }
  }];
}

- (void)resetOverscroll {
  // No-op: native AppKit ElasticScrollEngine owns elastic overscroll state.
}

- (void)startDownloadAtURL:(NSURL *)url {
  if (!url || !_browser || !_browser->GetHost() || _isClosed) {
    return;
  }
  _browser->GetHost()->StartDownload(CefString(url.absoluteString.UTF8String));
}

- (void)findText:(NSString *)searchText
         forward:(BOOL)forward
       matchCase:(BOOL)matchCase
        findNext:(BOOL)findNext {
  if (!_browser || !_browser->GetHost()) {
    return;
  }
  _browser->GetHost()->Find(CefString((searchText ?: @"").UTF8String),
                            forward ? true : false, matchCase ? true : false,
                            findNext ? true : false);
}

- (void)stopFindingAndClearSelection:(BOOL)clearSelection {
  if (!_browser || !_browser->GetHost()) {
    return;
  }
  _browser->GetHost()->StopFinding(clearSelection ? true : false);
}

- (void)startPreviewSnapshotTimer {
  if (_previewSnapshotTimer || _isClosed) {
    return;
  }
  dispatch_source_t timer = dispatch_source_create(
      DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  if (!timer) {
    return;
  }
  const uint64_t intervalNs = (uint64_t)(12.0 * NSEC_PER_SEC);
  const uint64_t leewayNs = (uint64_t)(1.0 * NSEC_PER_SEC);
  dispatch_source_set_timer(timer,
                            dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.45 * NSEC_PER_SEC)),
                            intervalNs,
                            leewayNs);
  __weak SXBrowserTab *weakSelf = self;
  dispatch_source_set_event_handler(timer, ^{
    SXBrowserTab *strongSelf = weakSelf;
    if (!strongSelf) {
      return;
    }
    [strongSelf capturePeriodicPreviewIfEligibleForce:NO];
  });
  _previewSnapshotTimer = timer;
  dispatch_resume(timer);
}

- (void)stopPreviewSnapshotTimerAndReleaseCache {
  _previewCaptureGeneration += 1;
  _previewCaptureInFlight = NO;
  if (_previewSnapshotTimer) {
    dispatch_source_cancel(_previewSnapshotTimer);
    _previewSnapshotTimer = nil;
  }
  [self cancelSettledScrollSnapshotTimer];
  self.cachedSnapshot = nil;
}

- (void)updateCachedPreviewFromJPEGData:(NSData *)data {
  if (!data || data.length == 0 || _isClosed || _previewSnapshotPaused) {
    return;
  }
  NSSize logicalSize = self.hostView.bounds.size;
  if (logicalSize.width < 64.0 || logicalSize.height < 64.0) {
    return;
  }
  _lastPreviewCaptureTime = CACurrentMediaTime();
  NSUInteger captureGen = _previewCaptureGeneration;
  __weak SXBrowserTab *weakSelf = self;
  dispatch_async(SXPreviewSnapshotDecodeQueue(), ^{
    NSImage *decoded = nil;
    @autoreleasepool {
      decoded = SXDecodeDownscaledPreviewImage(data, logicalSize);
    }
    dispatch_async(dispatch_get_main_queue(), ^{
      SXBrowserTab *strongSelf = weakSelf;
      if (!strongSelf || strongSelf->_isClosed) {
        return;
      }
      if (strongSelf->_previewCaptureGeneration != captureGen) {
        return;
      }
      if (decoded) {
        strongSelf.cachedSnapshot = decoded;
        if (getenv("SAFARIUM_PREVIEW_DEBUG")) {
          fprintf(stderr, "[PreviewCache] updated from JPEG (%zu bytes -> %.0fx%.0f pt)\n",
                  (size_t)data.length, decoded.size.width, decoded.size.height);
          fflush(stderr);
        }
      }
    });
  });
}

- (void)capturePeriodicPreviewIfEligibleForce:(BOOL)force {
  if (_isClosed || !_client || !_browser || _previewCaptureInFlight || _previewSnapshotPaused ||
      _scrollInteractionActive || _pinchInteractionActive) {
    return;
  }
  if (self.hostView.isHidden || self.hostView.alphaValue < 0.9) {
    return;
  }
  // Delayed load/route callbacks use force even while a script or keyboard
  // scroll has no NSEvent phase. Let the pending settle timer take their
  // copy. Pointer-down and tab deactivation need the departing surface now.
  if (_scrollSnapshotTimer && _tabActiveState && !_pointerDownCaptureArmed) {
    return;
  }
  if (!force && !_tabActiveState) {
    return;
  }
  NSWindow *win = self.hostView.window;
  if (!win || !win.isVisible || (!force && win.inLiveResize)) {
    return;
  }
  if (self.pageScale > 1.01) {
    return;
  }
  if (!force && (fabs(self.overscrollY) > 0.5 || fabs(self.currentOvershootScale - 1.0) > 0.005)) {
    return;
  }
  NSSize logicalSize = self.hostView.bounds.size;
  if (logicalSize.width < 64.0 || logicalSize.height < 64.0) {
    return;
  }
  NSString *scheme = self.currentURL.scheme.lowercaseString;
  if (!([scheme isEqualToString:@"http"] ||
        [scheme isEqualToString:@"https"] ||
        [scheme isEqualToString:@"file"] ||
        [scheme isEqualToString:@"chrome-extension"])) {
    return;
  }
  CFTimeInterval now = CACurrentMediaTime();
  // When completely idle on the exact same history entry and scroll position with a valid standby surface,
  // skip redundant full-Retina PNG GPU readbacks for 30s (dramatically reduces idle main+GPU CPU burn).
  if (!force && _standbyImage &&
      self.lastSnapshotEntryID == self.currentNavigationEntryID &&
      fabs(self.lastSnapshotScrollY - self.scrollY) <= 2.0 &&
      _standbyCapturedAt > 0.0 && (now - _standbyCapturedAt) < 30.0) {
    return;
  }
  CFTimeInterval minInterval = force ? 0.35 : 8.0;
  if (_lastPreviewCaptureTime > 0.0 && (now - _lastPreviewCaptureTime) < minInterval) {
    return;
  }

  _previewCaptureInFlight = YES;
  _lastPreviewCaptureTime = now;
  NSUInteger captureGen = _previewCaptureGeneration;
  BOOL pointerDown = _pointerDownCaptureArmed;
  NSInteger capturedEntryID = self.currentNavigationEntryID;
  CGFloat capturedScrollY = self.scrollY;
  CGFloat backingScale = win.backingScaleFactor > 0.5 ? win.backingScaleFactor : 2.0;
  NSColor *capturedBg = self.pageBackgroundColor ?: self.lastSampledTopEdgeColor;
  CFTimeInterval capturedHiddenGen = _tabHiddenAt;
  __weak SXBrowserTab *weakSelf = self;
  // Lossless capture: it doubles as the standing freeze frame (must match the live page pixel for pixel). The
  // navigation snapshot store keeps getting compact JPEG, re-encoded here off the main thread.
  _client->CaptureFreezeFramePNG([weakSelf, logicalSize, captureGen, capturedEntryID, capturedScrollY, backingScale, capturedBg, capturedHiddenGen, pointerDown, now](const std::string& pngBytes) {
    if (pngBytes.empty()) {
      dispatch_async(dispatch_get_main_queue(), ^{
        SXBrowserTab *strongSelf = weakSelf;
        if (strongSelf) {
          strongSelf->_previewCaptureInFlight = NO;
          [strongSelf deliverPreviewPiggybacks:nil];
        }
      });
      return;
    }
    NSData *pngData = [NSData dataWithBytes:pngBytes.data() length:pngBytes.size()];
    dispatch_async(dispatch_get_main_queue(), ^{
      [weakSelf deliverPreviewPiggybacks:pngData];
    });
    dispatch_async(SXPreviewSnapshotDecodeQueue(), ^{
      NSImage *decoded = nil;
      id fullImage = nil;
      id standbySurface = nil;
      NSData *data = nil;
      @autoreleasepool {
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)pngData, NULL);
        if (src) {
          NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCacheImmediately : @YES };
          CGImageRef full = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
          CFRelease(src);
          if (full) {
            fullImage = CFBridgingRelease(full);
            CGImageRef fullRef = (__bridge CGImageRef)fullImage;
            standbySurface = SXCopyImageToIOSurface(fullRef);
            decoded = SXCreateDownscaledPreviewFromCGImage(fullRef, logicalSize);
            NSMutableData *jpeg = [NSMutableData data];
            CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)jpeg,
                                                                         CFSTR("public.jpeg"), 1, NULL);
            if (dst) {
              NSDictionary *jopts = @{ (__bridge NSString *)kCGImageDestinationLossyCompressionQuality : @0.6 };
              CGImageDestinationAddImage(dst, fullRef, (__bridge CFDictionaryRef)jopts);
              if (CGImageDestinationFinalize(dst)) data = jpeg;
              CFRelease(dst);
            }
          }
        }
      }
      dispatch_async(dispatch_get_main_queue(), ^{
        SXBrowserTab *strongSelf = weakSelf;
        if (!strongSelf) {
          return;
        }
        strongSelf->_previewCaptureInFlight = NO;
        if (strongSelf->_isClosed) {
          return;
        }
        if (strongSelf->_previewCaptureGeneration != captureGen ||
            capturedEntryID != strongSelf.currentNavigationEntryID) {
          // The click navigated before this copy landed. The pixels were copied at the click (the capture jumps
          // the queue), well ahead of a route change that came this much later, so they are still the departed
          // entry's Back/Forward snapshot. The standing copy is the new page's business.
          BOOL keep = pointerDown && data && capturedEntryID > 0 && strongSelf->_lastRouteChangeAt - now > 0.03 &&
                      capturedHiddenGen == strongSelf->_tabHiddenAt &&
                      [strongSelf.delegate respondsToSelector:@selector(browserTab:didUpdateNavigationSnapshotData:entryID:logicalSize:backingScale:backgroundColor:)];
          SXFreezeLog(@"preview stale entry=%ld pointerDown=%d routeAfter=%.2f kept=%d", (long)capturedEntryID, pointerDown,
                      strongSelf->_lastRouteChangeAt - now, keep);
          if (keep) {
            [strongSelf.delegate browserTab:strongSelf
            didUpdateNavigationSnapshotData:data
                                    entryID:capturedEntryID
                                logicalSize:logicalSize
                               backingScale:backingScale
                            backgroundColor:capturedBg];
          }
          return;
        }
        if (strongSelf.hostView.isHiddenOrHasHiddenAncestor ||
            capturedHiddenGen != strongSelf->_tabHiddenAt) {
          // Finished after the tab was hidden to cold background: Chromium hands back an empty surface then.
          // Warm background tabs stay unhidden behind the divider, so their surface remains valid.
          return;
        }
        if (standbySurface && capturedEntryID == strongSelf.currentNavigationEntryID &&
            strongSelf->_freezeCommittedGeneration == strongSelf->_freezeGeneration && !strongSelf->_freezeOverlay) {
          strongSelf->_standbyImage = standbySurface;
          strongSelf->_standbyScale = backingScale;
          strongSelf->_standbyCapturedAt = CACurrentMediaTime();
          strongSelf->_standbyScrollY = capturedScrollY;
          strongSelf->_standbyEntryID = capturedEntryID;
          strongSelf->_standbyDirtyFromScroll = NO;
        }
        if (decoded && data) {
          // Atomically replace previous cached preview so ARC frees old image immediately.
          strongSelf.cachedSnapshot = decoded;
          // Only bind snapshot to a history entry if we are still on that exact entry (never mis-attribute across commits).
          if (capturedEntryID > 0 && capturedEntryID == strongSelf.currentNavigationEntryID) {
            strongSelf.lastSnapshotEntryID = capturedEntryID;
            strongSelf.lastSnapshotScrollY = capturedScrollY;
            if ([strongSelf.delegate respondsToSelector:@selector(browserTab:didUpdateNavigationSnapshotData:entryID:logicalSize:backingScale:backgroundColor:)]) {
              [strongSelf.delegate browserTab:strongSelf
              didUpdateNavigationSnapshotData:data
                                      entryID:capturedEntryID
                                  logicalSize:logicalSize
                                 backingScale:backingScale
                              backgroundColor:capturedBg];
            }
          }
        }
      });
    });
  });
}

- (void)sendDevToolsMethod:(NSString *)method
                paramsJSON:(nullable NSString *)paramsJSON
                   timeout:(NSTimeInterval)timeout
                completion:(void (^)(BOOL ok, NSString *resultJSON))completion {
  void (^done)(BOOL, NSString *) = [completion copy];
  if (!done) return;
  if (!_client || !_browser || _isClosed || method.length == 0) {
    dispatch_async(dispatch_get_main_queue(), ^{ done(NO, @"{\"message\":\"tab is not live\"}"); });
    return;
  }
  CefRefPtr<CefDictionaryValue> params = nullptr;
  if (paramsJSON.length > 0) {
    CefRefPtr<CefValue> parsed = CefParseJSON(CefString(paramsJSON.UTF8String), JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) {
      dispatch_async(dispatch_get_main_queue(), ^{ done(NO, @"{\"message\":\"params must be a JSON object\"}"); });
      return;
    }
    params = parsed->GetDictionary();
  }
  _client->ExecuteDevToolsCall(
      method.UTF8String, params,
      [done](bool ok, const std::string &json) {
        NSString *s = [[NSString alloc] initWithBytes:json.data() length:json.size() encoding:NSUTF8StringEncoding] ?: @"{}";
        dispatch_async(dispatch_get_main_queue(), ^{ done(ok ? YES : NO, s); });
      },
      (int)llround(MAX(0.5, timeout) * 1000.0));
}

// Maps a CSS font-family list to the font Chromium is most likely drawing with on macOS.
static NSFont *SXLookUpFontForCSS(NSString *family, CGFloat size, NSInteger weight, BOOL italic) {
  NSFontWeight nsWeight = weight >= 800 ? NSFontWeightHeavy : weight >= 700 ? NSFontWeightBold :
                          weight >= 600 ? NSFontWeightSemibold : weight >= 500 ? NSFontWeightMedium :
                          weight <= 300 ? NSFontWeightLight : NSFontWeightRegular;
  NSFontManager *manager = NSFontManager.sharedFontManager;
  NSFont *font = nil;
  NSCharacterSet *trim = [NSCharacterSet characterSetWithCharactersInString:@" \"'\t\n"];
  for (NSString *raw in [family componentsSeparatedByString:@","]) {
    NSString *name = [raw stringByTrimmingCharactersInSet:trim];
    NSString *key = name.lowercaseString;
    if ([key isEqualToString:@"system-ui"] || [key isEqualToString:@"-apple-system"] ||
        [key isEqualToString:@"blinkmacsystemfont"] || [key isEqualToString:@"ui-sans-serif"] ||
        [key isEqualToString:@"ui-rounded"]) {
      font = [NSFont systemFontOfSize:size weight:nsWeight];
    } else if ([key isEqualToString:@"monospace"] || [key isEqualToString:@"ui-monospace"]) {
      font = [NSFont monospacedSystemFontOfSize:size weight:nsWeight];
    } else if ([key isEqualToString:@"serif"] || [key isEqualToString:@"ui-serif"]) {
      font = [NSFont fontWithName:@"Times" size:size];
    } else if ([key isEqualToString:@"sans-serif"]) {
      font = [NSFont fontWithName:@"Helvetica" size:size];
    } else if (name.length > 0) {
      font = [manager fontWithFamily:name traits:0 weight:5 size:size] ?: [NSFont fontWithName:name size:size];
    }
    if (font) break;
  }
  if (!font) font = [NSFont fontWithName:@"Times" size:size] ?: [NSFont systemFontOfSize:size];  // Chromium's default
  if (weight >= 600 && !(font.fontDescriptor.symbolicTraits & NSFontDescriptorTraitBold)) {
    font = [manager convertFont:font toHaveTrait:NSBoldFontMask];
  }
  if (italic) font = [manager convertFont:font toHaveTrait:NSItalicFontMask];
  return font;
}

// Line box and font of a DOM range, in CSS px relative to the layout viewport. The family is the first one in the CSS
// list the page can actually draw with (canvas width probe), so the overlay uses the font on screen rather than one
// Chromium skipped.
static NSString *const kSXLookUpMeasureFn =
    @"const sxMeasure = (r, text) => { const b = Array.from(r.getClientRects()).find(x => x.width > 0 && x.height > 0);"
     " let el = r.startContainer; if (el && el.nodeType !== 1) el = el.parentElement;"
     " if (!b || !el) return null; const cs = getComputedStyle(el); const v = window.visualViewport;"
     " const generic = ['serif','sans-serif','monospace','cursive','fantasy','system-ui','ui-serif','ui-sans-serif',"
     " 'ui-monospace','ui-rounded','-apple-system','blinkmacsystemfont']; const ctx = document.createElement('canvas').getContext('2d');"
     " const width = f => { ctx.font = cs.fontStyle + ' ' + cs.fontWeight + ' 32px ' + f; return ctx.measureText('mmmmmlli1WQ@#').width; };"
     " let family = 'serif';"
     " for (const raw of cs.fontFamily.split(',')) { const f = raw.trim().replace(/^[\"']|[\"']$/g, '');"
     " if (!f) continue; if (generic.includes(f.toLowerCase())) { family = f; break; }"
     " const q = /^-?[A-Za-z_][-\\w]*$/.test(f) ? f : JSON.stringify(f);"
     " if (width(q + ', monospace') !== width('monospace') || width(q + ', serif') !== width('serif')) { family = f; break; } }"
     " return {text, left: b.left, top: b.top, width: b.width, height: b.height, family, size: parseFloat(cs.fontSize),"
     " weight: parseInt(cs.fontWeight, 10) || 400, italic: cs.fontStyle !== 'normal', dpr: devicePixelRatio,"
     " scale: v ? v.scale : 1, offsetLeft: v ? v.offsetLeft : 0, offsetTop: v ? v.offsetTop : 0}; };";

struct SXLookUpGeometry {
  NSAttributedString *term;  // word in the on-screen font at on-screen size
  NSPoint baseline;          // top-down widget points, below the native top inset
  NSRect wordRect;           // top-down widget points, below the native top inset
};

static BOOL SXLookUpGeometryFromMeasure(NSDictionary *value, NSString *text, NSView *widget, CGFloat viewportTop,
                                        SXLookUpGeometry *out) {
  if (![value isKindOfClass:NSDictionary.class] || !widget.window) return NO;
  NSString *term = text.length ? text : [value[@"text"] description];
  if (term.length == 0) return NO;
  CGFloat backing = widget.window.backingScaleFactor > 0.5 ? widget.window.backingScaleFactor : 2.0;
  CGFloat zoom = MAX(0.25, [value[@"dpr"] doubleValue] / backing);
  CGFloat scale = MAX(0.1, [value[@"scale"] doubleValue] ?: 1.0);
  CGFloat cssSize = MAX(1.0, [value[@"size"] doubleValue]);
  NSFont *cssFont = SXLookUpFontForCSS([value[@"family"] description] ?: @"", cssSize,
                                       [value[@"weight"] integerValue], [value[@"italic"] boolValue]);
  // Text range rects span the font's content area (ascent + descent), centred in the line box.
  CGFloat ascent = cssFont.ascender, descent = -cssFont.descender;
  CGFloat top = [value[@"top"] doubleValue], height = [value[@"height"] doubleValue];
  CGFloat baseline = top + (height - (ascent + descent)) / 2.0 + ascent;
  CGFloat toPoints = zoom * scale;
  CGFloat left = ([value[@"left"] doubleValue] - [value[@"offsetLeft"] doubleValue]) * toPoints;
  CGFloat offsetTop = [value[@"offsetTop"] doubleValue];
  out->baseline = NSMakePoint(left, (baseline - offsetTop) * toPoints + viewportTop);
  out->wordRect = NSMakeRect(left, (top - offsetTop) * toPoints + viewportTop,
                             [value[@"width"] doubleValue] * toPoints, height * toPoints);
  NSFont *shown = [NSFont fontWithDescriptor:cssFont.fontDescriptor size:cssSize * toPoints] ?: cssFont;
  out->term = [[NSAttributedString alloc] initWithString:term attributes:@{ NSFontAttributeName: shown }];
  return YES;
}

static NSDictionary *SXDevToolsEvalValue(BOOL ok, NSString *json) {
  if (!ok) return nil;
  NSDictionary *response = [NSJSONSerialization JSONObjectWithData:[json dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
  id candidate = [response isKindOfClass:NSDictionary.class] ? response[@"result"][@"value"] : nil;
  return [candidate isKindOfClass:NSDictionary.class] ? candidate : nil;
}

static NSString *SXEvalParamsJSON(NSString *expression) {
  NSData *data = [NSJSONSerialization dataWithJSONObject:@{ @"expression": expression, @"returnByValue": @YES } options:0 error:nil];
  return [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
}

- (CGFloat)sx_lookUpViewportTop {
  // CSS and context-menu coordinates start at the page viewport, below Chromium's native top inset.
  return self.usesNativeTopContentInset ? round(_topContentInset) : 0.0;
}

- (void)showLookUpForSelectedText:(NSString *)text atViewPoint:(NSPoint)point {
  if (text.length == 0) return;
  NSString *expression = [NSString stringWithFormat:
      @"(() => { %@ const s = getSelection(); if (!s || !s.rangeCount || s.isCollapsed) return null;"
       " return sxMeasure(s.getRangeAt(0), ''); })()", kSXLookUpMeasureFn];
  __weak SXBrowserTab *weakSelf = self;
  [self sendDevToolsMethod:@"Runtime.evaluate" paramsJSON:SXEvalParamsJSON(expression) timeout:0.6
                completion:^(BOOL ok, NSString *json) {
    SXBrowserTab *strongSelf = weakSelf;
    if (!strongSelf || strongSelf->_isClosed) return;
    NSView *widget = SXFindFocusableWebView(strongSelf.hostView) ?: strongSelf.hostView;
    if (!widget.window) return;
    CGFloat viewportTop = [strongSelf sx_lookUpViewportTop];
    SXLookUpGeometry geometry;
    NSPoint topDown;
    NSAttributedString *string;
    if (SXLookUpGeometryFromMeasure(SXDevToolsEvalValue(ok, json), text, widget, viewportTop, &geometry)) {
      topDown = geometry.baseline;
      string = geometry.term;
    } else {
      topDown = NSMakePoint(point.x, point.y + viewportTop);
      string = [[NSAttributedString alloc] initWithString:text];
    }
    NSPoint at = NSMakePoint(topDown.x, widget.isFlipped ? topDown.y : NSHeight(widget.bounds) - topDown.y);
    SXInstallLookUpInsetFixIfNeeded();
    gSXOwnLookUpCall = YES;
    [widget showDefinitionForAttributedString:string atPoint:at];
    gSXOwnLookUpCall = NO;
  }];
}

// Force click: the word or link under the pointer, measured in the page, drives Lookup's or Reveal's pressure-tracking
// animation controller (the popover grows with force and commits at the deep press, as in Safari).
// Page hit test at a widget point: the http(s) link under it (rect + viewport metrics) or the word under it
// (sxMeasure geometry); null otherwise. nil when the point is above the page viewport.
- (nullable NSString *)sx_lookUpHitTestExpressionAtPoint:(NSPoint)p inWidget:(NSView *)widget {
  CGFloat viewportTop = [self sx_lookUpViewportTop];
  CGFloat topDownY = (widget.isFlipped ? p.y : NSHeight(widget.bounds) - p.y) - viewportTop;
  if (topDownY < 0) return nil;
  CGFloat backing = widget.window.backingScaleFactor > 0.5 ? widget.window.backingScaleFactor : 2.0;
  NSString *expression = [NSString stringWithFormat:
      @"((px, py, backing) => { %@ const v = window.visualViewport; const k = devicePixelRatio / backing * (v ? v.scale : 1);"
       " let x = px / k + (v ? v.offsetLeft : 0), y = py / k + (v ? v.offsetTop : 0);"
       " let doc = document, ox = 0, oy = 0, el = doc.elementFromPoint(x, y);"
       " for (let depth = 0; el && depth < 12; depth++) {"
       "   if (el.shadowRoot) { const inner = el.shadowRoot.elementFromPoint(x, y); if (inner && inner !== el) { el = inner; continue; } }"
       "   if (el.localName === 'iframe') {"
       "     try { const idoc = el.contentDocument; if (idoc) { const fr = el.getBoundingClientRect();"
       "       const ix = x - fr.left, iy = y - fr.top; const inner = idoc.elementFromPoint(ix, iy);"
       "       if (inner) { ox += fr.left; oy += fr.top; x = ix; y = iy; doc = idoc; el = inner; continue; } } } catch (e) {}"
       "   }"
       "   break;"
       " }"
       " for (let n = el; n; n = n.parentElement || (n.getRootNode && n.getRootNode() instanceof ShadowRoot ? n.getRootNode().host : null)) {"
       "   if (n.localName !== 'a') continue;"
       "   const rawHref = typeof n.href === 'string' ? n.href : (n.href && n.href.baseVal);"
       "   if (!rawHref) continue;"
       "   let resolved = null; try { resolved = new URL(rawHref, doc.baseURI || location.href).href; } catch (e) { continue; }"
       "   if (!/^https?:/i.test(resolved)) break;"
       "   const rects = Array.from(n.getClientRects()).filter(b => b.width > 0 && b.height > 0);"
       "   let b = rects.find(b => x >= b.left && x <= b.right && y >= b.top && y <= b.bottom) || n.getBoundingClientRect();"
       "   if ((b.height > 48 || b.width > 500) && el && el !== n && n.contains(el)) {"
       "     const cRects = Array.from(el.getClientRects()).filter(r => r.width > 0 && r.height > 0);"
       "     const cb = cRects.find(r => x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) || el.getBoundingClientRect();"
       "     if (cb.width > 4 && cb.height > 4 && cb.width * cb.height < b.width * b.height * 0.85) b = cb;"
       "   }"
       "   return {link: resolved, left: b.left + ox, top: b.top + oy, width: b.width, height: b.height,"
       "     dpr: devicePixelRatio, scale: v ? v.scale : 1, offsetLeft: v ? v.offsetLeft : 0, offsetTop: v ? v.offsetTop : 0};"
       " }"
       " let node = null, off = 0; const cp = doc.caretPositionFromPoint && doc.caretPositionFromPoint(x, y);"
       " if (cp) { node = cp.offsetNode; off = cp.offset; } else { const cr = doc.caretRangeFromPoint && doc.caretRangeFromPoint(x, y);"
       "   if (cr) { node = cr.startContainer; off = cr.startOffset; } }"
       " if (!node || node.nodeType !== 3) return null; const data = node.data;"
       " const seg = Array.from(new Intl.Segmenter(undefined, {granularity: 'word'}).segment(data))"
       "   .find(s => s.isWordLike && off >= s.index && off <= s.index + s.segment.length); if (!seg) return null;"
       " const r = doc.createRange(); r.setStart(node, seg.index); r.setEnd(node, seg.index + seg.segment.length);"
       " const hit = Array.from(r.getClientRects()).some(b => x >= b.left - 1 && x <= b.right + 1 && y >= b.top - 1 && y <= b.bottom + 1);"
       " if (!hit) return null; const m = sxMeasure(r, seg.segment); if (m) { m.left += ox; m.top += oy; } return m; })(%.2f, %.2f, %.2f)",
      kSXLookUpMeasureFn, p.x, topDownY, backing];
  return expression;
}

// Link rect from the hit test's value, clamped to the visible viewport below `viewportTop`, in `view`'s own coordinates.
static NSRect SXLookUpLinkRect(NSDictionary *value, NSView *view, CGFloat viewportTop) {
  CGFloat backingScale = view.window.backingScaleFactor > 0.5 ? view.window.backingScaleFactor : 2.0;
  CGFloat toPoints = MAX(0.25, [value[@"dpr"] doubleValue] / backingScale) * MAX(0.1, [value[@"scale"] doubleValue] ?: 1.0);
  NSRect topDown = NSMakeRect(([value[@"left"] doubleValue] - [value[@"offsetLeft"] doubleValue]) * toPoints,
                              ([value[@"top"] doubleValue] - [value[@"offsetTop"] doubleValue]) * toPoints + viewportTop,
                              [value[@"width"] doubleValue] * toPoints, [value[@"height"] doubleValue] * toPoints);
  NSRect visiblePage = NSMakeRect(0.0, viewportTop, NSWidth(view.bounds), MAX(0.0, NSHeight(view.bounds) - viewportTop));
  NSRect clamped = NSIntersectionRect(topDown, visiblePage);
  NSRect rect = !NSIsEmptyRect(clamped) ? clamped : topDown;
  if (!view.isFlipped) rect.origin.y = NSHeight(view.bounds) - NSMaxY(rect);
  return rect;
}

static NSPoint SXQuickLookPointInWidget(NSEvent *event, NSView *widget) {
  if (event && event.window == widget.window && !NSEqualPoints(event.locationInWindow, NSZeroPoint)) {
    return [widget convertPoint:event.locationInWindow fromView:nil];
  }
  NSPoint winPt = [widget.window convertPointFromScreen:NSEvent.mouseLocation];
  return [widget convertPoint:winPt fromView:nil];
}

// Deep press / three-finger tap that Chromium would have handled: same lookup as the force click, shown at once.
- (BOOL)sx_quickLookWithEvent:(NSEvent *)event inWidget:(NSView *)widget fallback:(void (^)(void))fallback {
  if (_isClosed || !widget.window) return NO;
  NSPoint p = SXQuickLookPointInWidget(event, widget);
  NSString *expression = [self sx_lookUpHitTestExpressionAtPoint:p inWidget:widget];
  if (!expression) return NO;
  // The deep press arrives with the button still down: immediately block mouseDragged so finger drift cannot start an
  // HTML5 link drag (which wedges Chromium's cursor updates) and suppress the DOM click ahead of mouse-up.
  BOOL pressed = (NSEvent.pressedMouseButtons & 1) != 0;
  if (pressed) {
    _forceLookUpSuppressingMouse = YES;
    [self sx_suppressNextPageClick];
  }
  // A force-press hit test still in flight would hand the recognizer a second controller later: retire it.
  NSInteger token = ++_forceLookUpToken;
  _forceLookUpHitTestPending = NO;
  _pendingForceLookUpReveal = nil;
  _pendingForceLookUpHasRect = NO;
  CGFloat viewportTop = [self sx_lookUpViewportTop];
  __weak SXBrowserTab *weakSelf = self;
  __weak NSView *weakWidget = widget;
  [self sendDevToolsMethod:@"Runtime.evaluate" paramsJSON:SXEvalParamsJSON(expression) timeout:0.6
                completion:^(BOOL ok, NSString *json) {
    SXBrowserTab *strongSelf = weakSelf;
    NSView *view = weakWidget;
    if (!strongSelf || strongSelf->_isClosed || !view.window || token != strongSelf->_forceLookUpToken) return;
    NSDictionary *value = SXDevToolsEvalValue(ok, json);
    if (getenv("SAFARIUM_SCROLL_DEBUG")) NSLog(@"[SXForceDebug] quickLook routed value=%@", value ? @"yes" : @"none");
    NSString *link = [value[@"link"] isKindOfClass:NSString.class] ? value[@"link"] : nil;
    if (link) {
      NSURL *url = [NSURL URLWithString:link];
      NSRect rect = SXLookUpLinkRect(value, view, viewportTop);
      id item = nil;
      id docContext = nil;
      SXRevealLinkHighlight *reveal = url ? SXMakeRevealLink(url, rect, p, strongSelf.currentURL, view, &item, &docContext) : nil;
      SEL show = NSSelectorFromString(@"revealItem:documentContext:presentingContext:options:");
      if (getenv("SAFARIUM_SCROLL_DEBUG")) {
        NSLog(@"[SXForceDebug] quickLook link=%@ rect=%@ reveal=%d responds=%d", link, NSStringFromRect(rect), reveal != nil,
              [reveal.presenter respondsToSelector:show]);
      }
      if (!reveal || ![reveal.presenter respondsToSelector:show]) {
        if (pressed) {
          [strongSelf sx_clearForceLookUpMouseSuppression];
          [strongSelf sx_allowPageClick];
        }
        if (fallback) fallback();
        return;
      }
      [strongSelf sx_dismissActiveLookUp];
      if (pressed) [strongSelf sx_cancelOpenMouseDownInWidget:view];
      strongSelf->_forceLookUpReveal = reveal;
      SXLookUpHighlightView *highlight = [strongSelf sx_showForceTouchHighlightForRect:rect inView:view];
      [highlight commit];
      __weak SXLookUpHighlightView *weakHighlight = highlight;
      __weak SXRevealLinkHighlight *weakReveal = reveal;
      reveal.onStop = ^{
        [weakHighlight fadeOutAndRemove];
        SXBrowserTab *tab = weakSelf;
        if (tab && tab->_forceLookUpReveal == weakReveal) {
          tab->_forceLookUpReveal = nil;
        }
      };
      ((void (*)(id, SEL, id, id, id, NSDictionary *))objc_msgSend)(reveal.presenter, show, item, docContext,
                                                                   reveal.presentingContext, @{});
      return;
    }
    SXLookUpGeometry geometry;
    Class lookup = SXLookUpDefinitionModuleClass();
    SEL show = NSSelectorFromString(@"showDefinitionForTerm:relativeToRect:ofView:options:");
    if (!SXLookUpGeometryFromMeasure(value, nil, view, viewportTop, &geometry) || ![lookup respondsToSelector:show]) {
      if (pressed) {
        [strongSelf sx_clearForceLookUpMouseSuppression];
        [strongSelf sx_allowPageClick];
      }
      if (fallback) fallback();
      return;
    }
    [strongSelf sx_dismissActiveLookUp];
    if (pressed) [strongSelf sx_cancelOpenMouseDownInWidget:view];
    NSRect rect = geometry.wordRect;
    if (!view.isFlipped) rect.origin.y = NSHeight(view.bounds) - NSMaxY(rect);
    [[strongSelf sx_showForceTouchHighlightForRect:rect inView:view] commit];
    ((void (*)(id, SEL, NSAttributedString *, NSRect, NSView *, NSDictionary *))objc_msgSend)(
        lookup, show, geometry.term, rect, view, SXLookUpOptionsWithoutTermIndicator());
  }];
  return YES;
}

// Chromium's own word at `baseline` (widget coordinates, inset applied): re-measured in the page for the exact rect,
// else sized from Chromium's string; shown with Safarium's highlight and Lookup's indicator off.
- (BOOL)sx_presentChromiumLookUpTerm:(NSAttributedString *)term baseline:(NSPoint)baseline inWidget:(NSView *)widget {
  Class lookup = SXLookUpDefinitionModuleClass();
  SEL show = NSSelectorFromString(@"showDefinitionForTerm:relativeToRect:ofView:options:");
  if (_isClosed || !widget.window || term.length == 0 || ![lookup respondsToSelector:show]) return NO;
  // Chromium's term can carry the space before the word (" offer"); drop it and move the baseline past it.
  NSCharacterSet *space = NSCharacterSet.whitespaceAndNewlineCharacterSet;
  NSString *raw = term.string;
  NSUInteger lead = 0, trail = raw.length;
  while (lead < trail && [space characterIsMember:[raw characterAtIndex:lead]]) lead++;
  while (trail > lead && [space characterIsMember:[raw characterAtIndex:trail - 1]]) trail--;
  if (lead == trail) return NO;
  if (lead > 0) baseline.x += [term attributedSubstringFromRange:NSMakeRange(0, lead)].size.width;
  if (lead > 0 || trail < raw.length) term = [term attributedSubstringFromRange:NSMakeRange(lead, trail - lead)];
  NSFont *font = [term attribute:NSFontAttributeName atIndex:0 effectiveRange:NULL] ?: [NSFont systemFontOfSize:NSFont.systemFontSize];
  CGFloat ascent = font.ascender, descent = -font.descender, width = MAX(4.0, term.size.width);
  NSRect estimate = widget.isFlipped ? NSMakeRect(baseline.x, baseline.y - ascent, width, ascent + descent)
                                     : NSMakeRect(baseline.x, baseline.y - descent, width, ascent + descent);
  NSPoint inWord = NSMakePoint(baseline.x + MIN(4.0, width / 2.0), widget.isFlipped ? baseline.y - ascent / 2.0 : baseline.y + ascent / 2.0);
  NSString *expression = [self sx_lookUpHitTestExpressionAtPoint:inWord inWidget:widget];
  CGFloat viewportTop = [self sx_lookUpViewportTop];
  NSInteger token = ++_forceLookUpToken;
  _forceLookUpHitTestPending = NO;
  __weak SXBrowserTab *weakSelf = self;
  __weak NSView *weakWidget = widget;
  void (^present)(NSDictionary *) = ^(NSDictionary *value) {
    SXBrowserTab *strongSelf = weakSelf;
    NSView *view = weakWidget;
    if (!strongSelf || strongSelf->_isClosed || !view.window || token != strongSelf->_forceLookUpToken) return;
    SXLookUpGeometry geometry;
    NSRect rect = estimate;
    NSAttributedString *shown = term;
    if (![value[@"link"] isKindOfClass:NSString.class] &&
        SXLookUpGeometryFromMeasure(value, term.string, view, viewportTop, &geometry)) {
      rect = geometry.wordRect;
      if (!view.isFlipped) rect.origin.y = NSHeight(view.bounds) - NSMaxY(rect);
      shown = geometry.term;
    }
    if (getenv("SAFARIUM_SCROLL_DEBUG")) {
      NSLog(@"[SXForceDebug] chromium look up '%@' measured=%d rect=%@", term.string, shown != term, NSStringFromRect(rect));
    }
    [strongSelf sx_dismissActiveLookUp];
    [[strongSelf sx_showForceTouchHighlightForRect:rect inView:view] commit];
    ((void (*)(id, SEL, NSAttributedString *, NSRect, NSView *, NSDictionary *))objc_msgSend)(
        lookup, show, shown, rect, view, SXLookUpOptionsWithoutTermIndicator());
  };
  if (!expression) {
    present(nil);
    return YES;
  }
  [self sendDevToolsMethod:@"Runtime.evaluate" paramsJSON:SXEvalParamsJSON(expression) timeout:0.4
                completion:^(BOOL ok, NSString *json) { present(SXDevToolsEvalValue(ok, json)); }];
  return YES;
}

- (void)sx_prepareForceTouchLookUpForRecognizer:(NSImmediateActionGestureRecognizer *)recognizer {
  NSView *widget = recognizer.view;
  if (!widget.window || _isClosed) return;
  NSInteger token = ++_forceLookUpToken;
  recognizer.animationController = nil;
  _pendingForceLookUpReveal = nil;
  _pendingForceLookUpHasRect = NO;
  _forceLookUpHitTestPending = YES;
  if (getenv("SAFARIUM_SCROLL_DEBUG")) NSLog(@"[SXForceDebug] prepare token=%ld t=%.3f", (long)token, CACurrentMediaTime());
  NSPoint p = [recognizer locationInView:widget];
  CGFloat viewportTop = [self sx_lookUpViewportTop];
  NSString *expression = [self sx_lookUpHitTestExpressionAtPoint:p inWidget:widget];
  if (!expression) {
    _forceLookUpHitTestPending = NO;  // nothing to wait for in willBeginAnimation
    return;
  }
  __weak SXBrowserTab *weakSelf = self;
  __weak NSImmediateActionGestureRecognizer *weakRecognizer = recognizer;
  [self sendDevToolsMethod:@"Runtime.evaluate" paramsJSON:SXEvalParamsJSON(expression) timeout:0.5
                completion:^(BOOL ok, NSString *json) {
    SXBrowserTab *strongSelf = weakSelf;
    NSImmediateActionGestureRecognizer *r = weakRecognizer;
    if (getenv("SAFARIUM_SCROLL_DEBUG")) {
      NSLog(@"[SXForceDebug] eval ok=%d token=%ld/%ld state=%ld json=%@", ok, (long)token,
            strongSelf ? (long)strongSelf->_forceLookUpToken : -1L, r ? (long)r.state : -1L, json);
    }
    if (!strongSelf || token != strongSelf->_forceLookUpToken) return;
    strongSelf->_forceLookUpHitTestPending = NO;
    if (strongSelf->_isClosed || !r) return;
    if (r.state != NSGestureRecognizerStatePossible && r.state != NSGestureRecognizerStateBegan) return;
    NSView *view = r.view;
    NSDictionary *value = SXDevToolsEvalValue(ok, json);
    NSString *link = [value[@"link"] isKindOfClass:NSString.class] ? value[@"link"] : nil;
    if (link) {
      // The system Look Up panel previews the link itself (as for a link force-clicked in Notes or Mail).
      NSURL *url = [NSURL URLWithString:link];
      if (!url) return;
      NSRect rect = SXLookUpLinkRect(value, view, viewportTop);
      id item = nil;
      id docContext = nil;
      SXRevealLinkHighlight *reveal = SXMakeRevealLink(url, rect, p, strongSelf.currentURL, view, &item, &docContext);
      SEL make = NSSelectorFromString(@"animationControllerForItem:documentContext:presentingContext:options:");
      if (!reveal || ![reveal.presenter respondsToSelector:make]) return;
      id controller = ((id (*)(id, SEL, id, id, id, NSDictionary *))objc_msgSend)(reveal.presenter, make, item, docContext,
                                                                                 reveal.presentingContext, @{});
      if (!controller) return;
      // Keep reveal & rect pending until willBeginAnimation so plain clicks never arm gSXForceLookUpOwnsPress or add
      // highlight views.
      strongSelf->_pendingForceLookUpReveal = reveal;
      strongSelf->_pendingForceLookUpRect = rect;
      strongSelf->_pendingForceLookUpHasRect = YES;
      r.animationController = controller;
      return;
    }
    SXLookUpGeometry geometry;
    if (!SXLookUpGeometryFromMeasure(value, nil, view, viewportTop, &geometry)) return;
    NSRect rect = geometry.wordRect;
    if (!view.isFlipped) rect.origin.y = NSHeight(view.bounds) - NSMaxY(rect);
    Class lookup = SXLookUpDefinitionModuleClass();
    SEL sel = NSSelectorFromString(@"lookupAnimationControllerForTerm:relativeToRect:ofView:options:");
    if (![lookup respondsToSelector:sel]) return;
    // Lookup's own term indicator only appears once the popover has committed, and redraws the word in a guessed
    // font (truncated "offer…"); Safari turns it off and draws its own pressure-driven highlight, as done here.
    id controller = ((id (*)(id, SEL, NSAttributedString *, NSRect, NSView *, NSDictionary *))objc_msgSend)(
        lookup, sel, geometry.term, rect, view, SXLookUpOptionsWithoutTermIndicator());
    if (!controller) return;
    strongSelf->_pendingForceLookUpReveal = nil;
    strongSelf->_pendingForceLookUpRect = rect;
    strongSelf->_pendingForceLookUpHasRect = YES;
    r.animationController = controller;
  }];
}

+ (void)debugShowLinkLookUpForURL:(NSURL *)url rect:(NSRect)rect inView:(NSView *)view {
  static SXRevealLinkHighlight *debugReveal;
  id item = nil;
  id docContext = nil;
  NSPoint center = NSMakePoint(NSMidX(rect), NSMidY(rect));
  debugReveal = SXMakeRevealLink(url, rect, center, nil, view, &item, &docContext);
  SEL reveal = NSSelectorFromString(@"revealItem:documentContext:presentingContext:options:");
  if (!debugReveal || ![debugReveal.presenter respondsToSelector:reveal]) return;
  ((void (*)(id, SEL, id, id, id, NSDictionary *))objc_msgSend)(debugReveal.presenter, reveal, item, docContext,
                                                               debugReveal.presentingContext, @{});
}

- (void)debugForceClickAtViewPoint:(NSPoint)point inWidget:(NSView *)widget {
  SXDebugImmediateRecognizer *r = [[SXDebugImmediateRecognizer alloc] init];
  r.view = widget;
  r.location = point;
  r.state = NSGestureRecognizerStatePossible;
  static SXDebugImmediateRecognizer *keep;
  keep = r;
  [self sx_prepareForceTouchLookUpForRecognizer:(NSImmediateActionGestureRecognizer *)r];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    id c = r.animationController;
    NSLog(@"[SXForceDebug] controller %@ (%@)", c, NSStringFromClass([c class]));
    if (!c) return;
    r.state = NSGestureRecognizerStateBegan;
    [self sx_forceTouchLookUpWillBeginForRecognizer:(NSImmediateActionGestureRecognizer *)r];
    SEL begin = NSSelectorFromString(@"recognizerWillBeginAnimation:");
    SEL update = NSSelectorFromString(@"recognizerDidUpdateAnimation:");
    SEL complete = NSSelectorFromString(@"recognizerDidCompleteAnimation:");
    NSLog(@"[SXForceDebug] responds begin=%d update=%d complete=%d", [c respondsToSelector:begin],
          [c respondsToSelector:update], [c respondsToSelector:complete]);
    if ([c respondsToSelector:begin]) ((void (*)(id, SEL, id))objc_msgSend)(c, begin, r);
    // SAFARIUM_DEBUG_FORCE_RAMP_MS: how long the simulated press takes to reach the deep click (default 600 ms).
    const char *rampEnv = getenv("SAFARIUM_DEBUG_FORCE_RAMP_MS");
    double step = (rampEnv ? MAX(30.0, atof(rampEnv)) : 600.0) / 30.0 / 1000.0;
    __weak SXBrowserTab *weakTab = self;
    for (int i = 1; i <= 30; i++) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(i * step * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        r.animationProgress = i / 30.0;
        if ([c respondsToSelector:update]) ((void (*)(id, SEL, id))objc_msgSend)(c, update, r);
        [weakTab sx_forceTouchLookUpProgress:r.animationProgress];
        if (i == 30) {
          r.state = NSGestureRecognizerStateEnded;
          if ([c respondsToSelector:complete]) ((void (*)(id, SEL, id))objc_msgSend)(c, complete, r);
          [weakTab sx_forceTouchLookUpCommittedForRecognizer:(NSImmediateActionGestureRecognizer *)r];
          NSLog(@"[SXForceDebug] completed");
        }
      });
    }
  });
}

// `rect` is the word (or link) in `view`'s own coordinates. Replaces the previous press's highlight.
- (SXLookUpHighlightView *)sx_showForceTouchHighlightForRect:(NSRect)rect inView:(NSView *)view {
  [_forceLookUpHighlight fadeOutAndRemove];
  _forceLookUpHighlight = nil;
  NSView *parent = view.superview;
  if (!parent || NSIsEmptyRect(rect)) return nil;
  // A sibling above Chromium's view: subviews of the RWHV itself can end up under the CALayerHost it re-adds.
  SXLookUpHighlightView *highlight = [[SXLookUpHighlightView alloc] initWithWordRect:[view convertRect:rect toView:parent]];
  [parent addSubview:highlight positioned:NSWindowAbove relativeTo:view];
  _forceLookUpHighlight = highlight;
  gSXActiveLookUpHighlight = highlight;
  return highlight;
}

- (void)sx_waitForForceTouchLookUpHitTest {
  if (!_forceLookUpHitTestPending) return;
  // Nested default-mode run loop: the CEF pump (common modes) and the main-queue completion both run in it. Events
  // are only queued, not dispatched. 0.25 s bounds a page whose main thread is busy.
  CFTimeInterval start = CACurrentMediaTime(), deadline = start + 0.25;
  while (_forceLookUpHitTestPending && !_isClosed && CACurrentMediaTime() < deadline) {
    [NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.004]];
  }
  if (getenv("SAFARIUM_SCROLL_DEBUG")) {
    NSLog(@"[SXForceDebug] waited %.1f ms for hit test (answered=%d)", (CACurrentMediaTime() - start) * 1000.0,
          !_forceLookUpHitTestPending);
  }
}

- (void)sx_forceTouchLookUpWillBeginForRecognizer:(NSImmediateActionGestureRecognizer *)recognizer {
  SXRevealLinkHighlight *pendingReveal =
      [_pendingForceLookUpReveal isKindOfClass:SXRevealLinkHighlight.class] ? _pendingForceLookUpReveal : nil;
  NSRect rect = _pendingForceLookUpRect;
  BOOL hasRect = _pendingForceLookUpHasRect;
  _pendingForceLookUpReveal = nil;
  _pendingForceLookUpHasRect = NO;

  // Dismiss any older Look Up popover before promoting the new one.
  [self sx_dismissActiveLookUp];

  gSXForceLookUpOwnsPress = YES;
  gSXForceLookUpOwnsPressAt = CACurrentMediaTime();
  // Immediately swallow mouseDragged to Chromium so finger drift during the force press cannot start an HTML5 link
  // drag (which collides with the Reveal popover and permanently wedges Chromium's cursor updates).
  _forceLookUpSuppressingMouse = YES;
  _forceLookUpSwallowNextMouseUp = NO;

  NSView *view = recognizer.view;
  SXLookUpHighlightView *highlight = (hasRect && view) ? [self sx_showForceTouchHighlightForRect:rect inView:view] : nil;
  if (pendingReveal) {
    _forceLookUpReveal = pendingReveal;
    __weak SXBrowserTab *weakSelf = self;
    __weak SXLookUpHighlightView *weakHighlight = highlight;
    __weak SXRevealLinkHighlight *weakReveal = pendingReveal;
    pendingReveal.onStop = ^{
      [weakHighlight fadeOutAndRemove];
      SXBrowserTab *tab = weakSelf;
      if (tab && tab->_forceLookUpReveal == weakReveal) {
        tab->_forceLookUpReveal = nil;
      }
    };
  }
  [self sx_suppressNextPageClick];
}

- (void)sx_forceTouchLookUpProgress:(CGFloat)progress {
  [_forceLookUpHighlight setPressProgress:progress];
}

- (void)sx_forceTouchLookUpCommittedForRecognizer:(NSImmediateActionGestureRecognizer *)recognizer {
  [_forceLookUpHighlight commit];
  [self sx_cancelOpenMouseDownInWidget:recognizer.view];
}

- (void)sx_forceTouchLookUpCancelledCommitted:(BOOL)committed {
  _pendingForceLookUpReveal = nil;
  _pendingForceLookUpHasRect = NO;
  if (!committed) {
    gSXForceLookUpOwnsPress = NO;
    _forceLookUpSuppressingMouse = NO;
    _forceLookUpSwallowNextMouseUp = NO;
    [_forceLookUpHighlight fadeOutAndRemove];
    _forceLookUpHighlight = nil;
    if ([_forceLookUpReveal isKindOfClass:SXRevealLinkHighlight.class]) {
      ((SXRevealLinkHighlight *)_forceLookUpReveal).onStop = nil;
    }
    _forceLookUpReveal = nil;
    [self sx_allowPageClick];
  } else if (!(NSEvent.pressedMouseButtons & 1)) {
    _forceLookUpSuppressingMouse = NO;
    _forceLookUpSwallowNextMouseUp = NO;
  }
}

- (void)sx_dismissActiveLookUp {
  SXRevealLinkHighlight *reveal =
      [_forceLookUpReveal isKindOfClass:SXRevealLinkHighlight.class] ? _forceLookUpReveal : nil;
  _forceLookUpReveal = nil;
  _pendingForceLookUpReveal = nil;
  _pendingForceLookUpHasRect = NO;
  if (reveal) {
    reveal.onStop = nil;
    id presenter = reveal.presenter;
    SEL contentChanged = NSSelectorFromString(@"contentChanged");
    if (presenter && [presenter respondsToSelector:contentChanged]) {
      ((void (*)(id, SEL))objc_msgSend)(presenter, contentChanged);
    }
  }
  [_forceLookUpHighlight fadeOutAndRemove];
  _forceLookUpHighlight = nil;
}

- (void)sx_clearForceLookUpMouseSuppression {
  _forceLookUpSuppressingMouse = NO;
  _forceLookUpSwallowNextMouseUp = NO;
}

- (BOOL)sx_shouldSwallowMouseDragged {
  return _forceLookUpSuppressingMouse;
}

- (BOOL)sx_shouldSwallowMouseUp {
  if (_forceLookUpSwallowNextMouseUp) {
    _forceLookUpSuppressingMouse = NO;
    _forceLookUpSwallowNextMouseUp = NO;
    return YES;
  }
  _forceLookUpSuppressingMouse = NO;
  return NO;
}

- (void)sx_cancelOpenMouseDownInWidget:(NSView * _Nullable)widget {
  if (!widget || !widget.window || !gSXOrigRWHVMouseUp) return;
  Ivar iv = class_getInstanceVariable(widget.class, "_hasOpenMouseDown");
  BOOL openDown = iv ? *(BOOL *)((uint8_t *)(__bridge void *)widget + ivar_getOffset(iv)) : NO;
  if (!openDown) return;
  // End Chromium's open mouse-down at an off-bounds point so Blink immediately clears mouse_pressed_ without firing
  // a click on the link or starting a drag, and without waiting for a real mouseUp (which may land in the popover).
  NSEvent *cancelUp = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp
                                         location:NSMakePoint(-10000.0, -10000.0)
                                    modifierFlags:0
                                        timestamp:NSProcessInfo.processInfo.systemUptime
                                     windowNumber:widget.window.windowNumber
                                          context:nil
                                      eventNumber:0
                                       clickCount:1
                                         pressure:0.0];
  if (cancelUp) {
    gSXOrigRWHVMouseUp(widget, @selector(mouseUp:), cancelUp);
    _forceLookUpSwallowNextMouseUp = YES;
  }
}

- (void)sx_suppressNextPageClick {
  static NSString *const kSuppress =
      @"(() => { const old = window.__sxForceClickStop; if (old) removeEventListener('click', old, true);"
       " const stop = e => { e.preventDefault(); e.stopImmediatePropagation(); removeEventListener('click', stop, true);"
       " window.__sxForceClickStop = null; }; window.__sxForceClickStop = stop; addEventListener('click', stop, true);"
       " const clear = () => { removeEventListener('click', stop, true); removeEventListener('pointerdown', clear, true);"
       " removeEventListener('keydown', clear, true);"
       " if (window.__sxForceClickStop === stop) window.__sxForceClickStop = null; };"
       " addEventListener('pointerdown', clear, true); addEventListener('keydown', clear, true); setTimeout(clear, 2000); })()";
  [self sendDevToolsMethod:@"Runtime.evaluate" paramsJSON:SXEvalParamsJSON(kSuppress) timeout:0.5 completion:^(BOOL, NSString *) {}];
}

- (void)sx_allowPageClick {
  static NSString *const kAllow =
      @"(() => { const stop = window.__sxForceClickStop; if (stop) removeEventListener('click', stop, true);"
       " window.__sxForceClickStop = null; })()";
  [self sendDevToolsMethod:@"Runtime.evaluate" paramsJSON:SXEvalParamsJSON(kAllow) timeout:0.5 completion:^(BOOL, NSString *) {}];
}

static NSComparisonResult SXOrderViewToBack(__kindof NSView * _Nonnull v1,
                                            __kindof NSView * _Nonnull v2,
                                            void * _Nullable context) {
  NSView *target = (__bridge NSView *)context;
  if (v1 == target) return NSOrderedAscending;
  if (v2 == target) return NSOrderedDescending;
  return NSOrderedSame;
}

- (void)captureSnapshotWithCompletion:(void (^)(NSImage * _Nullable image))completion {
  [self captureSnapshotForceRefresh:NO completion:completion];
}

- (void)prewarmHiddenSurfaceForReveal {
  if (_isClosed || _tabActiveState || !self.hostView.isHidden ||
      !self.hostView.superview || !self.hostView.window) {
    return;
  }
  NSView *superview = self.hostView.superview;
  if (superview.subviews.count > 1 && superview.subviews.firstObject != self.hostView) {
    [superview sortSubviewsUsingFunction:SXOrderViewToBack context:(__bridge void *)self.hostView];
  }
  if (!NSEqualRects(self.hostView.frame, superview.bounds)) {
    self.hostView.frame = superview.bounds;
  }
  self.hostView.hidden = NO;
  self.hostView.alphaValue = 1.0;
  self.hostView.layer.hidden = NO;
  SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, NO);
  if (_browser && _browser->GetHost()) {
    _browser->GetHost()->WasHidden(false);
    _browser->GetHost()->NotifyScreenInfoChanged();
  }
  [self.runtime scheduleMessagePumpWorkWithDelayMs:0];
}

- (void)setLiveOverviewMirrorActive:(BOOL)active {
  if (_isClosed) {
    _liveOverviewMirrorActive = NO;
    return;
  }
  if (active) {
    // Never wake a background tab the user has not visited yet: unhiding it switches Blink's
    // document.visibilityState to 'visible' and causes sites like YouTube to start playing video.
    if (_tabActiveState || _liveOverviewMirrorActive || !_hasEverBeenActivated) {
      return;
    }
    NSView *superview = self.hostView.superview;
    if (!superview || !self.hostView.window) {
      return;
    }
    _liveOverviewMirrorActive = YES;
    _liveOverviewMirrorUnhidHost = self.hostView.isHidden;
    if (!_liveOverviewMirrorUnhidHost) {
      // Already warm in memory behind the opaque divider: keep its existing z-order & live CALayerHost.
      return;
    }
    // Order behind the active tab inside webContentHost so even under translucent chrome the active tab stays frontmost.
    if (superview.subviews.count > 1 && superview.subviews.firstObject != self.hostView) {
      [superview sortSubviewsUsingFunction:SXOrderViewToBack context:(__bridge void *)self.hostView];
    }
    if (!NSEqualRects(self.hostView.frame, superview.bounds)) {
      self.hostView.frame = superview.bounds;
    }
    self.hostView.hidden = NO;
    self.hostView.alphaValue = 1.0;
    self.hostView.layer.hidden = NO;
    SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, NO);
    if (_browser && _browser->GetHost()) {
      _browser->GetHost()->WasHidden(false);
      _browser->GetHost()->NotifyScreenInfoChanged();
    }
    [self.runtime scheduleMessagePumpWorkWithDelayMs:0];
  } else {
    if (!_liveOverviewMirrorActive) {
      return;
    }
    BOOL shouldRehide = _liveOverviewMirrorUnhidHost;
    _liveOverviewMirrorActive = NO;
    _liveOverviewMirrorUnhidHost = NO;
    if (_tabActiveState || !shouldRehide) {
      return;
    }
    self.hostView.hidden = YES;
    self.hostView.alphaValue = 0.0;
    self.hostView.layer.hidden = YES;
    SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, YES);
    if (!_hasEverBeenActivated && _browser && _browser->GetHost()) {
      _browser->GetHost()->WasHidden(true);
    }
  }
}

- (void)runSnapshotCaptureAttempt:(int)attempt
              temporarilyUnhidden:(BOOL)needTemporaryUnhide
                 finishAndRestore:(void (^)(NSImage * _Nullable))finishAndRestore {
  if (!_client || !_browser || _isClosed) {
    finishAndRestore(nil);
    return;
  }
  NSSize curLogicalSize = self.hostView.bounds.size;
  CGFloat backingScale = self.hostView.window ? self.hostView.window.backingScaleFactor : 2.0;
  if (backingScale < 1.0) backingScale = 2.0;
  CGFloat capturedScrollY = self.scrollY;
  NSInteger capturedEntryID = self.currentNavigationEntryID;
  __weak SXBrowserTab *weakSelf = self;

  _client->CaptureFullSnapshotPNG(
      (double)curLogicalSize.width, (double)curLogicalSize.height,
      [weakSelf, curLogicalSize, backingScale, capturedScrollY, capturedEntryID, needTemporaryUnhide, attempt, finishAndRestore](const std::string& pngBytes) {
    if (pngBytes.empty()) {
      dispatch_async(dispatch_get_main_queue(), ^{
        finishAndRestore(nil);
      });
      return;
    }
    NSData *data = [NSData dataWithBytes:pngBytes.data() length:pngBytes.size()];
    dispatch_async(SXPreviewSnapshotDecodeQueue(), ^{
      NSImage *image = nil;
      id standbySurface = nil;
      NSSize pointSize = curLogicalSize;
      @autoreleasepool {
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
        if (src) {
          NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCacheImmediately : @YES };
          CGImageRef cgImg = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
          CFRelease(src);
          if (cgImg) {
            CGFloat pw = (CGFloat)CGImageGetWidth(cgImg);
            CGFloat ph = (CGFloat)CGImageGetHeight(cgImg);
            if (pw >= 2.0 && ph >= 2.0) {
              pointSize = NSMakeSize(pw / backingScale, ph / backingScale);
            }
            image = [[NSImage alloc] initWithCGImage:cgImg size:pointSize];
            standbySurface = SXCopyImageToIOSurface(cgImg);
            CGImageRelease(cgImg);
          }
        }
      }
      dispatch_async(dispatch_get_main_queue(), ^{
        SXBrowserTab *inner = weakSelf;
        if (!inner || inner->_isClosed) {
          finishAndRestore(image);
          return;
        }
        NSSize latestSize = inner.hostView.bounds.size;
        BOOL sizeMismatched = image != nil &&
                              latestSize.width > 10.0 && latestSize.height > 10.0 &&
                              (fabs(pointSize.width - latestSize.width) > 8.0 ||
                               fabs(pointSize.height - latestSize.height) > 8.0);
        // Heavy responsive pages (e.g. YouTube) can commit their resized compositor frame slightly after
        // the initial wake-up window. Retry once before re-hiding so the thumbnail matches the new size.
        if (needTemporaryUnhide && sizeMismatched && attempt == 0 &&
            !inner->_tabActiveState && inner.hostView.window != nil) {
          if (inner->_browser && inner->_browser->GetHost()) {
            inner->_browser->GetHost()->NotifyScreenInfoChanged();
          }
          dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.16 * NSEC_PER_SEC)),
                         dispatch_get_main_queue(), ^{
            [weakSelf runSnapshotCaptureAttempt:1
                            temporarilyUnhidden:needTemporaryUnhide
                               finishAndRestore:finishAndRestore];
          });
          return;
        }
        if (image) {
          inner.cachedSnapshot = image;
          if (standbySurface && !sizeMismatched &&
              capturedEntryID == inner.currentNavigationEntryID &&
              !inner->_freezeOverlay) {
            inner->_standbyImage = standbySurface;
            inner->_standbyScale = backingScale;
            inner->_standbyCapturedAt = CACurrentMediaTime();
            inner->_standbyScrollY = capturedScrollY;
            inner->_standbyEntryID = capturedEntryID;
            inner->_standbyDirtyFromScroll = NO;
          } else if (sizeMismatched) {
            SXFreezeLog(@"standby-clear snapshot-size");
            inner->_standbyImage = nil;
            inner->_standbyEntryID = 0;
          }
        }
        finishAndRestore(image);
      });
    });
  });
}

- (void)captureSnapshotForceRefresh:(BOOL)forceRefresh
                         completion:(void (^)(NSImage * _Nullable image))completion {
  if (!completion) {
    return;
  }
  if (!_client || !_browser || _isClosed) {
    NSImage *fallback = self.cachedSnapshot;
    dispatch_async(dispatch_get_main_queue(), ^{
      completion(fallback);
    });
    return;
  }

  NSSize logicalSize = self.hostView.bounds.size;
  if (self.hostView.superview && (logicalSize.width < 10.0 || logicalSize.height < 10.0)) {
    logicalSize = self.hostView.superview.bounds.size;
  }
  NSImage *existing = self.cachedSnapshot;
  BOOL existingSizeMatches = existing != nil &&
                             logicalSize.width > 10.0 && logicalSize.height > 10.0 &&
                             fabs(existing.size.width - logicalSize.width) <= 6.0 &&
                             fabs(existing.size.height - logicalSize.height) <= 6.0;

  // For lightweight non-forced callers (e.g. hover previews), return cached crisp snapshot when size still matches.
  if (!forceRefresh && self.hostView.isHidden && existing && existingSizeMatches) {
    dispatch_async(dispatch_get_main_queue(), ^{
      completion(existing);
    });
    return;
  }

  BOOL needTemporaryUnhide = self.hostView.isHidden &&
                             self.hostView.superview != nil &&
                             self.hostView.window != nil &&
                             !_tabActiveState;
  if (self.hostView.isHidden && !needTemporaryUnhide) {
    // Detached/windowless hidden tab cannot render a new surface; return cached fallback.
    dispatch_async(dispatch_get_main_queue(), ^{
      completion(existing);
    });
    return;
  }

  if (needTemporaryUnhide) {
    // Order behind the active tab (lowest z-index inside webContentHost) and unhide without stealing focus
    // or audio mute state, so Chromium lays out and composites a fresh frame at the current window size invisibly.
    NSView *superview = self.hostView.superview;
    if (superview.subviews.count > 1 && superview.subviews.firstObject != self.hostView) {
      [superview sortSubviewsUsingFunction:SXOrderViewToBack context:(__bridge void *)self.hostView];
    }
    if (!NSEqualRects(self.hostView.frame, superview.bounds)) {
      self.hostView.frame = superview.bounds;
    }
    logicalSize = self.hostView.bounds.size;
    self.hostView.hidden = NO;
    self.hostView.alphaValue = 1.0;
    self.hostView.layer.hidden = NO;
    SXSyncSubviewHierarchy(self.hostView, self.hostView.bounds, NO);
    if (_browser && _browser->GetHost()) {
      _browser->GetHost()->WasHidden(false);
      _browser->GetHost()->NotifyScreenInfoChanged();
    }
    [self.runtime scheduleMessagePumpWorkWithDelayMs:0];
  }

  __weak SXBrowserTab *weakSelf = self;
  void (^finishAndRestore)(NSImage * _Nullable) = ^(NSImage * _Nullable resultImage) {
    SXBrowserTab *strongSelf = weakSelf;
    if (strongSelf && needTemporaryUnhide && !strongSelf->_tabActiveState && !strongSelf->_isClosed) {
      strongSelf.hostView.hidden = YES;
      strongSelf.hostView.alphaValue = 0.0;
      strongSelf.hostView.layer.hidden = YES;
      SXSyncSubviewHierarchy(strongSelf.hostView, strongSelf.hostView.bounds, YES);
      if (!strongSelf->_hasEverBeenActivated && strongSelf->_browser && strongSelf->_browser->GetHost()) {
        strongSelf->_browser->GetHost()->WasHidden(true);
      }
    }
    completion(resultImage ?: strongSelf.cachedSnapshot);
  };

  if (needTemporaryUnhide) {
    // Allow Blink + Viz to lay out and commit a fresh frame at the current bounds before CopyFromSurface.
    NSTimeInterval settleDelay = existingSizeMatches ? 0.065 : 0.13;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(settleDelay * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
      [weakSelf runSnapshotCaptureAttempt:0
                      temporarilyUnhidden:needTemporaryUnhide
                         finishAndRestore:finishAndRestore];
    });
  } else {
    [self runSnapshotCaptureAttempt:0
                temporarilyUnhidden:NO
                   finishAndRestore:finishAndRestore];
  }
}

#pragma mark Internal Delegate Dispatchers

- (void)handleURLChanged:(NSURL *)url {
  NSString *prevHost = self.currentURL.host.lowercaseString ?: @"";
  NSString *newHost = url.host.lowercaseString ?: @"";
  NSString *prevScheme = self.currentURL.scheme.lowercaseString ?: @"";
  NSString *newScheme = url.scheme.lowercaseString ?: @"";
  NSString *prevPath = self.currentURL.path ?: @"";
  NSString *newPath = url.path ?: @"";
  NSString *prevQuery = self.currentURL.query ?: @"";
  NSString *newQuery = url.query ?: @"";
  BOOL originChanged = ![prevHost isEqualToString:newHost] || ![prevScheme isEqualToString:newScheme];
  BOOL routeChanged = originChanged || ![prevPath isEqualToString:newPath] || ![prevQuery isEqualToString:newQuery];

  self.currentURL = url;
  // Invalidate stale standby/cached previews on same-origin SPA route changes (e.g. YouTube /watch -> /)
  // so Tab Overview and transitions never flash an earlier page's frame.
  if (routeChanged) {
    // A same-document route change (e.g. SPA pushState/popstate closing a modal/lightbox) commits
    // without OnLoadStart or a RenderWidgetHostView swap. Mark any pre-commit freeze generation
    // committed so a still-in-flight async CaptureFreezeFrameFast cannot land late and slam a
    // mid-animation screenshot on top of the live page.
    if (!_mainFrameLoading && !_freezeOverlay && _freezeCommittedGeneration != _freezeGeneration) {
      SXFreezeLog(@"same-doc-route-commit gen=%lu", (unsigned long)_freezeGeneration);
      _freezeCommittedGeneration = _freezeGeneration;
      _freezeImage = nil;
      _pendingMainFrameNavigation = NO;
    }
    SXFreezeLog(@"standby-clear route");
    _lastRouteChangeAt = CACurrentMediaTime();
    _standbyImage = nil;
    _standbyEntryID = 0;
    self.cachedSnapshot = nil;
    _previewCaptureGeneration += 1;
    // Take a fresh copy once the new route has painted: a full navigation started from it (YouTube's logo
    // click) can commit before its own capture lands, and the copy is then the only cover.
    __weak SXBrowserTab *weakRouteSelf = self;
    NSURL *routeURL = url;
    for (NSNumber *delay in @[ @0.7, @2.0 ]) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay.doubleValue * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        SXBrowserTab *strongSelf = weakRouteSelf;
        if (!strongSelf || strongSelf->_isClosed || !strongSelf->_tabActiveState) return;
        if (![strongSelf.currentURL isEqual:routeURL] || strongSelf->_pendingMainFrameNavigation) return;
        [strongSelf capturePeriodicPreviewIfEligibleForce:YES];
      });
    }
  }
  // Re-sync top inset and scroll metrics on every URL commit (including BFCache Back/Forward restores,
  // where the cached renderer closure may otherwise hold stale pre-navigation scroll heights or insets).
  if (originChanged) {
    _hasRendererScaleTelemetry = NO;
  }
  [self pushTopContentInsetToMainFrame];
  [self probeScrollStateAtCSSPoint:NSMakePoint(-1, -1)];
  if (originChanged) {
    _previewCaptureGeneration += 1;
    _pendingPageBackgroundReset = YES;
    if (self.fixedHeaderColor != nil) {
      _pendingOriginThemeReset = YES;
    }
    self.faviconGeneration += 1;
    if (self.favicon != nil) {
      self.favicon = nil;
      if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateFavicon:)]) {
        [self.delegate browserTab:self didUpdateFavicon:nil];
      }
    }
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didChangeURL:)]) {
    [self.delegate browserTab:self didChangeURL:url];
  }
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)handleTitleChanged:(NSString *)title {
  NSString *clean = title ?: @"";
  // Avoid overwriting a real page's title with transient "about:blank" during initial load.
  if ([clean caseInsensitiveCompare:@"about:blank"] == NSOrderedSame &&
      self.currentURL &&
      [self.currentURL.absoluteString caseInsensitiveCompare:@"about:blank"] != NSOrderedSame) {
    return;
  }
  self.title = clean;
  if ([self.delegate respondsToSelector:@selector(browserTab:didChangeTitle:)]) {
    [self.delegate browserTab:self didChangeTitle:clean];
  }
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)handleFullscreenModeChanged:(BOOL)fullscreen {
  if ([self.delegate respondsToSelector:@selector(browserTab:didChangeFullscreenMode:)]) {
    [self.delegate browserTab:self didChangeFullscreenMode:fullscreen];
  }
}

- (void)exitHTMLFullscreen {
  if (!_browser) return;
  CefRefPtr<CefFrame> mainFrame = _browser->GetMainFrame();
  if (!mainFrame) return;
  mainFrame->ExecuteJavaScript(
      "try{if(document.fullscreenElement){document.exitFullscreen().catch(function(){});}"
      "else if(document.webkitFullscreenElement&&document.webkitExitFullscreen){document.webkitExitFullscreen();}}catch(_){}",
      mainFrame->GetURL(), 0);
}

- (void)handleLoadingStateChanged:(BOOL)isLoading
                        canGoBack:(BOOL)canGoBack
                     canGoForward:(BOOL)canGoForward {
  self.canGoBack = canGoBack;
  self.canGoForward = canGoForward;

  // Ignore subframe-only loading bursts (e.g. Bitwarden password-field autofill iframe injection)
  // so clicking a password input never flashes the address bar progress bar.
  // Allow loading=YES whenever the main frame is loading or a main-frame navigation is in flight
  // awaiting its response/commit (_pendingMainFrameNavigation).
  if (isLoading && !_mainFrameLoading && !_pendingMainFrameNavigation) {
    if ([self.delegate respondsToSelector:@selector(browserTab:didChangeLoadingState:canGoBack:canGoForward:)]) {
      [self.delegate browserTab:self
          didChangeLoadingState:self.loading
                      canGoBack:canGoBack
                   canGoForward:canGoForward];
    }
    return;
  }

  BOOL wasLoading = self.loading;
  if (isLoading && !wasLoading && !_mainFrameLoading && !_pendingMainFrameNavigation) {
    // Renderer-initiated history navigations (history.back(), back/forward cache) never reach OnBeforeBrowse.
    [self handleMainFrameNavigationWillStart];
  }
  BOOL wasMainLoading = NO;
  if (!isLoading) {
    wasMainLoading = _mainFrameLoading || _pendingMainFrameNavigation;
    _pendingMainFrameNavigation = NO;
    _mainFrameLoading = NO;
    if (_freezeCommittedGeneration != _freezeGeneration) {
      // Navigation ended without committing a new document (download, 204, cancelled): unfreeze.
      // Ignore unrelated subframe bursts finishing while a main-frame navigation is still awaiting commit.
      if (_freezeIncomingGeneration == _freezeGeneration) {
        [self releaseFreezeFrameAfterLoadIfStillHeld];
      } else if (wasMainLoading) {
        [self discardFreezeFrame];
      }
    } else if (wasMainLoading || _freezeOverlay || _suppressFreezeForActiveNavigation) {
      [self releaseFreezeFrameAfterLoadIfStillHeld];
    }
  }
  self.loading = isLoading;
  if (isLoading && !wasLoading && self.estimatedProgress >= 0.99) {
    self.estimatedProgress = 0.0;
  } else if (!isLoading) {
    self.estimatedProgress = 1.0;
    if (wasLoading && wasMainLoading) {
      if (!_tabActiveState || self.hostView.isHidden) {
        // Tab finished loading in the background: drop any stale mid-load skeleton standby so
        // switching back shows the completed page rather than an earlier half-loaded frame.
        SXFreezeLog(@"standby-clear bg-load-end");
        _standbyImage = nil;
        _standbyEntryID = 0;
      }
      __weak SXBrowserTab *weakSelf = self;
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.6 * NSEC_PER_SEC)),
                     dispatch_get_main_queue(), ^{
        SXBrowserTab *strongSelf = weakSelf;
        if (strongSelf) {
          [strongSelf capturePeriodicPreviewIfEligibleForce:YES];
        }
      });
    }
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didChangeLoadingState:canGoBack:canGoForward:)]) {
    [self.delegate browserTab:self
        didChangeLoadingState:isLoading
                    canGoBack:canGoBack
                 canGoForward:canGoForward];
  }
}

- (void)handleProgressChanged:(double)progress {
  if (!_mainFrameLoading && !self.loading) {
    return;
  }
  double clamped = MAX(0.0, MIN(1.0, progress));
  self.estimatedProgress = clamped;
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateProgress:)]) {
    [self.delegate browserTab:self didUpdateProgress:clamped];
  }
}

/// A cross-document commit swaps in a new RenderWidgetHostViewCocoa that is not first responder, so the new page
/// had no focus (document.hasFocus() false) even with the window key: autofocused fields could not be typed into
/// until clicked, and Bitwarden skips positioning its inline menu without page focus, leaving its frames as bare
/// blue boxes at the top-left. Hand focus to the new view when keyboard focus was on the page or nowhere (never
/// while an AppKit text field such as the address bar is being edited).
- (void)restoreWebContentFocusAfterCommit {
  if (_isClosed || !_tabActiveState || self.hostView.isHidden) return;
  NSWindow *window = self.hostView.window;
  if (!window || !window.isKeyWindow) return;
  NSResponder *fr = window.firstResponder;
  if ([fr isKindOfClass:[NSText class]] || [fr isKindOfClass:[NSTextField class]]) return;
  BOOL focusOnPageOrNowhere = (fr == nil || fr == window ||
                               ([fr isKindOfClass:[NSView class]] && [(NSView *)fr isDescendantOf:self.hostView]));
  if (!focusOnPageOrNowhere) return;
  NSView *rwhv = SXFindFocusableWebView(self.hostView, self.hostView.devToolsContainer);
  if (rwhv && fr != rwhv) [window makeFirstResponder:rwhv];
  if (_browser && _browser->GetHost()) _browser->GetHost()->SetFocus(true);
}

- (void)handleMainFrameLoadStart {
  _projectedColor = _prePinchColor = nil;
  _visualPageX = 0;
  [self removePinchImage];
  _hasRendererScaleTelemetry = NO;
  _pageScale = 1.0;
  [self pushTopContentInsetToMainFrame];
  [self restoreWebContentFocusAfterCommit];
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  SXStripRenderWidgetTransitionsInView(self.hostView);
  [CATransaction commit];
  // The new view can be attached a turn later; check again once it is in place.
  __weak SXBrowserTab *weakFocusSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.05 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    [weakFocusSelf restoreWebContentFocusAfterCommit];
  });
  [self installFreezeFrameForCommitIfReady];
  _pendingMainFrameNavigation = NO;
  _mainFrameLoading = YES;
  [self.runtime notifyNavigationBurst];
  [self.colorSampler notifyNavigationStarted];
  [self sx_dismissActiveLookUp];
  self.domEdgeUntrusted = NO;
  [self.domEdgeConfirmedKeys removeAllObjects];
  self.domEdgeColor = nil;
  self.viewportOverlay = NO;
  self.domFixedHeaderColor = nil;
  if (self.fixedHeaderColor != nil) {
    _pendingOriginThemeReset = YES;
  }
  [self cancelSettledScrollSnapshotTimer];
  self.estimatedProgress = 0.0;
  self.loading = YES;
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateProgress:)]) {
    [self.delegate browserTab:self didUpdateProgress:0.0];
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didChangeLoadingState:canGoBack:canGoForward:)]) {
    [self.delegate browserTab:self
        didChangeLoadingState:YES
                    canGoBack:self.canGoBack
                 canGoForward:self.canGoForward];
  }
}

- (void)handleKeyboardNavigateBack {
  if ([self.delegate respondsToSelector:@selector(browserTabDidRequestNavigateBack:)]) {
    [self.delegate browserTabDidRequestNavigateBack:self];
  } else {
    [self goBack];
  }
}

- (void)handleKeyboardNavigateForward {
  if ([self.delegate respondsToSelector:@selector(browserTabDidRequestNavigateForward:)]) {
    [self.delegate browserTabDidRequestNavigateForward:self];
  } else {
    [self goForward];
  }
}

- (void)handleSpaceScrollDirection:(int)direction
                          isRepeat:(BOOL)isRepeat
                         fractionX:(double)fx
                         fractionY:(double)fy
                            isLine:(BOOL)isLine {
  [[NSNotificationCenter defaultCenter]
      postNotificationName:@"SXBrowserTabRequestSpaceScrollNotification"
                    object:self
                  userInfo:@{
                    @"tabIdentifier" : self.tabIdentifier ?: @"",
                    @"direction" : @(direction),
                    @"isRepeat" : @(isRepeat),
                    @"fractionX" : @(fx),
                    @"fractionY" : @(fy),
                    @"isLine" : @(isLine)
                  }];
}

- (void)handleDragImageInfoNaturalWidth:(double)naturalWidth
                          naturalHeight:(double)naturalHeight
                               boxWidth:(double)boxWidth
                              boxHeight:(double)boxHeight
                              objectFit:(NSString *)objectFit {
  self.dragImgNaturalWidth = naturalWidth;
  self.dragImgNaturalHeight = naturalHeight;
  self.dragImgBoxWidth = boxWidth;
  self.dragImgBoxHeight = boxHeight;
  self.dragImgObjectFit = objectFit ?: @"";
  self.dragImgTimestamp = (naturalWidth > 0 && naturalHeight > 0) ? CACurrentMediaTime() : 0.0;
}

- (BOOL)consumeRecentDragImageNaturalWidth:(double *)natW
                             naturalHeight:(double *)natH
                                  boxWidth:(double *)boxW
                                 boxHeight:(double *)boxH
                                 objectFit:(NSString * _Nullable * _Nonnull)objectFit {
  CFTimeInterval age = CACurrentMediaTime() - self.dragImgTimestamp;
  BOOL valid = (self.dragImgTimestamp > 0.0 && age >= 0.0 && age < 1.5 &&
                self.dragImgNaturalWidth > 0.0 && self.dragImgNaturalHeight > 0.0);
  if (valid) {
    if (natW) *natW = self.dragImgNaturalWidth;
    if (natH) *natH = self.dragImgNaturalHeight;
    if (boxW) *boxW = self.dragImgBoxWidth;
    if (boxH) *boxH = self.dragImgBoxHeight;
    *objectFit = self.dragImgObjectFit ?: @"";
  }
  self.dragImgTimestamp = 0.0;
  return valid;
}

- (NSUInteger)currentFaviconGeneration {
  return self.faviconGeneration;
}

- (void)handleFaviconLoaded:(nullable NSImage *)favicon {
  [self handleFaviconLoaded:favicon forGeneration:self.faviconGeneration];
}

- (void)handleFaviconLoaded:(nullable NSImage *)favicon forGeneration:(NSUInteger)generation {
  if (generation != self.faviconGeneration) {
    return;
  }
  self.favicon = favicon;
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateFavicon:)]) {
    [self.delegate browserTab:self didUpdateFavicon:favicon];
  }
}

- (void)handleMainFrameLoadEnd:(int)httpStatusCode {
  _pendingMainFrameNavigation = NO;
  _mainFrameLoading = NO;
  [self releaseFreezeFrameAfterLoadIfStillHeld];
  [self flushPendingOriginThemeResetIfNeeded];
  [self.colorSampler notifyMainFrameLoadEnded];
  __weak SXBrowserTab *weakSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.85 * NSEC_PER_SEC)),
                 dispatch_get_main_queue(), ^{
    SXBrowserTab *strongSelf = weakSelf;
    if (strongSelf) {
      [strongSelf capturePeriodicPreviewIfEligibleForce:YES];
    }
  });
}

- (void)handleMainFrameLoadError:(NSInteger)errorCode
                       errorText:(NSString *)errorText
                       failedURL:(NSURL *)failedURL {
  _pendingMainFrameNavigation = NO;
  _mainFrameLoading = NO;
  [self discardFreezeFrame];
  [self flushPendingOriginThemeResetIfNeeded];
  self.loading = NO;
  self.estimatedProgress = 1.0;
  if ([self.delegate respondsToSelector:@selector(browserTab:didFailLoadURL:errorCode:errorText:)]) {
    [self.delegate browserTab:self
               didFailLoadURL:failedURL
                    errorCode:errorCode
                    errorText:errorText];
  }
}

- (void)handleRenderProcessTerminatedWithStatus:(NSInteger)status errorCode:(NSInteger)errorCode {
  if (_isClosed) return;
  [self clearAudibleFrames];  // a dead renderer can't report its pagehide
  _pendingMainFrameNavigation = NO;
  _mainFrameLoading = NO;
  [self discardFreezeFrame];
  self.loading = NO;
  self.estimatedProgress = 1.0;
  if ([self.delegate respondsToSelector:@selector(browserTab:renderProcessDidTerminateWithStatus:errorCode:)]) {
    [self.delegate browserTab:self
        renderProcessDidTerminateWithStatus:(SXRenderProcessTerminationStatus)status
                                  errorCode:errorCode];
  }
}

- (void)handleRenderProcessResponsivenessChanged:(BOOL)responsive {
  if (_isClosed) return;
  if ([self.delegate respondsToSelector:@selector(browserTab:renderProcessDidChangeResponsiveness:)]) {
    [self.delegate browserTab:self renderProcessDidChangeResponsiveness:responsive];
  }
}

- (void)handleTelemetryScrollY:(CGFloat)scrollY
                 contentHeight:(CGFloat)contentHeight
                     pageScale:(CGFloat)pageScale
                    isPinching:(BOOL)isPinching
                viewportHeight:(CGFloat)viewportHeight
              canInnerScrollUp:(BOOL)canInnerScrollUp
            canInnerScrollDown:(BOOL)canInnerScrollDown
                 canScrollLeft:(BOOL)canScrollLeft
                canScrollRight:(BOOL)canScrollRight
         pageConsumesPinchZoom:(BOOL)pageConsumesPinchZoom
                         pageX:(CGFloat)pageX
                  pinchOnImage:(BOOL)pinchOnImage {
  _hasRendererScaleTelemetry = YES;
  CGFloat normalizedY = scrollY < 0.01 ? 0.0 : scrollY;
  CGFloat normalizedScale = (pageScale <= 1.001) ? 1.0 : pageScale;
  if (_freezeOverlay && _freezeCommittedGeneration != _freezeGeneration &&
      _freezeIncomingGeneration != _freezeGeneration && fabs(normalizedY - self.scrollY) > 1.0) {
    // The user is still scrolling the old page while the next one loads: show it live again.
    _freezeImage = nil;
    [self removeFreezeFrame];
  }
  BOOL topBoundaryChanged = (self.scrollY <= 0.5) != (normalizedY <= 0.5);
  BOOL innerChanged = (self.canInnerScrollUp != canInnerScrollUp) ||
                      (self.canInnerScrollDown != canInnerScrollDown) ||
                      (self.canScrollLeft != canScrollLeft) ||
                      (self.canScrollRight != canScrollRight) ||
                      fabs(viewportHeight - self.viewportHeight) > 0.5;
  BOOL scrollChanged = topBoundaryChanged ||
                       innerChanged ||
                       fabs(normalizedY - self.scrollY) > 0.25 ||
                       fabs(contentHeight - self.contentHeight) > 0.5;
  BOOL scaleBoundaryChanged = (_pageScale > 1.001) != (normalizedScale > 1.001);
  BOOL scaleChanged = scaleBoundaryChanged ||
                      fabs(normalizedScale - _pageScale) > 0.0005 ||
                      isPinching;

  CGFloat zoom = self.pageZoomFactor;
  _visualPageX = pageX * zoom;
  CGPoint origin = CGPointMake(_visualPageX, normalizedY * zoom);
  if (_pinchImage && normalizedScale < self.pageScale) [self removePinchImage];
  [self updatePinchImageAt:origin scale:normalizedScale onImage:pinchOnImage];
  if (_softEdgeToolbar) {
    CGSize size = self.hostView.bounds.size;
    self.colorSampler.magnifiedViewport = normalizedScale > 1;
    self.colorSampler.viewport = CGRectMake(origin.x, origin.y, size.width / normalizedScale,
                                             size.height / normalizedScale);
  } else {
    self.colorSampler.viewport = CGRectZero;
  }
  self.scrollY = normalizedY;
  self.contentHeight = contentHeight;
  if (viewportHeight > 1.0) {
    self.viewportHeight = viewportHeight;
  }
  self.canInnerScrollUp = canInnerScrollUp;
  self.canInnerScrollDown = canInnerScrollDown;
  self.canScrollLeft = canScrollLeft;
  self.canScrollRight = canScrollRight;
  self.pageConsumesPinchZoom = pageConsumesPinchZoom;
  _pageScale = normalizedScale;


  [self.colorSampler notifyPinchActive:(isPinching || _pinchInteractionActive)];
  // Soft Edge follows the visual viewport once pinch input has settled.
  // notifyPinchActive still prevents readbacks during magnification.
  [self.colorSampler notifyPageZoomed:(!_softEdgeToolbar && normalizedScale > 1.01)];
  if (scrollChanged || (_softEdgeToolbar && scaleBoundaryChanged)) {
    [self.colorSampler notifyScrollOffsetChanged];
  }

  if (scrollChanged &&
      [self.delegate respondsToSelector:@selector(browserTab:didUpdateScrollY:contentHeight:)]) {
    [self.delegate browserTab:self
             didUpdateScrollY:normalizedY
                contentHeight:contentHeight];
  }
  if (scrollChanged && !_mainFrameLoading && self.currentNavigationEntryID > 0 &&
      fabs(normalizedY - self.lastSnapshotScrollY) > 1.0) {
    // Any scroll stop refreshes the exact copy (thumbnails, back/forward and tab-switch cover must match the screen).
    [self scheduleSettledScrollSnapshotCapture];
  }
  if (scaleChanged &&
      [self.delegate respondsToSelector:@selector(browserTab:didUpdatePageScale:isPinching:)]) {
    [self.delegate browserTab:self
           didUpdatePageScale:normalizedScale
                   isPinching:isPinching];
  }
  // Apply after the dock/undock callback so the page canvas cannot replace
  // the projected sample on the first frame of a pinch.
  if (scaleChanged || _pinchInteractionActive || (normalizedScale > 1 && scrollChanged)) {
    [self updatePinchContrastAt:origin scale:normalizedScale];
  }
}

- (void)scheduleSettledScrollSnapshotCapture {
  if (_isClosed || _mainFrameLoading || _scrollInteractionActive || _pinchInteractionActive ||
      !_tabActiveState || self.pageScale > 1.01) {
    return;
  }
  BOOL returningToTop = (self.scrollY <= 1.0 && self.lastSnapshotScrollY > 1.0);
  if (_standbyImage &&
      self.lastSnapshotEntryID == self.currentNavigationEntryID &&
      (_standbyEntryID <= 0 || _standbyEntryID == self.currentNavigationEntryID) &&
      !returningToTop &&
      fabs(self.scrollY - self.lastSnapshotScrollY) < 1.0 &&
      fabs(self.scrollY - _standbyScrollY) < 1.0) {
    return;
  }
  dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 900 * NSEC_PER_MSEC);
  if (_scrollSnapshotTimer) {
    dispatch_source_set_timer(_scrollSnapshotTimer, deadline, DISPATCH_TIME_FOREVER, 30 * NSEC_PER_MSEC);
    return;
  }
  dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  // The copy's PNG encode holds the main thread ~45 ms (see deliverPreviewPiggybacks:), so wait until the reader has
  // clearly stopped: a fling that starts while it runs loses its first frames. Clicks refresh the copy themselves
  // (refreshSnapshotForPointerDown), and a new scroll or swipe cancels this timer anyway.
  dispatch_source_set_timer(timer, deadline,
                            DISPATCH_TIME_FOREVER, 30 * NSEC_PER_MSEC);
  __weak SXBrowserTab *weakSelf = self;
  dispatch_source_set_event_handler(timer, ^{
    SXBrowserTab *strongSelf = weakSelf;
    if (!strongSelf) return;
    if (strongSelf->_scrollSnapshotTimer) {
      dispatch_source_cancel(strongSelf->_scrollSnapshotTimer);
      strongSelf->_scrollSnapshotTimer = nil;
    }
    if (!strongSelf->_isClosed && !strongSelf->_mainFrameLoading) {
      [strongSelf capturePeriodicPreviewIfEligibleForce:YES];
    }
    if (!strongSelf->_previewCaptureInFlight) [strongSelf takeOwnCaptureForPreviewPiggybacks];
  });
  _scrollSnapshotTimer = timer;
  dispatch_resume(timer);
}

- (void)handleNavigationEntriesCurrentID:(NSInteger)currentID
                              previousID:(NSInteger)previousID
                                  nextID:(NSInteger)nextID
                           validEntryIDs:(NSArray<NSNumber *> *)validIDs {
  if (_isClosed) return;
  BOOL changed = (self.currentNavigationEntryID != currentID) ||
                 (self.previousNavigationEntryID != previousID) ||
                 (self.nextNavigationEntryID != nextID);
  self.currentNavigationEntryID = currentID;
  self.previousNavigationEntryID = previousID;
  self.nextNavigationEntryID = nextID;
  self.validNavigationEntryIDs = validIDs ?: @[];
  if (changed && [self.delegate respondsToSelector:@selector(browserTab:didUpdateNavigationEntryIDs:previousID:nextID:validEntryIDs:)]) {
    [self.delegate browserTab:self
  didUpdateNavigationEntryIDs:currentID
                   previousID:previousID
                       nextID:nextID
                validEntryIDs:self.validNavigationEntryIDs];
  }
  if (_standbyEntryID > 0 && currentID > 0 && _standbyEntryID != currentID &&
      _freezeCommittedGeneration == _freezeGeneration && !_freezeOverlay && !_pendingMainFrameNavigation) {
    SXFreezeLog(@"standby-clear entry %ld->%ld", (long)_standbyEntryID, (long)currentID);
    _standbyImage = nil;
    _standbyEntryID = 0;
  }
}

- (void)handleNavigationVisuallyReadyFromBFCache:(BOOL)fromBFCache {
  if (_isClosed) return;
  [self flushPendingOriginThemeResetIfNeeded];
  // CEF's OnLoadStart can trail the commit by ~100 ms, so the new document's first paint may be reported before
  // it. A ready signal after the main-frame response therefore ends the navigation's freeze; one before the
  // response can only come from the old document (e.g. it was still loading) and is ignored.
  BOOL pending = (_freezeCommittedGeneration != _freezeGeneration);
  SXFreezeLog(@"ready gen=%lu pending=%d incoming=%d overlay=%d bfcache=%d", (unsigned long)_freezeGeneration, pending,
              _freezeIncomingGeneration == _freezeGeneration, _freezeOverlay != nil, fromBFCache);
  if (pending && _freezeIncomingGeneration != _freezeGeneration && !(fromBFCache && _suppressFreezeForActiveNavigation)) return;
  if (pending) {
    _freezeCommittedGeneration = _freezeGeneration;
    _freezeImage = nil;
  }
  BOOL needsBFCacheBarrier = fromBFCache && (_freezeOverlay || _suppressFreezeForActiveNavigation) &&
                             _client && [self freezeFrameEligibleForCapture];
  if (needsBFCacheBarrier) {
    NSUInteger readyGen = _freezeGeneration;
    // Deduplicate concurrent sx.nav_ready signals (visibilitychange + __sxNotifyTabShown) for the same
    // generation so we never queue back-to-back full-Retina captures or race multiple barriers.
    if (_bfcacheBarrierGeneration == readyGen) {
      SXFreezeLog(@"bfcache-barrier-dedup gen=%lu", (unsigned long)readyGen);
      return;
    }
    _bfcacheBarrierGeneration = readyGen;
    // Cancel the pre-ready tab-show safety timer now that Blink reported ready; the barrier below
    // owns the remaining ceiling so the timer can never rip off _freezeOverlay mid-rasterization.
    [_freezeTimer invalidate];
    _freezeTimer = nil;

    // On a BFCache restore (or tab re-show), Blink's rAF fires BEFORE Viz finishes re-rasterizing
    // the evicted tiles and submitting the new IOSurface/CAContext to WindowServer (~70-400ms on heavy DOMs).
    // Queueing a priority CopyFromSurface on the restored RenderWidgetHostView acts as an exact
    // Viz compositor frame-presentation barrier. Crucially, defer `didBecomeVisuallyReadyForNavigation:`
    // until this barrier completes so `SwipeNavigationController` never drops its cover onto an un-rasterized surface.
    CGFloat scale = self.hostView.window.backingScaleFactor;
    if (scale < 1.0) scale = 2.0;
    CGFloat capturedScrollY = self.scrollY;
    NSInteger capturedEntryID = self.currentNavigationEntryID;
    CFTimeInterval capturedHiddenGen = _tabHiddenAt;
    BOOL lightBarrier = _freezeIsTabShow && (_standbyImage != nil);
    CFTimeInterval barrierStart = CACurrentMediaTime();
    __weak SXBrowserTab *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
      SXBrowserTab *strongSelf = weakSelf;
      if (strongSelf && strongSelf->_freezeGeneration == readyGen &&
          (strongSelf->_freezeOverlay || strongSelf->_suppressFreezeForActiveNavigation)) {
        SXFreezeLog(@"bfcache-barrier-timeout gen=%lu", (unsigned long)readyGen);
        strongSelf->_suppressFreezeForActiveNavigation = NO;
        [strongSelf removeFreezeFrame];
        if ([strongSelf.delegate respondsToSelector:@selector(browserTab:didBecomeVisuallyReadyForNavigation:)]) {
          [strongSelf.delegate browserTab:strongSelf didBecomeVisuallyReadyForNavigation:YES];
        }
        [strongSelf.colorSampler notifyMainFrameLoadEnded];
      }
    });
    [self runBFCacheBarrierAttempt:0
                          readyGen:readyGen
                             scale:scale
                   capturedScrollY:capturedScrollY
                   capturedEntryID:capturedEntryID
                 capturedHiddenGen:capturedHiddenGen
                      lightBarrier:lightBarrier
                      barrierStart:barrierStart];
    return;
  }
  _suppressFreezeForActiveNavigation = NO;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  SXStripRenderWidgetTransitionsInView(self.hostView);
  [CATransaction commit];
  [self removeFreezeFrame];
  if ([self.delegate respondsToSelector:@selector(browserTab:didBecomeVisuallyReadyForNavigation:)]) {
    [self.delegate browserTab:self didBecomeVisuallyReadyForNavigation:fromBFCache];
  }
  if (fromBFCache) {
    [self.colorSampler notifyMainFrameLoadEnded];
  }
  // Refresh the standing copy for the new page promptly (back/forward-cache restores don't fire load-end captures,
  // and script-triggered history.back() needs a fresh standby copy quickly).
  __weak SXBrowserTab *weakSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.15 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    [weakSelf capturePeriodicPreviewIfEligibleForce:YES];
  });
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.75 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    [weakSelf capturePeriodicPreviewIfEligibleForce:YES];
  });
}

- (void)runBFCacheBarrierAttempt:(int)attempt
                        readyGen:(NSUInteger)readyGen
                           scale:(CGFloat)scale
                 capturedScrollY:(CGFloat)capturedScrollY
                 capturedEntryID:(NSInteger)capturedEntryID
               capturedHiddenGen:(CFTimeInterval)capturedHiddenGen
                    lightBarrier:(BOOL)lightBarrier
                    barrierStart:(CFTimeInterval)barrierStart {
  if (_isClosed || !_client || _freezeGeneration != readyGen ||
      (!_freezeOverlay && !_suppressFreezeForActiveNavigation)) {
    return;
  }
  __weak SXBrowserTab *weakSelf = self;
  auto handleBytes = [weakSelf, readyGen, scale, capturedScrollY, capturedEntryID, capturedHiddenGen, lightBarrier, barrierStart, attempt](const std::string& pngBytes) {
    NSData *data = pngBytes.empty() ? nil : [NSData dataWithBytes:pngBytes.data() length:pngBytes.size()];
    NSUInteger byteCount = data.length;
    dispatch_async(dispatch_get_main_queue(), ^{
      SXBrowserTab *strongSelf = weakSelf;
      if (!strongSelf || strongSelf->_isClosed) return;
      if (strongSelf->_freezeGeneration != readyGen ||
          (!strongSelf->_freezeOverlay && !strongSelf->_suppressFreezeForActiveNavigation)) {
        return;
      }
      if (!data && attempt < 2 && strongSelf->_tabActiveState &&
          (CACurrentMediaTime() - barrierStart) < 1.5) {
        SXFreezeLog(@"bfcache-barrier-retry gen=%lu attempt=%d", (unsigned long)readyGen, attempt + 1);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(80 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
          [weakSelf runBFCacheBarrierAttempt:(attempt + 1)
                                    readyGen:readyGen
                                       scale:scale
                             capturedScrollY:capturedScrollY
                             capturedEntryID:capturedEntryID
                           capturedHiddenGen:capturedHiddenGen
                                lightBarrier:lightBarrier
                                barrierStart:barrierStart];
        });
        return;
      }
      SXFreezeLog(@"bfcache-barrier-done gen=%lu bytes=%lu light=%d", (unsigned long)readyGen, (unsigned long)byteCount, lightBarrier);
      // Wait two CA commit turns (32ms) after Viz fulfills CopyFromSurface so WindowServer
      // has reliably latched the restored CALayerHost IOSurface before dropping the cover.
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(32 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        SXBrowserTab *s2 = weakSelf;
        if (s2 && s2->_freezeGeneration == readyGen &&
            (s2->_freezeOverlay || s2->_suppressFreezeForActiveNavigation)) {
          s2->_suppressFreezeForActiveNavigation = NO;
          [s2 removeFreezeFrame];
          if ([s2.delegate respondsToSelector:@selector(browserTab:didBecomeVisuallyReadyForNavigation:)]) {
            [s2.delegate browserTab:s2 didBecomeVisuallyReadyForNavigation:YES];
          }
          [s2.colorSampler notifyMainFrameLoadEnded];
        }
      });
    });
    if (!data || lightBarrier) {
      if (!data) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.15 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
          [weakSelf capturePeriodicPreviewIfEligibleForce:YES];
        });
      }
      return;
    }
    dispatch_async(SXPreviewSnapshotDecodeQueue(), ^{
      CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
      if (!src) return;
      NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCacheImmediately : @YES };
      CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
      CFRelease(src);
      if (!img) return;
      id surface = SXCopyImageToIOSurface(img);
      CGImageRelease(img);
      if (!surface) return;
      dispatch_async(dispatch_get_main_queue(), ^{
        SXBrowserTab *strongSelf = weakSelf;
        if (!strongSelf || strongSelf->_isClosed || !strongSelf->_tabActiveState) return;
        if (strongSelf->_tabHiddenAt != capturedHiddenGen) return;
        if (strongSelf->_freezeGeneration == readyGen && capturedEntryID == strongSelf.currentNavigationEntryID) {
          strongSelf->_standbyImage = surface;
          strongSelf->_standbyScale = scale;
          strongSelf->_standbyCapturedAt = CACurrentMediaTime();
          strongSelf->_standbyScrollY = capturedScrollY;
          strongSelf->_standbyEntryID = capturedEntryID;
          strongSelf->_standbyDirtyFromScroll = NO;
        }
      });
    });
  };
  if (lightBarrier) {
    _client->CaptureVizBarrierFast(handleBytes, /*priority=*/true);
  } else {
    _client->CaptureFreezeFrameFast(handleBytes, /*priority=*/true);
  }
}

- (void)handleScriptTraverseNavigation {
  if (_isClosed || _freezeOverlay) return;
  [self sx_dismissActiveLookUp];
  if (_suppressFreezeForActiveNavigation) {
    // A trackpad swipe commit already holds the destination snapshot in AppKit; just mark this generation
    // incoming so the renderer's `sx.nav_ready` (BFCache or same-document SPA `navigatesuccess`) is accepted.
    _freezeIncomingGeneration = _freezeGeneration;
    return;
  }
  // Script-triggered history.back() / history.forward() / history.go() starts in the renderer
  // before Chromium empties the old view's remote CALayerHost or swaps RenderWidgetHostViewCocoa.
  // When the standing copy already matches the screen, pin it directly WITHOUT queuing a
  // redundant CaptureFreezeFramePNG of the departing page (which would stall the Viz barrier).
  SXFreezeLog(@"traverse gen=%lu standby=%d", (unsigned long)_freezeGeneration, _standbyImage != nil);
  if ([self standbyImageMatchesScreen]) {
    _freezeGeneration += 1;
    _freezeRequestedAt = CACurrentMediaTime();
    _freezeIncomingGeneration = _freezeGeneration;
    _freezeImage = _standbyImage;
    _freezeImageScale = _standbyScale;
    _freezeCapturedAt = CACurrentMediaTime();
    [self presentFreezeFrameIfReady];
    return;
  }
  // Do NOT launch an async CaptureFreezeFrameFast here: the renderer traversal is already in flight,
  // so a ~100 ms capture would snapshot a mid-transition frame (e.g. a fading SPA lightbox) and slam it
  // onto the screen after a same-document route already finished. Advance the generation and arm the
  // cover color so a real cross-document view swap still gets covered without white flash.
  _freezeGeneration += 1;
  _freezeRequestedAt = CACurrentMediaTime();
  _freezeIncomingGeneration = _freezeGeneration;
  _freezeImage = nil;
  _freezeCoverColor = self.pageBackgroundColor ?: self.lastSampledTopEdgeColor;
}

#pragma mark Navigation freeze frame
// At every cross-document commit Chromium swaps in a new RenderWidgetHostView, and in CEF's windowed mode on macOS
// that view shows nothing (the bare host background, often white) until the new document's first frame arrives;
// Chromium's own Paint Holding can't carry the old picture across views here. Safari keeps the old page on screen
// until the new one has painted. Same here: copy the page as it is on screen when a navigation starts, pin that
// copy over the web view at commit, and drop it the moment the new document's first contentful paint is on screen
// (sx.nav_ready). The swap is a single frame with no fade, as in Safari. The old frame can't be held at the
// compositor level instead: the hidden view's remote CALayer context is cleared at commit (checked live).

static const CFTimeInterval kSXFreezeFrameMaxHold = 3.0;        // never hold a stale page longer than this
static const CFTimeInterval kSXFreezeFrameMaxImageAge = 4.0;    // capture older than this is not used at commit

- (BOOL)freezeFrameEligibleForCapture {
  if (_isClosed || !_client || !_browser) return NO;
  NSView *host = self.hostView;
  if (!host.window || host.isHiddenOrHasHiddenAncestor || host.alphaValue < 0.99) return NO;
  if (host.bounds.size.width < 16 || host.bounds.size.height < 16) return NO;
  // The committed document (currentURL already points at the destination during a browser-initiated load).
  CefRefPtr<CefFrame> main = _browser->GetMainFrame();
  std::string url = main ? main->GetURL().ToString() : std::string();
  return url.rfind("https:", 0) == 0 || url.rfind("http:", 0) == 0 || url.rfind("file:", 0) == 0;
}

- (void)handleMainFrameNavigationWillStart {
  if (_isClosed) return;
  CFTimeInterval now = CACurrentMediaTime();
  // Browser-side entry points (loadURL/goBack/reload) and OnBeforeBrowse both report the same navigation.
  if (_freezeCommittedGeneration != _freezeGeneration && (now - _freezeRequestedAt) < 0.25) return;
  BOOL keepSwipeSuppression = (_suppressFreezeForActiveNavigation && _freezeCommittedGeneration != _freezeGeneration);
  [self handleMainFrameNavigationWillStartSuppressingFreeze:keepSwipeSuppression];
}

- (void)handleMainFrameNavigationWillStartSuppressingFreeze:(BOOL)suppressFreeze {
  if (_isClosed) return;
  _pendingMainFrameNavigation = YES;
  if (!_tabActiveState) {
    // Background warm tabs do not need navigation freeze-frame captures or overlays.
    _freezeGeneration += 1;
    _freezeImage = nil;
    return;
  }
  CFTimeInterval now = CACurrentMediaTime();
  if (!suppressFreeze && _freezeCommittedGeneration != _freezeGeneration && (now - _freezeRequestedAt) < 0.25) return;
  _freezeGeneration += 1;
  _freezeRequestedAt = now;
  _suppressFreezeForActiveNavigation = suppressFreeze;
  if (suppressFreeze && _freezeOverlay) {
    [self removeFreezeFrame];
  }
  SXFreezeLog(@"start gen=%lu overlay=%d eligible=%d suppress=%d", (unsigned long)_freezeGeneration,
              _freezeOverlay != nil, [self freezeFrameEligibleForCapture], suppressFreeze ? 1 : 0);
  _freezeImage = nil;
  _freezeCoverColor = self.pageBackgroundColor ?: self.lastSampledTopEdgeColor;
  if (_freezeOverlay) {
    // Navigating again while the previous navigation is still frozen: keep showing the last real page.
    [self armFreezeFrameTimeout];
    return;
  }
  if ([self standbyImageMatchesScreen]) {
    // Until the fresh copy arrives, the standing one covers a very fast commit.
    // Refresh _freezeCapturedAt so presentFreezeFrameIfReady never rejects a valid standby copy on age mismatch.
    _freezeImage = _standbyImage;
    _freezeImageScale = _standbyScale;
    _freezeCapturedAt = CACurrentMediaTime();
  }
  {
    // A navigation that never gets going (Chromium skipping a history entry, a cancelled load) must not leave
    // the state pending: that would block standby refreshes and ignore the next ready signal.
    NSUInteger startGen = _freezeGeneration;
    __weak SXBrowserTab *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
      SXBrowserTab *strongSelf = weakSelf;
      if (!strongSelf || strongSelf->_freezeGeneration != startGen) return;
      if (strongSelf->_freezeCommittedGeneration == startGen || strongSelf->_freezeIncomingGeneration == startGen) return;
      if (strongSelf->_mainFrameLoading || (strongSelf->_browser && strongSelf->_browser->IsLoading())) return;
      SXFreezeLog(@"abandon gen=%lu", (unsigned long)startGen);
      BOOL wasSuppressed = strongSelf->_suppressFreezeForActiveNavigation;
      strongSelf->_pendingMainFrameNavigation = NO;
      strongSelf->_suppressFreezeForActiveNavigation = NO;
      strongSelf->_freezeCommittedGeneration = startGen;
      strongSelf->_freezeImage = nil;
      [strongSelf removeFreezeFrame];
      if (strongSelf.loading) {
        strongSelf.loading = NO;
        strongSelf.estimatedProgress = 1.0;
        if ([strongSelf.delegate respondsToSelector:@selector(browserTab:didChangeLoadingState:canGoBack:canGoForward:)]) {
          [strongSelf.delegate browserTab:strongSelf
              didChangeLoadingState:NO
                          canGoBack:strongSelf.canGoBack
                       canGoForward:strongSelf.canGoForward];
        }
      }
      if (wasSuppressed && [strongSelf.delegate respondsToSelector:@selector(browserTab:didBecomeVisuallyReadyForNavigation:)]) {
        [strongSelf.delegate browserTab:strongSelf didBecomeVisuallyReadyForNavigation:NO];
      }
    });
  }
  // Trackpad swipe commits hold their destination snapshot in AppKit (`_suppressFreezeForActiveNavigation == YES`)
  // and never install `_freezeOverlay`. Queuing a `Page.captureScreenshot` on the departing view right before
  // `GoBack()`/`GoForward()` tears down that view stalls `SXBrowserClient`'s single-slot capture queue and blocks
  // the BFCache/SPA Viz presentation barrier (`bfcache-barrier-done`).
  if (_suppressFreezeForActiveNavigation) return;
  if (![self freezeFrameEligibleForCapture]) return;
  NSUInteger gen = _freezeGeneration;
  CGFloat scale = self.hostView.window.backingScaleFactor;
  if (scale < 1.0) scale = 2.0;
  NSInteger departingEntryID = self.currentNavigationEntryID;
  CGFloat departingScrollY = self.scrollY;
  NSSize departingLogicalSize = [self.hostView webContentRectForBounds:self.hostView.bounds].size;
  NSColor *departingBg = self.pageBackgroundColor ?: self.lastSampledTopEdgeColor;
  BOOL saveDepartingEntrySnapshot = (departingEntryID > 0 && self.pageScale <= 1.02 &&
                                     departingLogicalSize.width >= 32.0 && departingLogicalSize.height >= 32.0 &&
                                     (self.lastSnapshotEntryID != departingEntryID ||
                                      fabs(self.lastSnapshotScrollY - departingScrollY) > 2.0));
  __weak SXBrowserTab *weakSelf = self;
  _client->CaptureFreezeFrameFast([weakSelf, gen, scale, departingEntryID, departingScrollY, departingLogicalSize, departingBg, saveDepartingEntrySnapshot](const std::string& pngBytes) {
    if (pngBytes.empty()) return;
    NSData *data = [NSData dataWithBytes:pngBytes.data() length:pngBytes.size()];
    if (SXFreezeDebugFile()) {
      [data writeToFile:[NSString stringWithFormat:@"/tmp/safarium-freeze-%lu.png", (unsigned long)gen] atomically:NO];
    }
    dispatch_async(SXPreviewSnapshotDecodeQueue(), ^{
      CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
      if (!src) return;
      NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCacheImmediately : @YES };
      CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
      CFRelease(src);
      if (!img) return;
      id image = SXCopyImageToIOSurface(img);
      CGImageRelease(img);
      if (!image) return;
      // `data` is already JPEG from `CaptureFreezeFrameFast`; reuse directly without blocking freeze-frame handoff on a second full-Retina encode.
      NSData *departingJpeg = saveDepartingEntrySnapshot ? data : nil;
      // Test hook: SAFARIUM_FREEZE_CAPTURE_DELAY_MS simulates a capture slower than the commit.
      static int64_t testDelayMs = -1;
      if (testDelayMs < 0) { const char *d = getenv("SAFARIUM_FREEZE_CAPTURE_DELAY_MS"); testDelayMs = d ? atoll(d) : 0; }
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, testDelayMs * (int64_t)NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        SXBrowserTab *strongSelf = weakSelf;
        if (!strongSelf || strongSelf->_isClosed) return;
        if (departingJpeg && departingEntryID > 0 &&
            [strongSelf.delegate respondsToSelector:@selector(browserTab:didUpdateNavigationSnapshotData:entryID:logicalSize:backingScale:backgroundColor:)]) {
          strongSelf.lastSnapshotEntryID = departingEntryID;
          strongSelf.lastSnapshotScrollY = departingScrollY;
          [strongSelf.delegate browserTab:strongSelf
          didUpdateNavigationSnapshotData:departingJpeg
                                  entryID:departingEntryID
                              logicalSize:departingLogicalSize
                             backingScale:scale
                          backgroundColor:departingBg];
        }
        // Too late: the commit already happened (installing now would show blank -> old -> new).
        if (gen != strongSelf->_freezeGeneration || strongSelf->_freezeCommittedGeneration == gen) return;
        strongSelf->_freezeImage = image;
        strongSelf->_freezeImageScale = scale;
        SXFreezeLog(@"captured gen=%lu", (unsigned long)gen);
        strongSelf->_freezeCapturedAt = CACurrentMediaTime();
        // Pin it now: it is identical to the live page, and some commits give no earlier warning than a blank
        // frame (service-worker responses never reach OnResourceResponse, and Chromium empties the old view a
        // task before it toggles visibility). Scrolling the old page before the new one arrives unpins it.
        [strongSelf presentFreezeFrameIfReady];
        if (strongSelf->_pendingFreezeStartAction) {
          void (^pendingAction)(void) = strongSelf->_pendingFreezeStartAction;
          strongSelf->_pendingFreezeStartAction = nil;
          pendingAction();
        }
      });
    });
  });
}

- (void)installFreezeFrameForCommitIfReady {
  // OnLoadStart (commit). Usually the frame is already up (response / view swap); otherwise this is the last chance.
  SXFreezeLog(@"loadstart gen=%lu committed=%lu", (unsigned long)_freezeGeneration, (unsigned long)_freezeCommittedGeneration);
  if (_freezeCommittedGeneration == _freezeGeneration) return;  // already finished (ready arrived first)
  [self presentFreezeFrameIfReady];
  [self presentColorCoverIfUncovered];
  _freezeCommittedGeneration = _freezeGeneration;
  _freezeImage = nil;
  if (_standbyImage) SXFreezeLog(@"standby-clear commit");
  _standbyImage = nil;  // belongs to the previous document
  if (_freezeOverlay) [self armFreezeFrameTimeout];
}

- (void)handleMainFrameResponseReceived {
  SXFreezeLog(@"response gen=%lu image=%d", (unsigned long)_freezeGeneration, _freezeImage != nil);
  if (_isClosed || _freezeCommittedGeneration == _freezeGeneration) return;
  _freezeIncomingGeneration = _freezeGeneration;
  [self presentFreezeFrameIfReady];
}

- (void)presentFreezeFrameIfReady {
  [self presentFreezeFrameIfReadyAllowSizeMismatch:NO flushTransaction:YES];
}

- (void)presentFreezeFrameIfReadyAllowSizeMismatch:(BOOL)allowSizeMismatch {
  [self presentFreezeFrameIfReadyAllowSizeMismatch:allowSizeMismatch flushTransaction:YES];
}

- (void)presentFreezeFrameIfReadyAllowSizeMismatch:(BOOL)allowSizeMismatch
                                  flushTransaction:(BOOL)flushTransaction {
  if (_freezeOverlay || _suppressFreezeForActiveNavigation || !_tabActiveState) return;
  id image = _freezeImage;
  if (!image || (CACurrentMediaTime() - _freezeCapturedAt) > kSXFreezeFrameMaxImageAge) return;
  NSView *host = self.hostView;
  if (!host.window || host.isHiddenOrHasHiddenAncestor) return;
  NSRect webRect = [self.hostView webContentRectForBounds:host.bounds];

  CGFloat scale = _freezeImageScale;
  BOOL sizeMatches = (fabs((CGFloat)SXFreezeImageWidth(image) - webRect.size.width * scale) <= 2.0 &&
                      fabs((CGFloat)SXFreezeImageHeight(image) - webRect.size.height * scale) <= 2.0);
  if (!sizeMatches && !allowSizeMismatch) {
    return;
  }
  SXFreezeFrameView *overlay = [[SXFreezeFrameView alloc] initWithFrame:webRect];
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  overlay.layer.contentsScale = scale;
  if (!sizeMatches) {
    NSColor *bg = self.pageBackgroundColor ?: [self defaultPrepaintCanvasColor];
    NSColor *srgb = [bg colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: bg;
    overlay.layer.backgroundColor = srgb.CGColor;
    overlay.layer.contentsGravity = kCAGravityTopLeft;
    overlay.layer.masksToBounds = YES;
  }
  overlay.layer.contents = image;
  [host addSubview:overlay positioned:NSWindowAbove relativeTo:nil];
  [CATransaction commit];
  if (flushTransaction) {
    [CATransaction flush];
  }
  _freezeOverlay = overlay;
  _freezeImage = nil;
  SXFreezeLog(@"present gen=%lu", (unsigned long)_freezeGeneration);
  [self armFreezeFrameTimeout];
}

- (void)handleRenderWidgetVisibilityChanged {
  // Only meaningful while a navigation is between start and commit. A view swap means the new document (or a
  // back/forward-cache page, which has no network response) is on its way.
  SXFreezeLog(@"swap gen=%lu image=%d standby=%d", (unsigned long)_freezeGeneration, _freezeImage != nil,
              _standbyImage != nil);
  if (_isClosed || _freezeOverlay) return;
  [self sx_dismissActiveLookUp];
  if (_freezeCommittedGeneration == _freezeGeneration) {
    // A swap with no navigation announced: a back/forward-cache restore started by the page (history.back()),
    // which reaches us only after the swap. Cover it with the standing copy if that still matches the screen.
    // Not when the web view just changed windows (video fullscreen moves it into its own window and back):
    // Chromium toggles the same view's visibility there, and a cover (the page background, white on YouTube)
    // sat over the fullscreen zoom for ~0.6 s.
    SXBrowserHostView *hostView = (SXBrowserHostView *)self.hostView;
    if ([hostView isKindOfClass:[SXBrowserHostView class]] && CACurrentMediaTime() - hostView.lastWindowMoveAt < 1.0) {
      SXFreezeLog(@"swap skip window-move");
      return;
    }
    if (![self standbyImageMatchesScreen]) return;
    _freezeGeneration += 1;
    _freezeRequestedAt = CACurrentMediaTime();
  }
  _freezeIncomingGeneration = _freezeGeneration;
  if (!_freezeImage && [self standbyImageMatchesScreen]) {
    _freezeImage = _standbyImage;
    _freezeImageScale = _standbyScale;
    _freezeCapturedAt = CACurrentMediaTime();
  }
  [self presentFreezeFrameIfReady];
  [self presentColorCoverIfUncovered];
}

// A fast commit (service worker, cached response) can swap the views before the ~400 ms capture of the departing
// page lands. Chromium's new view paints white until the document's first paint, so cover it with the departing
// page's background until `ready`: old page -> its background -> new page, never white.
- (void)presentColorCoverIfUncovered {
  if (_isClosed || _freezeOverlay || _suppressFreezeForActiveNavigation || !_tabActiveState) return;
  if (_freezeCommittedGeneration == _freezeGeneration) return;
  NSView *host = self.hostView;
  if (!host.window || host.isHiddenOrHasHiddenAncestor) return;
  [self installColorCover:_freezeCoverColor flushTransaction:YES];
  SXFreezeLog(@"present-color gen=%lu", (unsigned long)_freezeGeneration);
  [self armFreezeFrameTimeout];
}

- (void)installColorCover:(NSColor *)color flushTransaction:(BOOL)flush {
  NSView *host = self.hostView;
  NSColor *bg = color ?: [self defaultPrepaintCanvasColor];
  NSColor *srgb = [bg colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: bg;
  if (srgb.alphaComponent < 0.99) srgb = [srgb colorWithAlphaComponent:1.0];
  NSRect webRect = [self.hostView webContentRectForBounds:host.bounds];
  SXFreezeFrameView *overlay = [[SXFreezeFrameView alloc] initWithFrame:webRect];
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  overlay.layer.backgroundColor = srgb.CGColor;
  [host addSubview:overlay positioned:NSWindowAbove relativeTo:nil];
  [CATransaction commit];
  if (flush) [CATransaction flush];
  _freezeOverlay = overlay;
  _freezeImage = nil;
}

// Chromium drops a background tab's rendered surface, so a tab coming back paints nothing for ~150 ms. Cover it
// with the copy taken when it was last on screen until the page reports a fresh frame (sx.nav_ready after
// `visibilitychange`), like Safari's instant tab switch.
- (void)presentStandbyForTabShow {
  if (_isClosed || _freezeOverlay) {
    SXFreezeLog(@"tabshow skip closed=%d overlay=%d standby=%d", _isClosed, _freezeOverlay != nil, _standbyImage != nil);
    return;
  }
  id coverImage = _standbyImage;
  CGFloat coverScale = _standbyScale;
  if (coverImage) {
    if (_standbyEntryID > 0 && self.currentNavigationEntryID > 0 &&
        _standbyEntryID != self.currentNavigationEntryID) {
      SXFreezeLog(@"tabshow skip entryMismatch standby=%ld cur=%ld", (long)_standbyEntryID, (long)self.currentNavigationEntryID);
      _standbyImage = nil;
      _standbyEntryID = 0;
      coverImage = nil;
    } else if (self.pageScale > 1.01 || fabs(_standbyScrollY - self.scrollY) > 4.0) {
      SXFreezeLog(@"tabshow skip scrollOrScale scale=%.2f sY=%.1f curY=%.1f", self.pageScale, _standbyScrollY, self.scrollY);
      _standbyImage = nil;
      _standbyEntryID = 0;
      coverImage = nil;
    }
  }
  // Fall back to cachedSnapshot when _standbyImage is absent (e.g. fast tab switch before
  // captureStandbyBeforeHide finished, or background tab returning with a saved preview).
  if (!coverImage && self.cachedSnapshot && self.pageScale <= 1.01 &&
      fabs(self.lastSnapshotScrollY - self.scrollY) <= 4.0 &&
      (self.lastSnapshotEntryID <= 0 || self.currentNavigationEntryID <= 0 ||
       self.lastSnapshotEntryID == self.currentNavigationEntryID)) {
    CGImageRef cg = [self.cachedSnapshot CGImageForProposedRect:NULL context:nil hints:nil];
    if (cg) {
      id surface = SXCopyImageToIOSurface(cg);
      if (surface) {
        coverImage = surface;
        NSSize imgPt = self.cachedSnapshot.size;
        coverScale = (imgPt.width > 1.0) ? ((CGFloat)CGImageGetWidth(cg) / imgPt.width) : 2.0;
        if (coverScale < 1.0) coverScale = 1.0;
      }
    }
  }
  // No copy yet (a link opened in a new background tab and switched to at once): Chromium has nothing painted for
  // it, so cover with the page's background until it reports a fresh frame instead of showing white.
  BOOL colorCover = NO;
  if (!coverImage && _pendingMainFrameNavigation && _freezeCommittedGeneration != _freezeGeneration) {
    // Still loading its first document (opened in the background, switched to at once): cover it as a navigation,
    // so the new document's first paint removes it.
    _freezeCoverColor = _freezeCoverColor ?: (self.pageBackgroundColor ?: self.lastSampledTopEdgeColor);
    if (self.hostView.window && !self.hostView.isHiddenOrHasHiddenAncestor) {
      [self installColorCover:_freezeCoverColor flushTransaction:NO];
      SXFreezeLog(@"tabshow present-color pending gen=%lu", (unsigned long)_freezeGeneration);
      [self armFreezeFrameTimeout];
    }
    return;
  }
  if (!coverImage) {
    if (![self freezeFrameEligibleForCapture]) {
      SXFreezeLog(@"tabshow skip noCover cached=%d", self.cachedSnapshot != nil);
      return;
    }
    colorCover = YES;
  }
  _freezeGeneration += 1;
  NSUInteger showGen = _freezeGeneration;
  _freezeCommittedGeneration = showGen;
  _freezeIncomingGeneration = showGen;
  _freezeIsTabShow = YES;
  _bfcacheBarrierGeneration = 0;
  _freezeImage = coverImage;
  _freezeImageScale = coverScale;
  _freezeCapturedAt = CACurrentMediaTime();
  // Defer CA flush to AppKit's end-of-turn commit so selectTab flips z-order, overlay, and toolbar atomically.
  if (colorCover) {
    if (self.hostView.window && !self.hostView.isHiddenOrHasHiddenAncestor) {
      [self installColorCover:(self.pageBackgroundColor ?: self.lastSampledTopEdgeColor) flushTransaction:NO];
    }
  } else {
    [self presentFreezeFrameIfReadyAllowSizeMismatch:YES flushTransaction:NO];
  }
  _freezeImage = nil;
  if (!_freezeOverlay) {
    _freezeIsTabShow = NO;
    SXFreezeLog(@"tabshow skip presentFailed win=%d hidden=%d", self.hostView.window != nil, self.hostView.isHiddenOrHasHiddenAncestor);
    return;
  }
  SXFreezeLog(@"tabshow present gen=%lu fallback=%d color=%d", (unsigned long)showGen, _standbyImage == nil, colorCover);
  [_freezeTimer invalidate];
  __weak SXBrowserTab *weakSelf = self;
  // Generous 3.0s safety ceiling: heavy DOM pages (e.g. Reddit under rapid tab switching) can take
  // 700-1300ms for Blink UpdateAllLifecyclePhases + Viz raster. SXFreezeFrameView is click/scroll-transparent,
  // so holding the exact standby frame until sx.nav_ready + Viz barrier finishes avoids exposing pure white.
  _freezeTimer = [NSTimer scheduledTimerWithTimeInterval:3.0 repeats:NO block:^(NSTimer *t) {
    (void)t;
    SXBrowserTab *strongSelf = weakSelf;
    if (strongSelf && strongSelf->_freezeGeneration == showGen) {
      SXFreezeLog(@"tabshow-timeout gen=%lu", (unsigned long)showGen);
      [strongSelf removeFreezeFrame];
    }
  }];
  // Request a double-rAF paint signal on the newly shown tab so visited tabs (whose document.visibilityState
  // never transitioned through 'hidden') still dismiss the standby cover cleanly via the Viz barrier as soon
  // as Blink + Viz finish painting a fresh frame.
  if (_browser) {
    CefRefPtr<CefFrame> mainFrame = _browser->GetMainFrame();
    if (mainFrame && mainFrame->IsValid()) {
      mainFrame->ExecuteJavaScript("window.__sxNotifyTabShown&&window.__sxNotifyTabShown();", "", 0);
    }
  }
}

- (nullable id)currentFrameSurface {
  if (_isClosed || !_standbyImage) return nil;
  if (_standbyEntryID > 0 && self.currentNavigationEntryID > 0 &&
      _standbyEntryID != self.currentNavigationEntryID) {
    return nil;
  }
  // Never serve a pre-resize standby surface whose viewport dimensions no longer match the current hostView.
  NSSize curSize = [self.hostView webContentRectForBounds:self.hostView.bounds].size;
  if (curSize.width > 10.0 && curSize.height > 10.0) {
    NSSize standbySize = [self currentFrameSize];
    if (fabs(standbySize.width - curSize.width) > 8.0 ||
        fabs(standbySize.height - curSize.height) > 8.0) {
      return nil;
    }
  }
  // Never serve a pre-scroll stale standby surface (even for inactive/hidden tabs in Tab Overview).
  if (_standbyDirtyFromScroll || fabs(_standbyScrollY - self.scrollY) > 1.0) return nil;
  if (!_tabActiveState || self.hostView.isHiddenOrHasHiddenAncestor) return _standbyImage;  // as it last appeared
  if (_freezeOverlay || _freezeCommittedGeneration != _freezeGeneration) return nil;      // mid-navigation
  if (self.pageScale > 1.01) return nil;
  return _standbyImage;
}

- (BOOL)standbyFrameMatchesScrollY:(CGFloat)scrollY {
  return _standbyImage != nil && fabs(_standbyScrollY - scrollY) <= 1.0;
}

static CALayer * _Nullable SXFindRemoteLayerHost(CALayer *root, int depth) {
  if (!root || depth > 12 || root.isHidden || root.opacity < 0.01f) return nil;
  if ([NSStringFromClass([root class]) isEqualToString:@"CALayerHost"]) {
    id cid = [root valueForKey:@"contextId"];
    if (cid && (![cid respondsToSelector:@selector(unsignedIntValue)] || [cid unsignedIntValue] != 0)) {
      return root;
    }
  }
  // Walk frontmost-first so an older covered remote layer never shadows the active page layer.
  for (CALayer *sub in [root.sublayers reverseObjectEnumerator]) {
    CALayer *found = SXFindRemoteLayerHost(sub, depth + 1);
    if (found) return found;
  }
  return nil;
}

static NSView * _Nullable SXFindVisibleRenderWidgetView(NSView *root) {
  // Walk frontmost-first and prefer a visible RenderWidgetHostViewCocoa that hosts a live CALayerHost.
  for (NSView *sub in [root.subviews reverseObjectEnumerator]) {
    if (sub.isHidden || sub.alphaValue < 0.01 || sub.bounds.size.width < 1.0 || sub.bounds.size.height < 1.0) {
      continue;
    }
    if ([NSStringFromClass([sub class]) containsString:@"RenderWidgetHostViewCocoa"]) {
      if (SXFindRemoteLayerHost(sub.layer, 0) != nil) return sub;
    }
    NSView *nested = SXFindVisibleRenderWidgetView(sub);
    if (nested) return nested;
  }
  return nil;
}

- (nullable CALayer *)makeLiveContentMirrorLayer {
  if (_isClosed || self.hostView.isHiddenOrHasHiddenAncestor || _freezeOverlay) return nil;
  if (!_tabActiveState && !_liveOverviewMirrorActive && !_hasEverBeenActivated) return nil;
  NSView *rwhv = SXFindVisibleRenderWidgetView(self.hostView);
  CALayer *source = SXFindRemoteLayerHost(rwhv.layer, 0);
  id contextId = [source valueForKey:@"contextId"];
  Class hostClass = NSClassFromString(@"CALayerHost");
  if (!rwhv || !source || !contextId || !hostClass) return nil;
  if ([contextId respondsToSelector:@selector(unsignedIntValue)] && [contextId unsignedIntValue] == 0) return nil;
  // A second host of the same remote context: the window server draws Chromium's live frames in both places.
  CALayer *mirror = [[hostClass alloc] init];
  [mirror setValue:contextId forKey:@"contextId"];
  mirror.actions = @{ @"position": [NSNull null], @"bounds": [NSNull null], @"transform": [NSNull null] };
  CALayer *container = [CALayer layer];
  container.geometryFlipped = YES;  // remote content is laid out top-down from the host's origin
  container.masksToBounds = YES;
  container.bounds = CGRectMake(0, 0, rwhv.bounds.size.width, rwhv.bounds.size.height);
  container.actions = @{ @"position": [NSNull null], @"bounds": [NSNull null], @"transform": [NSNull null],
                         @"sublayers": [NSNull null] };
  [container addSublayer:mirror];
  return container;
}

- (NSSize)displayedContentFrameSize {
  if (_isClosed) return NSZeroSize;
  NSView *rwhv = SXFindVisibleRenderWidgetView(self.hostView);
  CALayer *source = SXFindRemoteLayerHost(rwhv.layer, 0);
  if (!source) return NSZeroSize;
  CALayer *sized = source.superlayer ?: source;
  return NSSizeFromCGSize(sized.bounds.size);
}

- (void)refreshCurrentFrameWithCompletion:(void (^)(id _Nullable surface, NSSize size))completion {
  if (!completion) return;
  if (![self freezeFrameEligibleForCapture] || !_tabActiveState) {
    completion(nil, NSZeroSize);
    return;
  }
  CGFloat scale = self.hostView.window.backingScaleFactor;
  if (scale < 1.0) scale = 2.0;
  CGFloat capturedScrollY = self.scrollY;
  CFTimeInterval hiddenGen = _tabHiddenAt;
  NSUInteger navGen = _freezeGeneration;
  __weak SXBrowserTab *weakSelf = self;
  // High-quality JPEG (q=94) with priority=true completes in ~25-50ms instead of ~290-350ms for lossless
  // non-priority PNG, eliminating enter/exit fullscreen stalls and 300ms fallback timeouts on cross-origin videos.
  _client->CaptureFreezeFrameFast([weakSelf, scale, capturedScrollY, hiddenGen, navGen, completion](const std::string& imgBytes) {
    NSData *data = imgBytes.empty() ? nil : [NSData dataWithBytes:imgBytes.data() length:imgBytes.size()];
    dispatch_async(SXPreviewSnapshotDecodeQueue(), ^{
      id surface = nil;
      if (data) {
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
        if (src) {
          NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCacheImmediately : @YES };
          CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
          CFRelease(src);
          if (img) { surface = SXCopyImageToIOSurface(img); CGImageRelease(img); }
        }
      }
      dispatch_async(dispatch_get_main_queue(), ^{
        SXBrowserTab *strongSelf = weakSelf;
        BOOL valid = surface && strongSelf && !strongSelf->_isClosed && strongSelf->_tabActiveState &&
                     strongSelf->_tabHiddenAt == hiddenGen && strongSelf->_freezeGeneration == navGen &&
                     !strongSelf.hostView.isHiddenOrHasHiddenAncestor;
        if (!valid) { completion(nil, NSZeroSize); return; }
        strongSelf->_standbyImage = surface;
        strongSelf->_standbyScale = scale;
        strongSelf->_standbyCapturedAt = CACurrentMediaTime();
        strongSelf->_standbyScrollY = capturedScrollY;
        strongSelf->_standbyEntryID = strongSelf.currentNavigationEntryID;
        completion(surface, [strongSelf currentFrameSize]);
      });
    });
  });
}

- (void)captureStandbyBeforeHideWithCompletion:(void (^ _Nullable)(void))completion {
  void (^done)(void) = ^{
    if (completion) completion();
  };
  if (_isClosed || !_client || !_browser || ![self freezeFrameEligibleForCapture] ||
      _freezeOverlay || _mainFrameLoading || _pendingMainFrameNavigation || self.pageScale > 1.01) {
    SXFreezeLog(@"standby-hide-skip eligible=%d overlay=%d loading=%d pending=%d",
                [self freezeFrameEligibleForCapture], _freezeOverlay != nil, _mainFrameLoading, _pendingMainFrameNavigation);
    done();
    return;
  }
  NSRect webRect = [self.hostView webContentRectForBounds:self.hostView.bounds];
  CGFloat backingScale = self.hostView.window.backingScaleFactor > 0.5 ? self.hostView.window.backingScaleFactor : 2.0;
  if (!_standbyDirtyFromScroll && _standbyImage &&
      fabs(_standbyScrollY - self.scrollY) <= 1.0 &&
      (_standbyEntryID <= 0 || self.currentNavigationEntryID <= 0 ||
       _standbyEntryID == self.currentNavigationEntryID) &&
      fabs((CGFloat)SXFreezeImageWidth(_standbyImage) - webRect.size.width * backingScale) <= 2.0 &&
      fabs((CGFloat)SXFreezeImageHeight(_standbyImage) - webRect.size.height * backingScale) <= 2.0) {
    SXFreezeLog(@"standby-hide-valid");
    done();
    return;
  }
  [self cancelSettledScrollSnapshotTimer];
  CGFloat capturedScrollY = self.scrollY;
  NSInteger capturedEntryID = self.currentNavigationEntryID;
  NSUInteger captureGen = _previewCaptureGeneration;
  NSSize logicalSize = webRect.size;
  __block BOOL completed = NO;
  void (^finishOnce)(void) = ^{
    if (completed) return;
    completed = YES;
    done();
  };
  // Allow up to 0.65s for Chromium's CopyFromSurface GPU readback under fast-switch load (the tab
  // sits invisibly behind the active tab while capturing), and release the hide gate as soon as
  // bytes arrive rather than waiting for off-thread JPEG decode/IOSurface upload.
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.65 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    if (!completed) {
      SXFreezeLog(@"standby-hide-timeout url=%@", self.currentURL.host);
    }
    finishOnce();
  });
  SXFreezeLog(@"standby-hide-start url=%@ sY=%.1f curY=%.1f", self.currentURL.host, _standbyScrollY, capturedScrollY);
  __weak SXBrowserTab *weakSelf = self;
  _client->CaptureFreezeFrameFast([weakSelf, backingScale, capturedScrollY, capturedEntryID, captureGen, logicalSize, finishOnce](const std::string& pngBytes) {
    NSData *data = pngBytes.empty() ? nil : [NSData dataWithBytes:pngBytes.data() length:pngBytes.size()];
    NSUInteger byteCount = data.length;
    // CopyFromSurface has already read the live GPU surface; let the window controller hide hostView now.
    dispatch_async(dispatch_get_main_queue(), ^{
      SXBrowserTab *strongSelf = weakSelf;
      if (strongSelf) {
        SXFreezeLog(@"standby-hide-bytes url=%@ bytes=%lu", strongSelf.currentURL.host, (unsigned long)byteCount);
      }
      finishOnce();
    });
    if (!data) {
      return;
    }
    dispatch_async(SXPreviewSnapshotDecodeQueue(), ^{
      id surface = nil;
      NSImage *decoded = nil;
      @autoreleasepool {
        CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
        if (src) {
          NSDictionary *opts = @{ (__bridge NSString *)kCGImageSourceShouldCacheImmediately : @YES };
          CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
          CFRelease(src);
          if (img) {
            surface = SXCopyImageToIOSurface(img);
            if (logicalSize.width >= 32.0 && logicalSize.height >= 32.0) {
              decoded = SXCreateDownscaledPreviewFromCGImage(img, logicalSize);
            }
            CGImageRelease(img);
          }
        }
      }
      dispatch_async(dispatch_get_main_queue(), ^{
        SXBrowserTab *strongSelf = weakSelf;
        if (!strongSelf || strongSelf->_isClosed) return;
        // Accept the captured surface even if async scroll telemetry landed right after switching away
        // (CopyFromSurface literally captured the tab's final resting scrolled frame before hiding).
        BOOL scrollMatches = !strongSelf->_tabActiveState || fabs(capturedScrollY - strongSelf.scrollY) <= 4.0;
        if (surface &&
            strongSelf->_previewCaptureGeneration == captureGen &&
            !strongSelf->_pendingMainFrameNavigation &&
            !(capturedEntryID > 0 && strongSelf.currentNavigationEntryID > 0 &&
              capturedEntryID != strongSelf.currentNavigationEntryID) &&
            strongSelf.pageScale <= 1.01 && scrollMatches) {
          CGFloat recordedScrollY = strongSelf.scrollY;
          strongSelf->_standbyImage = surface;
          strongSelf->_standbyScale = backingScale;
          strongSelf->_standbyCapturedAt = CACurrentMediaTime();
          strongSelf->_standbyScrollY = recordedScrollY;
          strongSelf->_standbyEntryID = capturedEntryID;
          strongSelf->_standbyDirtyFromScroll = NO;
          if (decoded) {
            strongSelf.cachedSnapshot = decoded;
            strongSelf.lastSnapshotEntryID = capturedEntryID;
            strongSelf.lastSnapshotScrollY = recordedScrollY;
          }
          SXFreezeLog(@"standby-hide-stored url=%@ sY=%.1f", strongSelf.currentURL.host, recordedScrollY);
        }
      });
    });
  }, /*priority=*/true);
}

// Every Page.captureScreenshot is encoded on the main thread (PNG ~45 ms, JPEG ~18 ms). After a scroll stop the
// top-edge colour sampler and the settled-scroll copy each took one, so two stalls sat right where the next
// fling tends to begin. The sampler now reads its strip from the copy that is about to be taken.
- (void)deliverPreviewPiggybacks:(NSData *)data {
  if (_previewPiggybacks.count == 0) return;
  NSArray *handlers = [_previewPiggybacks copy];
  [_previewPiggybacks removeAllObjects];
  for (void (^handler)(NSData *) in handlers) handler(data);
}

- (void)cancelSettledScrollSnapshotTimer {
  if (_scrollSnapshotTimer) {
    dispatch_source_cancel(_scrollSnapshotTimer);
    _scrollSnapshotTimer = nil;
  }
  if (!_previewCaptureInFlight) [self deliverPreviewPiggybacks:nil];
}

- (void)takeOwnCaptureForPreviewPiggybacks {
  if (_previewPiggybacks.count == 0) return;
  if (_isClosed || !_client || !_browser) {
    [self deliverPreviewPiggybacks:nil];
    return;
  }
  __weak SXBrowserTab *weakSelf = self;
  _client->CaptureSurfaceForTopEdgeSample([weakSelf](const std::string& imageBytes) {
    NSData *data = imageBytes.empty() ? nil : [NSData dataWithBytes:imageBytes.data() length:imageBytes.size()];
    dispatch_async(dispatch_get_main_queue(), ^{
      [weakSelf deliverPreviewPiggybacks:data];
    });
  });
}

- (void)clearStandbyFrame {
  _standbyImage = nil;
  _standbyEntryID = 0;
}

- (void)refreshSnapshotForPointerDown {
  // A click can start a same-document route change (YouTube, Reddit) or a link load a few hundred ms later, and
  // neither warns earlier. Copies taken at load or scroll stop can predate lazily painted content (YouTube results:
  // text without thumbnails), and a Back swipe then slid in that near-blank page. Re-take it while it still shows.
  if (_isClosed || _previewCaptureInFlight || _pendingMainFrameNavigation) return;
  if (_standbyImage && _standbyEntryID == self.currentNavigationEntryID &&
      CACurrentMediaTime() - _standbyCapturedAt < 1.0) {
    return;
  }
  SXFreezeLog(@"pointerdown-refresh entry=%ld", (long)self.currentNavigationEntryID);
  _pointerDownCaptureArmed = YES;
  [self capturePeriodicPreviewIfEligibleForce:YES];
  _pointerDownCaptureArmed = NO;
}

- (NSSize)currentFrameSize {
  id surf = _standbyImage;
  CGFloat scale = _standbyScale > 0.5 ? _standbyScale : 2.0;
  return surf ? NSMakeSize(SXFreezeImageWidth(surf) / scale, SXFreezeImageHeight(surf) / scale) : NSZeroSize;
}

- (BOOL)standbyImageMatchesScreen {
  if (!_standbyImage || ![self freezeFrameEligibleForCapture]) return NO;
  if ((CACurrentMediaTime() - _standbyCapturedAt) > 600.0) return NO;
  // The copy is dropped at every commit, so it always shows the current document; the history entry ID can't be
  // compared here because Chromium has already switched it to the destination by the time the views swap.
  if (fabs(_standbyScrollY - self.scrollY) > 1.0) return NO;
  return self.pageScale <= 1.01;
}

- (void)armFreezeFrameTimeout {
  [_freezeTimer invalidate];
  __weak SXBrowserTab *weakSelf = self;
  _freezeTimer = [NSTimer scheduledTimerWithTimeInterval:kSXFreezeFrameMaxHold repeats:NO block:^(NSTimer *t) {
    (void)t;
    [weakSelf removeFreezeFrame];
  }];
  _freezeTimer.tolerance = 0.05;
}

- (void)releaseFreezeFrameAfterLoadIfStillHeld {
  if (!_freezeOverlay && !_suppressFreezeForActiveNavigation) return;
  // The document finished loading without reporting a contentful paint (e.g. an empty page): give it a few more
  // frames, then show whatever it has. A swipe's same-document Back/Forward also "finishes loading" at once, while
  // the SPA is still re-rendering the route; the renderer reports ready when it has (700 ms at most), so wait past that.
  NSUInteger gen = _freezeGeneration;
  SXFreezeFrameView *overlay = _freezeOverlay;
  const double holdSec = _suppressFreezeForActiveNavigation ? 0.75 : 0.3;
  __weak SXBrowserTab *weakSelf = self;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(holdSec * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
    SXBrowserTab *strongSelf = weakSelf;
    if (!strongSelf || strongSelf->_isClosed) return;
    if (overlay && strongSelf->_freezeOverlay == overlay) [strongSelf removeFreezeFrame];
    if (strongSelf->_suppressFreezeForActiveNavigation && strongSelf->_freezeGeneration == gen) {
      strongSelf->_suppressFreezeForActiveNavigation = NO;
      if ([strongSelf.delegate respondsToSelector:@selector(browserTab:didBecomeVisuallyReadyForNavigation:)]) {
        [strongSelf.delegate browserTab:strongSelf didBecomeVisuallyReadyForNavigation:NO];
      }
    }
  });
}

- (void)deliverChromeUpdate:(dispatch_block_t)update {
  // While the old page is frozen on screen the toolbar must keep matching it; colour updates from the incoming
  // page are applied in the same transaction that reveals it.
  if (_freezeOverlay) {
    if (!_heldChromeUpdates) _heldChromeUpdates = [NSMutableArray array];
    [_heldChromeUpdates addObject:[update copy]];
    return;
  }
  update();
}

- (void)removeFreezeFrame {
  [_freezeTimer invalidate];
  _freezeTimer = nil;
  _freezeIsTabShow = NO;
  _bfcacheBarrierGeneration = 0;
  BOOL shouldRefreshColor = _deferredColorSampleAfterFreeze;
  _deferredColorSampleAfterFreeze = NO;
  if (!_freezeOverlay) {
    if (shouldRefreshColor && _tabActiveState && !_isClosed) {
      [self.colorSampler notifyTabActivated];
    }
    return;
  }
  SXFreezeLog(@"remove gen=%lu", (unsigned long)_freezeGeneration);
  SXFreezeFrameView *overlay = _freezeOverlay;
  _freezeOverlay = nil;
  NSArray<dispatch_block_t> *held = _heldChromeUpdates;
  _heldChromeUpdates = nil;
  [CATransaction begin];
  for (dispatch_block_t update in held) update();
  [CATransaction setDisableActions:YES];
  [overlay removeFromSuperview];
  [CATransaction commit];
  _freezeOverlay = nil;
  if (shouldRefreshColor && _tabActiveState && !_isClosed) {
    [self.colorSampler notifyTabActivated];
  }
}

- (void)discardFreezeFrame {
  _standbyImage = nil;
  _freezeGeneration += 1;
  _freezeCommittedGeneration = _freezeGeneration;
  _freezeImage = nil;
  _pendingFreezeStartAction = nil;
  _suppressFreezeForActiveNavigation = NO;
  _freezeIsTabShow = NO;
  _bfcacheBarrierGeneration = 0;
  _deferredColorSampleAfterFreeze = NO;
  [self removeFreezeFrame];
}

- (void)handleOverscrollY:(CGFloat)overscrollY armed:(BOOL)armed {
  // No-op: native AppKit ElasticScrollEngine owns all elastic overscroll state.
}

- (void)handlePullToRefreshTriggered {
  // No-op: native AppKit ElasticScrollEngine owns pull-to-refresh state.
}

- (BOOL)pixelSampleMatchesFixedHeaderColor:(NSColor *)domColor {
  if (!domColor) return NO;
  if (!self.colorSampler.hasSampleForCurrentNavigation || !self.colorSampler.lastSampledColor) {
    return YES;
  }
  // Never let a stale pre-scroll/pre-dock pixel sample veto a freshly detected DOM fixed/sticky header;
  // accept immediately for instant toolbar transitions and let the next post-change pixel sample verify it.
  if (self.colorSampler.lastSampleCompletedAt < self.domFixedHeaderChangedAt) {
    return YES;
  }
  NSColor *domSRGB = [domColor colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: domColor;
  // Translucent/frosted backdrop-filter bars (e.g. YouTube masthead, Apple nav) show horizontally varying
  // scrolling content underneath; never pixel-veto them on uniformity or edge delta.
  if (domSRGB.alphaComponent < 0.98) {
    return YES;
  }
  // Require the actual rendered top 3pt strip to be horizontally uniform across the full viewport width.
  if (self.colorSampler.lastSampleUniformity < 0.65 || self.colorSampler.lastSampleEdgeDelta > 0.18) {
    return NO;
  }
  NSColor *pixSRGB = [self.colorSampler.lastSampledColor colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
  if (!pixSRGB) return YES;
  double dr = fabs(domSRGB.redComponent - pixSRGB.redComponent);
  double dg = fabs(domSRGB.greenComponent - pixSRGB.greenComponent);
  double db = fabs(domSRGB.blueComponent - pixSRGB.blueComponent);
  return fmax(dr, fmax(dg, db)) <= 0.14;
}

- (void)reconcileFixedHeaderColorWithPixelSample {
  if (_isClosed) return;
  NSColor *effective = nil;
  if (self.viewportOverlay && _softEdgeToolbar && self.pageScale <= 1.001) {
    if (self.colorSampler.lastSampleCompletedAt >= self.domFixedHeaderChangedAt) {
      effective = self.colorSampler.lastSampledColor;
    }
  } else if (self.domFixedHeaderColor && [self pixelSampleMatchesFixedHeaderColor:self.domFixedHeaderColor]) {
    effective = self.domFixedHeaderColor;
  }
  BOOL changed = NO;
  if (effective == nil && self.fixedHeaderColor == nil) {
    changed = NO;
  } else if (effective == nil || self.fixedHeaderColor == nil) {
    changed = YES;
  } else {
    NSColor *a = [effective colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: effective;
    NSColor *b = [self.fixedHeaderColor colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: self.fixedHeaderColor;
    changed = fabs(a.redComponent - b.redComponent) > 0.004 ||
              fabs(a.greenComponent - b.greenComponent) > 0.004 ||
              fabs(a.blueComponent - b.blueComponent) > 0.004 ||
              fabs(a.alphaComponent - b.alphaComponent) > 0.004;
  }
  if (!changed) return;
  self.fixedHeaderColor = effective;
  __weak SXBrowserTab *weakSelf = self;
  [self deliverChromeUpdate:^{
    SXBrowserTab *t = weakSelf;
    if (t && [t.delegate respondsToSelector:@selector(browserTab:didUpdateFixedHeaderColor:)]) {
      [t.delegate browserTab:t didUpdateFixedHeaderColor:effective];
    }
  }];
}

- (void)handleFixedHeaderColor:(nullable NSColor *)color viewportOverlay:(BOOL)overlay {
  if (_isClosed) return;
  _pendingOriginThemeReset = NO;
  BOOL domChanged = NO;
  if ((color == nil) != (self.domFixedHeaderColor == nil)) {
    domChanged = YES;
  } else if (color && self.domFixedHeaderColor) {
    NSColor *a = [color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: color;
    NSColor *b = [self.domFixedHeaderColor colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: self.domFixedHeaderColor;
    domChanged = fabs(a.redComponent - b.redComponent) > 0.004 ||
                 fabs(a.greenComponent - b.greenComponent) > 0.004 ||
                 fabs(a.blueComponent - b.blueComponent) > 0.004 ||
                 fabs(a.alphaComponent - b.alphaComponent) > 0.004;
  }
  BOOL overlayChanged = self.viewportOverlay != overlay;
  self.viewportOverlay = overlay;
  if (overlayChanged) {
    domChanged = YES;
    [self.colorSampler forgetLastEmittedColor];
  }
  self.domFixedHeaderColor = color;
  if (domChanged) {
    self.domFixedHeaderChangedAt = CACurrentMediaTime();
  }
  [self reconcileFixedHeaderColorWithPixelSample];
  if (domChanged && (color || overlayChanged) && _tabActiveState && !self.hostView.isHidden) {
    [self.colorSampler notifyScrollOffsetChanged];
  }
}

static uint32_t SXPackedRGBKey(NSColor *c) {
  NSColor *x = [c colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: c;
  auto q = [](CGFloat v) { return (uint32_t)lround(fmin(1.0, fmax(0.0, v)) * 255.0); };
  return (q(x.redComponent) << 16) | (q(x.greenComponent) << 8) | q(x.blueComponent);
}

static double SXMaxChannelDelta(NSColor *a, NSColor *b) {
  NSColor *x = [a colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: a;
  NSColor *y = [b colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: b;
  return fmax(fabs(x.redComponent - y.redComponent),
              fmax(fabs(x.greenComponent - y.greenComponent), fabs(x.blueComponent - y.blueComponent)));
}

/// YES when the pixel sample agrees with the DOM edge colour now on the toolbar. A clear disagreement (the DOM
/// missed something painted over the content: a pointer-events:none overlay, a pseudo-element, a mask) makes
/// this document pixel-only until it navigates. Only judged once the DOM colour has been stable long enough
/// that the readback cannot predate it.
/// YES while the toolbar shows a DOM edge colour this document's pixels already confirmed, so another automatic
/// readback would only re-measure it.
- (BOOL)domEdgeColorIsConfirmed {
  if (self.viewportOverlay || [self samplesBehindToolbar]) return NO;
  NSColor *dom = self.domEdgeColor;
  if (!dom || self.domEdgeUntrusted || self.fixedHeaderColor != nil) return NO;
  if (CACurrentMediaTime() - self.domEdgeChangedAt < 0.15) return NO;
  return [self.domEdgeConfirmedKeys containsObject:@(SXPackedRGBKey(dom))];
}

- (BOOL)pixelSampleConfirmsDOMEdgeColor:(NSColor *)pixel {
  if (self.viewportOverlay || [self samplesBehindToolbar]) return NO;
  NSColor *dom = self.domEdgeColor;
  if (!dom || self.domEdgeUntrusted || self.fixedHeaderColor != nil || !pixel) return NO;
  if (CACurrentMediaTime() - self.domEdgeChangedAt < 0.15) return NO;
  double delta = SXMaxChannelDelta(dom, pixel);
  if (delta <= 0.06) {
    if (!self.domEdgeConfirmedKeys) self.domEdgeConfirmedKeys = [NSMutableSet set];
    [self.domEdgeConfirmedKeys addObject:@(SXPackedRGBKey(dom))];
    return YES;
  }
  if (delta > 0.10) {
    self.domEdgeUntrusted = YES;
  }
  return NO;
}

- (void)handleEdgeContentColor:(nullable NSColor *)color {
  if (_isClosed) return;
  // Unknown-to-unknown can represent a newly painted image. The renderer
  // deduplicates ordinary probes. Reuse the scroll sampler's idle gate.
  if (!color && _softEdgeToolbar && _tabActiveState && !_mainFrameLoading &&
      !self.fixedHeaderColor && !_scrollInteractionActive && !_pinchInteractionActive) {
    [self.colorSampler notifyScrollOffsetChanged];
  }
  if ((color == nil) == (self.domEdgeColor == nil) && (!color || SXMaxChannelDelta(color, self.domEdgeColor) < 0.004)) {
    return;
  }
  self.domEdgeColor = color;
  self.domEdgeChangedAt = CACurrentMediaTime();
  if (!color || self.fixedHeaderColor != nil || self.pageScale > 1.001) return;
  // A seam hint is provisional while moving. The center pixel sample wins
  // once input stops, even when the two rows have different backgrounds.
  BOOL movingSoftEdge = _softEdgeToolbar && _scrollInteractionActive && !_pinchInteractionActive;
  if (!movingSoftEdge && (self.domEdgeUntrusted || [self samplesBehindToolbar])) return;
  // Pixel samples are blocked while the user scrolls and debounced after; the DOM colour arrives within a frame or
  // two of the content reaching the toolbar, so the tint follows colour bands while scrolling.
  NSColor *srgb = [color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: color;
  self.lastSampledTopEdgeColor = srgb;
  [self.colorSampler forgetLastEmittedColor];
  double lum = SXRelativeLuminanceSRGB(srgb.redComponent, srgb.greenComponent, srgb.blueComponent);
  __weak SXBrowserTab *weakSelf = self;
  [self deliverChromeUpdate:^{
    SXBrowserTab *t = weakSelf;
    if (t && [t.delegate respondsToSelector:@selector(browserTab:didSampleTopEdgeColor:relativeLuminance:)]) {
      [t.delegate browserTab:t didSampleTopEdgeColor:srgb relativeLuminance:lum];
    }
  }];
}

- (void)handlePageBackgroundColor:(NSColor *)color {
  if (_isClosed || !color) return;
  _pendingPageBackgroundReset = NO;
  NSColor *srgb = [color colorUsingColorSpace:[NSColorSpace sRGBColorSpace]] ?: color;
  self.pageBackgroundColor = srgb;
  [self syncHostCanvasBackgroundColor];
  [self flushPendingOriginThemeResetIfNeeded];
  if (self.fixedHeaderColor != nil || [self samplesBehindToolbar]) return;
  double lum = SXRelativeLuminanceSRGB(srgb.redComponent, srgb.greenComponent, srgb.blueComponent);
  self.lastSampledTopEdgeColor = srgb;
  __weak SXBrowserTab *weakSelf = self;
  [self deliverChromeUpdate:^{
    SXBrowserTab *t = weakSelf;
    if (t && [t.delegate respondsToSelector:@selector(browserTab:didSampleTopEdgeColor:relativeLuminance:)]) {
      [t.delegate browserTab:t didSampleTopEdgeColor:srgb relativeLuminance:lum];
    }
  }];
}

- (void)handleNativeVideoID:(NSString *)videoID
                     srcURL:(NSString *)srcURL
                       rect:(NSRect)rect
                    visible:(BOOL)visible
                   autoplay:(BOOL)autoplay {
  if (_isClosed) return;
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateNativeVideoID:srcURL:rect:visible:autoplay:)]) {
    [self.delegate browserTab:self
       didUpdateNativeVideoID:videoID
                       srcURL:srcURL
                         rect:rect
                      visible:visible
                     autoplay:autoplay];
  }
}

- (void)handleAuthEventJSON:(NSString *)jsonString {
  if (_isClosed) return;
  if (jsonString.length > 0 && [jsonString containsString:@"\"apple_signin_intent\""]) {
    _lastAppleSignInIntentTime = CFAbsoluteTimeGetCurrent();
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:didReceiveAuthEventJSON:)]) {
    [self.delegate browserTab:self didReceiveAuthEventJSON:jsonString ?: @""];
  }
}

- (void)handleDistractionEventJSON:(NSString *)jsonString {
  if (_isClosed) return;
  if ([self.delegate respondsToSelector:@selector(browserTab:didReceiveDistractionEventJSON:)]) {
    [self.delegate browserTab:self didReceiveDistractionEventJSON:jsonString ?: @""];
  }
}

- (BOOL)hasRecentAppleSignInIntent {
  if (_lastAppleSignInIntentTime <= 0) return NO;
  return (CFAbsoluteTimeGetCurrent() - _lastAppleSignInIntentTime) < 6.0;
}

- (CefRefPtr<CefClient>)prepareAuthPopupClientWithInitialURL:(nullable NSURL *)url {
  [self closeAuthPopup];
  self.activeAuthPopupURL = url;
  CefRefPtr<CefClient> client = new SXAuthPopupClient(self);
  _authPopupClient = client;
  if (url) {
    NSURL *initialURL = url;
    dispatch_async(dispatch_get_main_queue(), ^{
      if (!self->_isClosed && [self.delegate respondsToSelector:@selector(browserTab:didOpenAuthPopupWithURL:)]) {
        [self.delegate browserTab:self didOpenAuthPopupWithURL:initialURL];
      }
    });
  }
  return client;
}

- (void)handleAuthPopupBrowserCreated:(CefRefPtr<CefBrowser>)browser {
  if (_isClosed) {
    if (browser && browser->GetHost()) {
      browser->GetHost()->CloseBrowser(true);
    }
    return;
  }
  _authPopupBrowser = browser;
  if (browser && browser->GetHost()) {
    NSView *cefView = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
    if (cefView) {
      NSRect b = self.authPopupContainerView.bounds;
      if (b.size.width < 100 || b.size.height < 100) {
        b = NSMakeRect(0, 0, 440, 500);
        self.authPopupContainerView.frame = b;
      }
      cefView.frame = b;
      cefView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    }
    [self presentAuthPopupWindow];
    browser->GetHost()->NotifyScreenInfoChanged();
    browser->GetHost()->SetFocus(true);
  }
}

/// Sign in with Apple (and other window.open sign-in popups routed here) is shown as a real popup window holding
/// the provider's own page. The popup stays a true child of the page (window.opener works, so the result reaches
/// the site); it used to be hidden in a container and driven behind a look-alike Apple sheet.
- (NSWindow *)authPopupWindow {
  return _authPopupWindow;
}

- (void)setRequestedAuthPopupSize:(NSSize)size {
  _requestedAuthPopupSize = size;
}

- (void)presentAuthPopupWindow {
  if (_authPopupWindow) {
    [_authPopupWindow makeKeyAndOrderFront:nil];
    [[SXExtensionManager sharedManager] notifyActiveTabChanged];
    return;
  }
  NSWindow *parent = self.hostView.window;
  NSSize size = NSMakeSize(500, 680);
  NSRect screenFrame = (parent.screen ?: NSScreen.mainScreen ?: NSScreen.screens.firstObject).visibleFrame;
  if (_requestedAuthPopupSize.width >= 1) {
    size.width = MAX(320, MIN(_requestedAuthPopupSize.width, NSWidth(screenFrame) - 40));
  }
  if (_requestedAuthPopupSize.height >= 1) {
    size.height = MAX(320, MIN(_requestedAuthPopupSize.height, NSHeight(screenFrame) - 60));
  }
  NSRect pf = parent ? parent.frame : (NSScreen.mainScreen ?: NSScreen.screens.firstObject).visibleFrame;
  NSRect frame = NSMakeRect(NSMidX(pf) - size.width / 2, NSMidY(pf) - size.height / 2, size.width, size.height);
  NSWindow *win = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                         NSWindowStyleMaskResizable)
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
  win.releasedWhenClosed = NO;
  win.title = self.activeAuthPopupURL.host ?: @"Sign In";
  win.minSize = NSMakeSize(360, 420);
  [self.authPopupContainerView removeFromSuperview];
  self.authPopupContainerView.frame = ((NSView *)win.contentView).bounds;
  self.authPopupContainerView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [win.contentView addSubview:self.authPopupContainerView];
  for (NSView *sub in self.authPopupContainerView.subviews) {
    sub.frame = self.authPopupContainerView.bounds;
  }
  win.delegate = (id<NSWindowDelegate>)self;
  _authPopupWindow = win;
  [win makeKeyAndOrderFront:nil];
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)windowDidBecomeKey:(NSNotification *)note {
  if (note.object != _authPopupWindow) return;
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)windowDidResignKey:(NSNotification *)note {
  if (note.object != _authPopupWindow) return;
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)windowDidBecomeMain:(NSNotification *)note {
  if (note.object != _authPopupWindow) return;
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)windowDidResignMain:(NSNotification *)note {
  if (note.object != _authPopupWindow) return;
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

/// Closing the sign-in window by hand closes the popup page (the opener sees window.closed).
- (void)windowWillClose:(NSNotification *)note {
  if (note.object != _authPopupWindow) return;
  _authPopupWindow.delegate = nil;
  _authPopupWindow = nil;
  [self.authPopupContainerView removeFromSuperview];
  if (_authPopupBrowser) {
    [self closeAuthPopup];
  } else {
    [[SXExtensionManager sharedManager] notifyActiveTabChanged];
  }
}

- (void)dismissAuthPopupWindow {
  NSWindow *win = _authPopupWindow;
  if (!win) return;
  _authPopupWindow = nil;
  win.delegate = nil;
  [self.authPopupContainerView removeFromSuperview];
  [win orderOut:nil];
  [win close];
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
}

- (void)handleAuthPopupURLChanged:(NSURL *)url {
  if (_isClosed || !url) return;
  self.activeAuthPopupURL = url;
  if (_authPopupWindow && url.host.length > 0) {
    _authPopupWindow.title = url.host;
  }
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateAuthPopupURL:)]) {
    [self.delegate browserTab:self didUpdateAuthPopupURL:url];
  }
}

- (void)handleAuthPopupLoadStarted {
  if (_isClosed) return;
  SXHideNativeLoadErrorOverlay(self.authPopupContainerView);
}

- (void)handleAuthPopupLoadError:(NSInteger)errorCode
                       errorText:(NSString *)errorText
                       failedURL:(NSURL *)failedURL {
  if (_isClosed) return;
  SXShowNativeLoadErrorOverlay(self.authPopupContainerView, errorCode, errorText, failedURL);
}

- (void)handleAuthPopupClosed:(CefRefPtr<CefBrowser>)browser {
  if (_authPopupBrowser && browser && _authPopupBrowser->GetIdentifier() != browser->GetIdentifier()) {
    return;
  }
  _authPopupBrowser = nullptr;
  _authPopupClient = nullptr;
  self.activeAuthPopupURL = nil;
  [self dismissAuthPopupWindow];
  [[SXExtensionManager sharedManager] notifyActiveTabChanged];
  if (!_isClosed && [self.delegate respondsToSelector:@selector(browserTabDidCloseAuthPopup:)]) {
    [self.delegate browserTabDidCloseAuthPopup:self];
  }
}

- (void)handleDownloadStarted:(SXDownloadItem *)item {
  if ([self.delegate respondsToSelector:@selector(browserTab:didStartDownload:)]) {
    [self.delegate browserTab:self didStartDownload:item];
  }
}

- (void)handleDownloadUpdated:(SXDownloadItem *)item {
  if ([self.delegate respondsToSelector:@selector(browserTab:didUpdateDownload:)]) {
    [self.delegate browserTab:self didUpdateDownload:item];
  }
}

- (nullable SXBrowserTab *)handlePopupRequestURL:(NSURL *)url
                                     userGesture:(BOOL)userGesture {
  if ([self.delegate respondsToSelector:@selector(browserTab:requestNewTabWithURL:userGesture:)]) {
    return [self.delegate browserTab:self
                requestNewTabWithURL:url
                         userGesture:userGesture];
  }
  return nil;
}

- (BOOL)handleOpenRequestURL:(NSURL *)url
                 disposition:(SXWindowOpenDisposition)disposition
                 userGesture:(BOOL)userGesture {
  if (_isClosed || !url) return NO;
  if ([self.delegate respondsToSelector:@selector(browserTab:requestOpenURL:disposition:userGesture:)]) {
    return [self.delegate browserTab:self
                      requestOpenURL:url
                         disposition:disposition
                         userGesture:userGesture];
  }
  if ([self.delegate respondsToSelector:@selector(browserTab:requestNewTabWithURL:userGesture:)]) {
    (void)[self.delegate browserTab:self
               requestNewTabWithURL:url
                        userGesture:userGesture];
    return YES;
  }
  return NO;
}

- (BOOL)isPrivateBrowsing {
  return _incognito;
}

- (BOOL)shouldDeferBackgroundMedia {
  return (!_tabActiveState && !_hasEverBeenActivated);
}

- (void)handlePrivacyEvent:(SXPrivacyEvent *)event {
  if (_isClosed || !event) return;
  if ([self.delegate respondsToSelector:@selector(browserTab:didRecordPrivacyEvent:)]) {
    [self.delegate browserTab:self didRecordPrivacyEvent:event];
  }
}

- (void)handleConnectionSecurityState:(SXConnectionSecurityState)state host:(NSString *)host {
  if (_isClosed) return;
  NSString *cleanHost = host ?: @"";
  BOOL changed = (_connectionSecurityState != state) ||
                 (![(_connectionSecurityHost ?: @"") isEqualToString:cleanHost]);
  _connectionSecurityState = state;
  _connectionSecurityHost = [cleanHost copy];
  if (changed && [self.delegate respondsToSelector:@selector(browserTab:didUpdateConnectionSecurity:host:)]) {
    [self.delegate browserTab:self didUpdateConnectionSecurity:state host:cleanHost];
  }
}

- (void)sendPrivacyConfigUpdateDictionary:(CefRefPtr<CefDictionaryValue>)configDict {
  if (_isClosed || !_browser || !configDict) return;
  CefRefPtr<CefBrowser> targetBrowser = _browser;
  CefRefPtr<CefDictionaryValue> dictCopy = configDict->Copy(false);
  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      [](CefRefPtr<CefBrowser> b, CefRefPtr<CefDictionaryValue> cfg) {
        if (!b || !cfg) return;
        std::vector<CefString> frameIds;
        b->GetFrameIdentifiers(frameIds);
        for (const auto& fid : frameIds) {
          CefRefPtr<CefFrame> f = b->GetFrameByIdentifier(fid);
          if (!f || !f->IsValid()) continue;
          CefRefPtr<CefProcessMessage> msg = CefProcessMessage::Create("sx_privacy_config_update");
          msg->GetArgumentList()->SetDictionary(0, cfg->Copy(false));
          f->SendProcessMessage(PID_RENDERER, msg);
        }
      },
      targetBrowser, dictCopy)));
}

@end

#pragma mark - SXEngineRuntime

@interface SXEngineRuntime () {
  CefRefPtr<SXBrowserApp> _app;
  CefRefPtr<CefRequestContext> _incognitoRequestContext;
  BOOL _cefLoaded;
  BOOL _contextInitialized;
  BOOL _startupExtensionsReady;
  BOOL _reentrancyDetected;
  BOOL _isPumping;
  std::atomic<bool> _immediatePumpPending;
  CFTimeInterval _navigationBurstUntil;
  int _activeScrollTabsCount;
  int _activePinchTabsCount;
  std::mutex _downloadMutex;
  std::unordered_map<uint32_t, CefRefPtr<CefDownloadItemCallback>> _downloads;
  std::mutex _prefsMutex;
  NSDictionary<NSString *, id> *_latestPreferences;
  std::atomic<int> _liveBrowserCount;
}

@property (nonatomic, readwrite, getter=isInitialized) BOOL initialized;
@property (nonatomic, readwrite, copy) NSString *chromiumVersion;
@property (nonatomic, readwrite, copy) NSString *userAgent;
@property (nonatomic, readwrite, copy) NSString *profileDirectory;
@property (nonatomic, readwrite) NSInteger activeRemoteDebuggingPort;
@property (nonatomic, strong) NSMutableArray<SXBrowserTab *> *mutableTabs;
@property (nonatomic, strong, nullable) NSTimer *pumpTimer;
@property (nonatomic, strong, nullable) id scrollPhaseMonitor;

@end

@implementation SXEngineRuntime

+ (instancetype)sharedRuntime {
  static SXEngineRuntime *shared = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    shared = [[SXEngineRuntime alloc] initPrivate];
  });
  return shared;
}

- (instancetype)initPrivate {
  self = [super init];
  if (self) {
    _mutableTabs = [NSMutableArray array];
    _chromiumVersion = [NSString
        stringWithFormat:@"%d.%d.%d.%d", CHROME_VERSION_MAJOR,
                         CHROME_VERSION_MINOR, CHROME_VERSION_BUILD,
                         CHROME_VERSION_PATCH];
    _userAgent = [NSString
        stringWithFormat:@"Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) "
                         @"AppleWebKit/537.36 (KHTML, like Gecko) "
                         @"Chrome/%d.0.0.0 Safari/537.36",
                         CHROME_VERSION_MAJOR];
    _profileDirectory = @"";
  }
  return self;
}

+ (void)installApplicationProtocolHooks {
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    Class appClass = NSApp ? [NSApp class] : [NSApplication class];
    if (!appClass) {
      return;
    }

    // Add CrAppProtocol / CefAppProtocol methods if not already implemented.
    if (!class_getInstanceMethod(appClass, @selector(isHandlingSendEvent))) {
      class_addMethod(appClass, @selector(isHandlingSendEvent),
                      (IMP)SXIsHandlingSendEvent, "B@:");
    }
    if (!class_getInstanceMethod(appClass, @selector(setHandlingSendEvent:))) {
      class_addMethod(appClass, @selector(setHandlingSendEvent:),
                      (IMP)SXSetHandlingSendEvent, "v@:B");
    }
    Protocol *cefProto = @protocol(CefAppProtocol);
    if (cefProto && !class_conformsToProtocol(appClass, cefProto)) {
      class_addProtocol(appClass, cefProto);
    }
    Protocol *crProto = @protocol(CrAppProtocol);
    if (crProto && !class_conformsToProtocol(appClass, crProto)) {
      class_addProtocol(appClass, crProto);
    }

    // Wrap -[NSApplication sendEvent:] to maintain isHandlingSendEvent state.
    Method sendEventMethod = class_getInstanceMethod(appClass, @selector(sendEvent:));
    if (sendEventMethod) {
      gOriginalSendEventIMP = method_getImplementation(sendEventMethod);
      if (gOriginalSendEventIMP != (IMP)SXSwizzledSendEvent) {
        method_setImplementation(sendEventMethod, (IMP)SXSwizzledSendEvent);
      }
    }

    SXInstallMediaServicesEntitlementCrashGuard();
  });
}

- (nullable NSString *)resolveFrameworkPathWithConfiguration:(SXEngineConfiguration *)config {
  NSFileManager *fm = [NSFileManager defaultManager];
  NSMutableArray<NSString *> *candidates = [NSMutableArray array];

  if (config.frameworkPath.length > 0) {
    [candidates addObject:config.frameworkPath];
  }

  NSString *privateFrameworks = [[NSBundle mainBundle] privateFrameworksPath];
  if (privateFrameworks.length > 0) {
    [candidates addObject:[privateFrameworks
                              stringByAppendingPathComponent:@"Chromium Embedded Framework.framework"]];
  }

  // Fallback relative to libSafariumBrowserCore.dylib location (e.g. BrowserCore/build -> ../third_party/cef/Release).
  Dl_info dlInfo;
  if (dladdr((const void *)&SXRelativeLuminanceSRGB, &dlInfo) && dlInfo.dli_fname) {
    NSString *dylibPath = [NSString stringWithUTF8String:dlInfo.dli_fname];
    NSString *buildDir = [dylibPath stringByDeletingLastPathComponent];
    NSString *browserCoreDir = [buildDir stringByDeletingLastPathComponent];
    [candidates addObject:[browserCoreDir
                              stringByAppendingPathComponent:@"third_party/custom-chromium/Chromium Embedded Framework.framework"]];
    [candidates addObject:[browserCoreDir
                              stringByAppendingPathComponent:@"third_party/cef/Release/Chromium Embedded Framework.framework"]];
  }

  for (NSString *candidate in candidates) {
    NSString *binary =
        [candidate stringByAppendingPathComponent:@"Chromium Embedded Framework"];
    if ([fm fileExistsAtPath:binary]) {
      return candidate;
    }
  }
  return nil;
}

- (BOOL)initializeWithConfiguration:(nullable SXEngineConfiguration *)configuration
                              error:(NSError * _Nullable * _Nullable)error {
  if (self.initialized) {
    return YES;
  }

  [SXEngineRuntime installApplicationProtocolHooks];

  SXEngineConfiguration *config =
      configuration ?: [SXEngineConfiguration defaultConfiguration];

  NSString *frameworkPath = [self resolveFrameworkPathWithConfiguration:config];
  if (!frameworkPath) {
    if (error) {
      *error = [NSError errorWithDomain:@"com.safarium.BrowserCore"
                                   code:1001
                               userInfo:@{
                                 NSLocalizedDescriptionKey :
                                     @"Chromium Embedded Framework.framework not found."
                               }];
    }
    return NO;
  }

  NSString *frameworkBinary =
      [frameworkPath stringByAppendingPathComponent:@"Chromium Embedded Framework"];
  setenv("SAFARIUM_CEF_FRAMEWORK_BINARY", frameworkBinary.UTF8String, 1);

  if (!_cefLoaded) {
    if (!cef_load_library(frameworkBinary.UTF8String)) {
      if (error) {
        *error = [NSError errorWithDomain:@"com.safarium.BrowserCore"
                                     code:1002
                                 userInfo:@{
                                   NSLocalizedDescriptionKey :
                                       [NSString stringWithFormat:@"Failed to load CEF framework at %@",
                                                                  frameworkBinary]
                                 }];
      }
      return NO;
    }
    _cefLoaded = YES;
  }

  // Ensure persistent profile directory exists.
  NSString *profileDir = config.userDataDir;
  if (profileDir.length == 0) {
    profileDir = [SXEngineConfiguration defaultConfiguration].userDataDir;
  }
  [[NSFileManager defaultManager] createDirectoryAtPath:profileDir
                            withIntermediateDirectories:YES
                                             attributes:nil
                                                  error:nil];
  self.profileDirectory = profileDir;
  [[SXExtensionManager sharedManager] configureWithProfileDirectory:profileDir];

  CefSettings settings;
  settings.external_message_pump = true;
  settings.windowless_rendering_enabled = false;
  settings.persist_session_cookies = true;

  // Remote debugging is strictly opt-in (off by default for privacy and anti-guardrail hygiene).
  // Activated via `chrome://inspect/#remote-debugging` (`Safarium.Pref.RemoteDebuggingEnabled`),
  // explicit `SXEngineConfiguration.remoteDebuggingPort`, or `SAFARIUM_REMOTE_DEBUGGING_PORT`.
  NSInteger resolvedDebugPort = 0;
  const char *envDebugPort = getenv("SAFARIUM_REMOTE_DEBUGGING_PORT");
  if (envDebugPort && envDebugPort[0] != '\0') {
    NSInteger parsed = (NSInteger)strtol(envDebugPort, NULL, 10);
    if (parsed >= 1024 && parsed <= 65535) {
      resolvedDebugPort = parsed;
    }
  } else if (config.remoteDebuggingPort >= 1024 && config.remoteDebuggingPort <= 65535) {
    resolvedDebugPort = config.remoteDebuggingPort;
  } else {
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    if ([ud boolForKey:@"Safarium.Pref.RemoteDebuggingEnabled"]) {
      NSInteger savedPort = [ud integerForKey:@"Safarium.Pref.RemoteDebuggingPort"];
      if (savedPort < 1024 || savedPort > 65535) {
        savedPort = 9222;
      }
      resolvedDebugPort = savedPort;
    }
  }
  settings.remote_debugging_port = (int)resolvedDebugPort;
  self.activeRemoteDebuggingPort = resolvedDebugPort;
  const char *cefDebug = getenv("SAFARIUM_CEF_DEBUG");
  settings.log_severity = (cefDebug && strcmp(cefDebug, "1") == 0)
                              ? LOGSEVERITY_INFO
                              : LOGSEVERITY_WARNING;

  SXApplyPendingSiteStorageClear(profileDir);
  CefString(&settings.root_cache_path).FromString(profileDir.UTF8String);
  CefString(&settings.cache_path).FromString(profileDir.UTF8String);
  CefString(&settings.framework_dir_path).FromString(frameworkPath.UTF8String);

  NSString *bundlePath = [[NSBundle mainBundle] bundlePath];
  BOOL isInsideAppBundle = [bundlePath hasSuffix:@".app"];
  if (isInsideAppBundle) {
    CefString(&settings.main_bundle_path).FromString(bundlePath.UTF8String);
  }

  // Only override browser_subprocess_path if explicitly requested or if running
  // outside a standard macOS .app bundle with Contents/Frameworks/<AppName> Helper.app.
  NSString *execName =
      [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleExecutable"]
          ?: @"Safarium";
  NSString *expectedHelperName =
      [NSString stringWithFormat:@"%@ Helper.app", execName];
  NSString *bundledHelperApp = [[[NSBundle mainBundle] privateFrameworksPath]
      stringByAppendingPathComponent:expectedHelperName];
  BOOL hasBundledHelpers =
      isInsideAppBundle &&
      [[NSFileManager defaultManager] fileExistsAtPath:bundledHelperApp];

  if (config.helperExecutablePath.length > 0) {
    CefString(&settings.browser_subprocess_path)
        .FromString(config.helperExecutablePath.UTF8String);
  } else if (!hasBundledHelpers) {
    Dl_info dlInfo;
    if (dladdr((const void *)&SXRelativeLuminanceSRGB, &dlInfo) && dlInfo.dli_fname) {
      NSString *buildDir = [[NSString stringWithUTF8String:dlInfo.dli_fname]
          stringByDeletingLastPathComponent];
      NSString *devHelper = [buildDir
          stringByAppendingPathComponent:@"helpers/Safarium Helper.app/Contents/MacOS/Safarium Helper"];
      if ([[NSFileManager defaultManager] fileExistsAtPath:devHelper]) {
        CefString(&settings.browser_subprocess_path)
            .FromString(devHelper.UTF8String);
      }
    }
  }

  // Enable Chromium's macOS OS sandbox by default whenever bundled helpers and libcef_sandbox.dylib
  // are present inside a .app bundle. Allow explicit opt-out via SAFARIUM_DISABLE_SANDBOX=1 for
  // unbundled development or debugging runs.
  NSString *sandboxLibPath = [frameworkPath stringByAppendingPathComponent:@"Libraries/libcef_sandbox.dylib"];
  BOOL hasSandboxLib = [[NSFileManager defaultManager] fileExistsAtPath:sandboxLibPath];
  const char *disableSandbox = getenv("SAFARIUM_DISABLE_SANDBOX");
  BOOL sandboxDisabled = (disableSandbox && strcmp(disableSandbox, "1") == 0);
  BOOL useSandbox = hasBundledHelpers && hasSandboxLib && !sandboxDisabled;
  settings.no_sandbox = useSandbox ? false : true;

  if (config.locale.length > 0) {
    CefString(&settings.locale).FromString(config.locale.UTF8String);
  }

  // Forward actual process argv so macOS launch args are preserved cleanly.
  NSArray<NSString *> *procArgs = [[NSProcessInfo processInfo] arguments];
  std::vector<std::string> argStorage;
  std::vector<char *> argvPtrs;
  argStorage.reserve(procArgs.count);
  argvPtrs.reserve(procArgs.count);
  for (NSString *arg in procArgs) {
    argStorage.push_back(arg.UTF8String);
  }
  for (auto &s : argStorage) {
    argvPtrs.push_back(s.data());
  }

  CefMainArgs mainArgs((int)argvPtrs.size(), argvPtrs.data());
  _app = new SXBrowserApp();

  // Default Apple UIScrollView/WebKit rubber-band tension (`0.55` slope, `45%` viewport cap,
  // `0.17` momentum amplitude matching Safari 27.3 120fps mid-scroll fling peaks, and `1.60`
  // period -> `12.5/s` recoil) inherited by all CEF renderer/compositor subprocesses;
  // caller env overrides still win.
  setenv("SAFARIUM_RUBBERBAND_COEFF", "0.55", 0);
  setenv("SAFARIUM_RUBBERBAND_MAX_FRAC", "0.45", 0);
  setenv("SAFARIUM_RUBBERBAND_AMP", "0.17", 0);
  setenv("SAFARIUM_RUBBERBAND_PERIOD", "1.60", 0);

  // Populate initial privacy snapshot on main thread before any network/renderer work runs.
  sx::privacy::SXPrivacyEngine::Shared().InitializeDefaultsFromUserDefaults();

  if (!CefInitialize(mainArgs, settings, _app, nullptr)) {
    if (error) {
      *error = [NSError errorWithDomain:@"com.safarium.BrowserCore"
                                   code:1003
                               userInfo:@{
                                 NSLocalizedDescriptionKey :
                                     @"CefInitialize failed (check profile lock or helper bundles)."
                               }];
    }
    return NO;
  }

  self.initialized = YES;
  [self installScrollPhaseMonitorIfNeeded];
  [self scheduleMessagePumpWorkWithDelayMs:0];
  return YES;
}

- (void)installScrollPhaseMonitorIfNeeded {
  // Elastic scrolling & trackpad scroll monitoring are owned natively by SafariShell's ElasticScrollEngine.
}

- (BOOL)isContextInitialized {
  return _contextInitialized;
}

- (BOOL)isReadyToCreateTabBrowsers {
  return _contextInitialized && _startupExtensionsReady;
}

- (nullable NSDictionary<NSString *, id> *)cachedPreferencesCopy {
  std::lock_guard<std::mutex> lock(_prefsMutex);
  return _latestPreferences;
}

- (void)markContextInitialized {
  _contextInitialized = YES;
  CefRefPtr<CefRequestContext> globalCtx = CefRequestContext::GetGlobalContext();
  NSDictionary<NSString *, id> *prefs = [self cachedPreferencesCopy];
  if (globalCtx) {
    CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
        ^(CefRefPtr<CefRequestContext> ctx) {
          SXApplyPreferencesDictionaryToContext(ctx, prefs, false);
        },
        globalCtx)));
  }
  __weak SXEngineRuntime *weakSelf = self;
  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(^{
    [[SXExtensionManager sharedManager] captureSessionIDBase];
    dispatch_async(dispatch_get_main_queue(), ^{
      SXEngineRuntime *strongSelf = weakSelf;
      if (!strongSelf) return;
      [[SXExtensionManager sharedManager] waitForStartupExtensionsReadyWithCompletion:^{
        SXEngineRuntime *innerSelf = weakSelf;
        if (!innerSelf) return;
        innerSelf->_startupExtensionsReady = YES;
        for (SXBrowserTab *tab in [innerSelf.mutableTabs copy]) {
          [tab createChromiumBrowserIfNeeded];
        }
      }];
    });
  })));
}

- (void)notifyNavigationBurst {
  _navigationBurstUntil = CACurrentMediaTime() + 0.65;
  [self scheduleMessagePumpWorkWithDelayMs:0];
}

- (void)scheduleMessagePumpWorkOnMainWithDelayMs:(int64_t)delayMs {
  if (!self.initialized) {
    return;
  }
  if (delayMs <= 0) {
    if (_isPumping) {
      _reentrancyDetected = YES;
      return;
    }
    if (_immediatePumpPending.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    [self.pumpTimer invalidate];
    self.pumpTimer = nil;
    __weak SXEngineRuntime *weakSelf = self;
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
      SXEngineRuntime *strongSelf = weakSelf;
      if (!strongSelf) return;
      strongSelf->_immediatePumpPending.store(false, std::memory_order_release);
      [strongSelf pumpMessageLoopWork];
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
    return;
  }

  // Do not overwrite an already-pending immediate pump with a delayed timer.
  if (_immediatePumpPending.load(std::memory_order_acquire)) {
    return;
  }

  [self.pumpTimer invalidate];
  self.pumpTimer = nil;

  NSTimeInterval interval = MIN((double)delayMs / 1000.0, 1.0);
  __weak SXEngineRuntime *weakSelf = self;
  self.pumpTimer = [NSTimer timerWithTimeInterval:interval
                                          repeats:NO
                                            block:^(NSTimer * _Nonnull timer) {
                                              SXEngineRuntime *strongSelf = weakSelf;
                                              if (!strongSelf) return;
                                              if (strongSelf.pumpTimer == timer) {
                                                strongSelf.pumpTimer = nil;
                                              }
                                              [strongSelf pumpMessageLoopWork];
                                            }];
  // Eliminate macOS timer coalescing jitter on high-rate scroll/navigation frames while letting
  // long idle timers coalesce for minimal battery/CPU wakeups.
  self.pumpTimer.tolerance = (interval <= 0.020) ? 0.0 : MIN(0.05, interval * 0.2);
  [[NSRunLoop mainRunLoop] addTimer:self.pumpTimer forMode:NSRunLoopCommonModes];
}

- (void)scheduleMessagePumpWorkWithDelayMs:(int64_t)delayMs {
  if (NSThread.isMainThread) {
    [self scheduleMessagePumpWorkOnMainWithDelayMs:delayMs];
  } else if (delayMs <= 0) {
    if (!self.initialized) {
      return;
    }
    // Single-hop lock-free wakeup directly onto the main CFRunLoop, skipping the extra
    // scheduleMessagePumpWorkOnMainWithDelayMs -> CFRunLoopPerformBlock bounce on IO-thread IPC.
    if (_immediatePumpPending.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    __weak SXEngineRuntime *weakSelf = self;
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
      SXEngineRuntime *strongSelf = weakSelf;
      if (!strongSelf) return;
      strongSelf->_immediatePumpPending.store(false, std::memory_order_release);
      [strongSelf pumpMessageLoopWork];
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
  } else {
    __weak SXEngineRuntime *weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
      [weakSelf scheduleMessagePumpWorkOnMainWithDelayMs:delayMs];
    });
  }
}

- (void)pumpMessageLoopWork {
  if (!self.initialized) {
    return;
  }
  if (_isPumping) {
    _reentrancyDetected = YES;
    return;
  }

  [self.pumpTimer invalidate];
  self.pumpTimer = nil;

  // Drain immediate chained Chromium IPC/compositor work within a tight 4ms budget before
  // yielding back to AppKit, eliminating per-task CFRunLoop round-trip latency.
  _isPumping = YES;
  int slices = 0;
  const CFTimeInterval deadline = CACurrentMediaTime() + 0.004;
  do {
    _reentrancyDetected = NO;
    CefDoMessageLoopWork();
    slices++;
  } while (_reentrancyDetected && slices < 6 && CACurrentMediaTime() < deadline);
  _isPumping = NO;

  if (_reentrancyDetected) {
    _reentrancyDetected = NO;
    [self scheduleMessagePumpWorkWithDelayMs:0];
  } else if (!self.pumpTimer && !_immediatePumpPending.load(std::memory_order_acquire)) {
    // Keep 120Hz (8ms) fallback cadence during active scroll/pinch/navigation bursts; 250ms idle.
    int64_t heartbeatMs = (_activeScrollTabsCount > 0 || _activePinchTabsCount > 0 ||
                           CACurrentMediaTime() < _navigationBurstUntil) ? 8 : 250;
    [self scheduleMessagePumpWorkWithDelayMs:heartbeatMs];
  }
}

- (void)noteScrollInteractionActiveChanged:(BOOL)active {
  if (active) {
    _activeScrollTabsCount += 1;
    if (_activeScrollTabsCount == 1) {
      [self scheduleMessagePumpWorkWithDelayMs:0];
    }
  } else {
    _activeScrollTabsCount = MAX(0, _activeScrollTabsCount - 1);
  }
}

- (void)notePinchInteractionActiveChanged:(BOOL)active {
  if (active) {
    _activePinchTabsCount += 1;
    if (_activePinchTabsCount == 1) {
      [self scheduleMessagePumpWorkWithDelayMs:0];
    }
  } else {
    _activePinchTabsCount = MAX(0, _activePinchTabsCount - 1);
  }
}

- (nullable SXBrowserTab *)createTabWithInitialURL:(nullable NSURL *)initialURL
                                        parentView:(nullable NSView *)parentView
                                          delegate:(nullable id<SXBrowserTabDelegate>)delegate {
  return [self createTabWithInitialURL:initialURL
                            parentView:parentView
                              delegate:delegate
                             incognito:NO];
}

- (nullable SXBrowserTab *)createTabWithInitialURL:(nullable NSURL *)initialURL
                                        parentView:(nullable NSView *)parentView
                                          delegate:(nullable id<SXBrowserTabDelegate>)delegate
                                         incognito:(BOOL)incognito {
  return [self createTabWithInitialURL:initialURL
                            parentView:parentView
                              delegate:delegate
                             incognito:incognito
                                active:YES];
}

- (nullable SXBrowserTab *)createTabWithInitialURL:(nullable NSURL *)initialURL
                                        parentView:(nullable NSView *)parentView
                                          delegate:(nullable id<SXBrowserTabDelegate>)delegate
                                         incognito:(BOOL)incognito
                                            active:(BOOL)active {
  if (!self.initialized) {
    return nil;
  }
  SXBrowserTab *tab = [[SXBrowserTab alloc] initWithRuntime:self
                                                 initialURL:initialURL
                                                 parentView:parentView
                                                   delegate:delegate
                                                  incognito:incognito
                                                     active:active];
  [self.mutableTabs addObject:tab];
  [tab createChromiumBrowserIfNeeded];
  return tab;
}

- (CefRefPtr<CefRequestContext>)sharedIncognitoRequestContext {
  if (!_incognitoRequestContext) {
    class SXIncognitoRequestContextHandler : public CefRequestContextHandler {
     public:
      explicit SXIncognitoRequestContextHandler(SXEngineRuntime *rt) : runtime_(rt) {}
      void OnRequestContextInitialized(CefRefPtr<CefRequestContext> request_context) override {
        SXEngineRuntime *rt = runtime_;
        NSDictionary<NSString *, id> *prefs = rt ? [rt cachedPreferencesCopy] : nil;
        SXApplyPreferencesDictionaryToContext(request_context, prefs, true);
      }
     private:
      __weak SXEngineRuntime *runtime_;
      IMPLEMENT_REFCOUNTING(SXIncognitoRequestContextHandler);
    };

    CefRequestContextSettings ctxSettings;
    // Empty cache_path creates a true in-memory Chromium Off-The-Record / Incognito context
    // with isolated cookies, storage, and zero disk persistence.
    CefString(&ctxSettings.cache_path).FromString("");
    ctxSettings.persist_session_cookies = 0;
    _incognitoRequestContext =
        CefRequestContext::CreateContext(ctxSettings, new SXIncognitoRequestContextHandler(self));
  }
  return _incognitoRequestContext;
}

- (void)resetIncognitoSession {
  _incognitoRequestContext = nullptr;
  sx::privacy::SXPrivacyEngine::Shared().ResetIncognitoState();
}

- (NSArray<SXBrowserTab *> *)activeTabs {
  return [self.mutableTabs copy];
}

- (void)setForegroundTab:(nullable SXBrowserTab *)tab {
  BOOL sameTab = (_hasForegroundTabHint && _foregroundTab == tab);
  _hasForegroundTabHint = YES;
  _foregroundTab = tab;
  if (!sameTab) {
    [[SXExtensionManager sharedManager] notifyActiveTabChanged];
    return;
  }
  for (SXBrowserTab *t in self.mutableTabs) {
    if (t.hasActiveAuthPopup) {
      [[SXExtensionManager sharedManager] notifyActiveTabChanged];
      return;
    }
  }
}

- (BOOL)isRemoteDebuggingActive {
  return self.activeRemoteDebuggingPort >= 1024 && self.activeRemoteDebuggingPort <= 65535;
}

- (nullable NSString *)devToolsActivePortFilePath {
  if (self.profileDirectory.length == 0) {
    return nil;
  }
  return [self.profileDirectory stringByAppendingPathComponent:@"DevToolsActivePort"];
}

- (nullable NSString *)remoteDebuggingWebSocketURL {
  if (!self.isRemoteDebuggingActive) {
    return nil;
  }
  NSString *portFile = self.devToolsActivePortFilePath;
  if (portFile.length > 0 && [[NSFileManager defaultManager] fileExistsAtPath:portFile]) {
    NSString *contents = [NSString stringWithContentsOfFile:portFile
                                                   encoding:NSUTF8StringEncoding
                                                      error:nil];
    if (contents.length > 0) {
      NSMutableArray<NSString *> *lines = [NSMutableArray array];
      for (NSString *raw in [contents componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSString *trimmed = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (trimmed.length > 0) {
          [lines addObject:trimmed];
        }
      }
      if (lines.count >= 2) {
        NSInteger filePort = [lines[0] integerValue];
        NSString *wsPath = lines[1];
        if (filePort >= 1024 && filePort <= 65535 && [wsPath hasPrefix:@"/"]) {
          return [NSString stringWithFormat:@"ws://127.0.0.1:%ld%@", (long)filePort, wsPath];
        }
      }
    }
  }
  return [NSString stringWithFormat:@"ws://127.0.0.1:%ld", (long)self.activeRemoteDebuggingPort];
}

- (void)openDevToolsForRemoteWebSocketURL:(NSString *)wsURL {
  if (!self.initialized || !_contextInitialized || wsURL.length == 0) {
    return;
  }
  NSString *trimmed = [wsURL stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
  if (trimmed.length == 0) {
    return;
  }
  NSString *inspectorURL = nil;
  if ([trimmed hasPrefix:@"devtools://"] || [trimmed hasPrefix:@"http://"] || [trimmed hasPrefix:@"https://"]) {
    inspectorURL = trimmed;
  } else if ([trimmed hasPrefix:@"wss://"]) {
    NSString *stripped = [trimmed substringFromIndex:6];
    inspectorURL = [NSString stringWithFormat:@"devtools://devtools/bundled/inspector.html?wss=%@", stripped];
  } else if ([trimmed hasPrefix:@"ws://"]) {
    NSString *stripped = [trimmed substringFromIndex:5];
    inspectorURL = [NSString stringWithFormat:@"devtools://devtools/bundled/inspector.html?ws=%@", stripped];
  } else {
    inspectorURL = [NSString stringWithFormat:@"devtools://devtools/bundled/inspector.html?ws=%@", trimmed];
  }

  NSString *finalURL = [inspectorURL copy];
  dispatch_async(dispatch_get_main_queue(), ^{
    CefWindowInfo winInfo;
    winInfo.parent_view = nullptr;
    winInfo.runtime_style = CEF_RUNTIME_STYLE_CHROME;
    winInfo.bounds = CefRect(120, 120, 1100, 760);
    CefBrowserSettings browserSettings;
    CefBrowserHost::CreateBrowser(winInfo, nullptr, CefString(finalURL.UTF8String),
                                  browserSettings, nullptr, nullptr);
  });
}

- (void)tabDidClose:(SXBrowserTab *)tab {
  [self.mutableTabs removeObject:tab];
}

- (void)noteBrowserCreated {
  _liveBrowserCount.fetch_add(1, std::memory_order_acq_rel);
}

- (void)noteBrowserClosed {
  int prev = _liveBrowserCount.fetch_sub(1, std::memory_order_acq_rel);
  if (prev <= 0) {
    _liveBrowserCount.store(0, std::memory_order_release);
  }
}

- (NSInteger)liveBrowserCount {
  return (NSInteger)_liveBrowserCount.load(std::memory_order_acquire);
}

- (void)registerDownloadCallback:(CefRefPtr<CefDownloadItemCallback>)callback
                   forDownloadID:(uint32_t)downloadID {
  std::lock_guard<std::mutex> lock(_downloadMutex);
  _downloads[downloadID] = callback;
}

- (void)unregisterDownloadCallbackForDownloadID:(uint32_t)downloadID {
  std::lock_guard<std::mutex> lock(_downloadMutex);
  _downloads.erase(downloadID);
}

- (void)cancelDownloadWithID:(uint32_t)downloadID {
  CefRefPtr<CefDownloadItemCallback> cb;
  {
    std::lock_guard<std::mutex> lock(_downloadMutex);
    auto it = _downloads.find(downloadID);
    if (it != _downloads.end()) {
      cb = it->second;
      _downloads.erase(it);
    }
  }
  if (cb) {
    cb->Cancel();
  }
}

- (void)pauseDownloadWithID:(uint32_t)downloadID {
  CefRefPtr<CefDownloadItemCallback> cb;
  {
    std::lock_guard<std::mutex> lock(_downloadMutex);
    auto it = _downloads.find(downloadID);
    if (it != _downloads.end()) {
      cb = it->second;
    }
  }
  if (cb) {
    cb->Pause();
  }
}

- (BOOL)resumeDownloadWithID:(uint32_t)downloadID {
  CefRefPtr<CefDownloadItemCallback> cb;
  {
    std::lock_guard<std::mutex> lock(_downloadMutex);
    auto it = _downloads.find(downloadID);
    if (it != _downloads.end()) {
      cb = it->second;
    }
  }
  if (cb) {
    cb->Resume();
    return YES;
  }
  return NO;
}

- (void)applyPreferences:(NSDictionary<NSString *, id> *)preferences {
  if (!preferences.count) return;
  NSDictionary *prefsCopy = [preferences copy];
  {
    std::lock_guard<std::mutex> lock(_prefsMutex);
    _latestPreferences = prefsCopy;
  }
  if (!self.initialized) return;
  CefRefPtr<CefRequestContext> globalCtx = CefRequestContext::GetGlobalContext();
  CefRefPtr<CefRequestContext> incognitoCtx = _incognitoRequestContext;

  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      ^(CefRefPtr<CefRequestContext> gCtx, CefRefPtr<CefRequestContext> iCtx) {
        SXApplyPreferencesDictionaryToContext(gCtx, prefsCopy, false);
        SXApplyPreferencesDictionaryToContext(iCtx, prefsCopy, true);
      },
      globalCtx, incognitoCtx)));
}

- (void)clearWebsiteDataWithCompletion:(nullable void (^)(BOOL success))completion {
  NSString *profileDir = self.profileDirectory;
  CefRefPtr<CefRequestContext> globalCtx = CefRequestContext::GetGlobalContext();

  class SXClearDataTask : public CefTask {
   public:
    explicit SXClearDataTask(void (^block)(void)) : block_([block copy]) {}
    void Execute() override {
      if (block_) block_();
    }
   private:
    void (^block_)(void);
    IMPLEMENT_REFCOUNTING(SXClearDataTask);
  };

  CefPostTask(TID_UI, new SXClearDataTask(^{
    CefRefPtr<CefCookieManager> cm = globalCtx ? globalCtx->GetCookieManager(nullptr) : nullptr;
    if (cm) {
      cm->DeleteCookies(CefString(), CefString(), nullptr);
      cm->FlushStore(nullptr);
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      if (profileDir.length > 0) {
        NSFileManager *fm = [NSFileManager defaultManager];
        // Chromium keeps Local Storage / IndexedDB / Session Storage open (leveldb) while running, so deleting them
        // now would be racy and the browser would just re-flush them. Mark them for removal before the next launch.
        [@"1" writeToFile:[profileDir stringByAppendingPathComponent:@"ClearSiteStorageOnLaunch"]
               atomically:YES encoding:NSUTF8StringEncoding error:nil];
        NSArray<NSString *> *subPaths = @[
          @"Default/Cache",
          @"Default/Code Cache",
          @"Default/GPUCache",
          @"Default/Service Worker/CacheStorage",
          @"Cache"
        ];
        for (NSString *rel in subPaths) {
          NSString *full = [profileDir stringByAppendingPathComponent:rel];
          if ([fm fileExistsAtPath:full]) {
            [fm removeItemAtPath:full error:nil];
          }
        }
      }
      dispatch_async(dispatch_get_main_queue(), ^{
        if (completion) {
          completion(YES);
        }
      });
    });
  }));
}

- (void)dispatchPrivacyEvent:(SXPrivacyEvent *)event forTab:(nullable SXBrowserTab *)tab {
  if (!event) return;
  if (tab) {
    [tab handlePrivacyEvent:event];
  }
  [[NSNotificationCenter defaultCenter]
      postNotificationName:SXEngineRuntimeDidRecordPrivacyEventNotification
                    object:self
                  userInfo:@{@"event" : event}];
}

- (void)syncPrivacyPolicy:(NSDictionary<NSString *, id> *)policy {
  auto snap = sx::privacy::SXPrivacyEngine::Shared().UpdatePolicyFromDictionary(policy ?: @{});
  CefRefPtr<CefDictionaryValue> normalCfg = SXBuildPrivacyConfigUpdateDictionary(false);
  CefRefPtr<CefDictionaryValue> privateCfg = SXBuildPrivacyConfigUpdateDictionary(true);

  for (SXBrowserTab *tab in [self.mutableTabs copy]) {
    [tab sendPrivacyConfigUpdateDictionary:tab.isPrivateBrowsing ? privateCfg : normalCfg];
  }

  if (!self.initialized) return;
  CefRefPtr<CefRequestContext> globalCtx = CefRequestContext::GetGlobalContext();
  CefRefPtr<CefRequestContext> incognitoCtx = _incognitoRequestContext;

  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      [](CefRefPtr<CefRequestContext> gCtx,
         CefRefPtr<CefRequestContext> iCtx,
         std::shared_ptr<const sx::privacy::PolicySnapshot> s) {
        SXApplyPrivacySnapshotToContext(gCtx, s, false);
        SXApplyPrivacySnapshotToContext(iCtx, s, true);
      },
      globalCtx, incognitoCtx, snap)));
}

- (void)allowInsecureHTTPForHost:(NSString *)host {
  if (host.length == 0 || !host.UTF8String) return;
  std::string normTarget = sx::privacy::NormalizeHost(host.UTF8String);
  if (normTarget.empty()) return;

  bool matchedPrivate = false;
  bool matchedNormal = false;
  for (SXBrowserTab *tab in [self.mutableTabs copy]) {
    NSString *secHost = tab.connectionSecurityHost ?: tab.currentURL.host;
    if (secHost.UTF8String && sx::privacy::NormalizeHost(secHost.UTF8String) == normTarget) {
      if ([tab isPrivateBrowsing]) {
        matchedPrivate = true;
      } else {
        matchedNormal = true;
      }
    }
  }
  if (matchedPrivate && !matchedNormal) {
    sx::privacy::SXPrivacyEngine::Shared().AllowInsecureHTTPForHost(normTarget, true);
  } else if (matchedPrivate && matchedNormal) {
    sx::privacy::SXPrivacyEngine::Shared().AllowInsecureHTTPForHost(normTarget, true);
    sx::privacy::SXPrivacyEngine::Shared().AllowInsecureHTTPForHost(normTarget, false);
  } else {
    sx::privacy::SXPrivacyEngine::Shared().AllowInsecureHTTPForHost(normTarget, false);
  }
}

- (void)fetchWebsiteDataRecordsWithCompletion:(void (^)(NSArray<SXWebsiteDataRecord *> *records))completion {
  if (!completion) return;
  void (^completionCopy)(NSArray<SXWebsiteDataRecord *> *) = [completion copy];
  if (!self.initialized) {
    dispatch_async(dispatch_get_main_queue(), ^{
      completionCopy(@[]);
    });
    return;
  }

  class SXWebsiteDataFetchVisitor : public CefCookieVisitor {
   public:
    explicit SXWebsiteDataFetchVisitor(void (^cb)(NSArray<SXWebsiteDataRecord *> *))
        : cb_([cb copy]) {}

    ~SXWebsiteDataFetchVisitor() override {
      Finish();
    }

    bool Visit(const CefCookie& cookie,
               int count,
               int total,
               bool& deleteCookie) override {
      (void)count;
      (void)total;
      deleteCookie = false;
      std::string domain = sx::privacy::ToLowerASCII(CefString(&cookie.domain).ToString());
      while (!domain.empty() && domain.front() == '.') {
        domain.erase(domain.begin());
      }
      if (!domain.empty()) {
        counts_[domain] += 1;
      }
      return true;
    }

    void Finish() {
      if (finished_.exchange(true)) return;
      @autoreleasepool {
        NSMutableArray<SXWebsiteDataRecord *> *records = [NSMutableArray arrayWithCapacity:counts_.size()];
        for (const auto& kv : counts_) {
          NSString *dom = [NSString stringWithUTF8String:kv.first.c_str()];
          if (dom.length > 0) {
            [records addObject:[[SXWebsiteDataRecord alloc] initWithDomain:dom
                                                               cookieCount:kv.second
                                                                hasCookies:(kv.second > 0)
                                                                  hasCache:NO]];
          }
        }
        [records sortUsingComparator:^NSComparisonResult(SXWebsiteDataRecord *a, SXWebsiteDataRecord *b) {
          return [a.domain caseInsensitiveCompare:b.domain];
        }];
        NSArray<SXWebsiteDataRecord *> *result = [records copy];
        void (^cb)(NSArray<SXWebsiteDataRecord *> *) = cb_;
        dispatch_async(dispatch_get_main_queue(), ^{
          if (cb) cb(result);
        });
      }
    }

   private:
    std::unordered_map<std::string, NSInteger> counts_;
    void (^cb_)(NSArray<SXWebsiteDataRecord *> *);
    std::atomic<bool> finished_{false};
    IMPLEMENT_REFCOUNTING(SXWebsiteDataFetchVisitor);
  };

  CefRefPtr<CefRequestContext> globalCtx = CefRequestContext::GetGlobalContext();
  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      ^(CefRefPtr<CefRequestContext> ctx) {
        CefRefPtr<CefCookieManager> cm = ctx ? ctx->GetCookieManager(nullptr) : nullptr;
        if (!cm) {
          dispatch_async(dispatch_get_main_queue(), ^{
            completionCopy(@[]);
          });
          return;
        }
        CefRefPtr<SXWebsiteDataFetchVisitor> visitor = new SXWebsiteDataFetchVisitor(completionCopy);
        if (!cm->VisitAllCookies(visitor)) {
          visitor->Finish();
        }
      },
      globalCtx)));
}

- (void)removeWebsiteDataForDomains:(NSArray<NSString *> *)domains
                         completion:(nullable void (^)(BOOL success))completion {
  void (^completionCopy)(BOOL) = [completion copy];
  if (!self.initialized || domains.count == 0) {
    if (completionCopy) {
      dispatch_async(dispatch_get_main_queue(), ^{
        completionCopy(YES);
      });
    }
    return;
  }

  std::unordered_set<std::string> targetDomains;
  for (NSString *raw in domains) {
    if (![raw isKindOfClass:[NSString class]] || !raw.UTF8String) continue;
    std::string d = sx::privacy::ToLowerASCII(raw.UTF8String);
    while (!d.empty() && d.front() == '.') {
      d.erase(d.begin());
    }
    if (!d.empty()) {
      targetDomains.insert(std::move(d));
    }
  }
  if (targetDomains.empty()) {
    if (completionCopy) {
      dispatch_async(dispatch_get_main_queue(), ^{
        completionCopy(YES);
      });
    }
    return;
  }

  class SXFlushCookiesCallback : public CefCompletionCallback {
   public:
    explicit SXFlushCookiesCallback(void (^cb)(BOOL), bool ok)
        : cb_([cb copy]), ok_(ok) {}
    void OnComplete() override {
      if (cb_) {
        void (^cb)(BOOL) = cb_;
        bool ok = ok_;
        dispatch_async(dispatch_get_main_queue(), ^{
          cb(ok ? YES : NO);
        });
      }
    }
   private:
    void (^cb_)(BOOL);
    bool ok_;
    IMPLEMENT_REFCOUNTING(SXFlushCookiesCallback);
  };

  class SXRemoveDomainCookiesVisitor : public CefCookieVisitor {
   public:
    SXRemoveDomainCookiesVisitor(CefRefPtr<CefCookieManager> cm,
                                 std::unordered_set<std::string> targets,
                                 void (^cb)(BOOL))
        : cm_(cm), targets_(std::move(targets)), cb_([cb copy]) {}

    ~SXRemoveDomainCookiesVisitor() override {
      Finish(true);
    }

    bool Visit(const CefCookie& cookie,
               int count,
               int total,
               bool& deleteCookie) override {
      (void)count;
      (void)total;
      std::string domain = sx::privacy::ToLowerASCII(CefString(&cookie.domain).ToString());
      while (!domain.empty() && domain.front() == '.') {
        domain.erase(domain.begin());
      }
      bool match = false;
      std::string_view probe(domain);
      while (!probe.empty()) {
        if (targets_.count(std::string(probe)) > 0) {
          match = true;
          break;
        }
        size_t dot = probe.find('.');
        if (dot == std::string_view::npos) break;
        probe.remove_prefix(dot + 1);
      }
      deleteCookie = match;
      return true;
    }

    void Finish(bool ok) {
      if (finished_.exchange(true)) return;
      if (cm_) {
        if (!cm_->FlushStore(new SXFlushCookiesCallback(cb_, ok))) {
          if (cb_) {
            void (^cb)(BOOL) = cb_;
            dispatch_async(dispatch_get_main_queue(), ^{
              cb(NO);
            });
          }
        }
      } else if (cb_) {
        void (^cb)(BOOL) = cb_;
        dispatch_async(dispatch_get_main_queue(), ^{
          cb(ok ? YES : NO);
        });
      }
    }

   private:
    CefRefPtr<CefCookieManager> cm_;
    std::unordered_set<std::string> targets_;
    void (^cb_)(BOOL);
    std::atomic<bool> finished_{false};
    IMPLEMENT_REFCOUNTING(SXRemoveDomainCookiesVisitor);
  };

  CefRefPtr<CefRequestContext> globalCtx = CefRequestContext::GetGlobalContext();
  CefPostTask(TID_UI, CefCreateClosureTask(base::BindOnce(
      ^(CefRefPtr<CefRequestContext> ctx) {
        CefRefPtr<CefCookieManager> cm = ctx ? ctx->GetCookieManager(nullptr) : nullptr;
        if (!cm) {
          if (completionCopy) {
            dispatch_async(dispatch_get_main_queue(), ^{
              completionCopy(NO);
            });
          }
          return;
        }
        for (const auto& d : targetDomains) {
          cm->DeleteCookies(CefString("https://" + d + "/"), CefString(), nullptr);
          cm->DeleteCookies(CefString("http://" + d + "/"), CefString(), nullptr);
        }
        CefRefPtr<SXRemoveDomainCookiesVisitor> visitor =
            new SXRemoveDomainCookiesVisitor(cm, targetDomains, completionCopy);
        if (!cm->VisitAllCookies(visitor)) {
          visitor->Finish(false);
        }
      },
      globalCtx)));
}

#pragma mark Chrome Web Store MV3 Extensions

- (NSArray<NSString *> *)startupExtensionDirectories {
  return [[SXExtensionManager sharedManager] startupExtensionDirectories];
}

- (BOOL)isChromeWebStoreExtensionInstalled:(NSString *)storeID {
  return [[SXExtensionManager sharedManager] isStoreIDInstalled:storeID];
}

- (void)notifyExtensionsUpdated {
  NSArray<SXExtensionItem *> *list = [self installedExtensions];
  if ([self.extensionDelegate respondsToSelector:@selector(engineRuntime:didUpdateExtensions:)]) {
    [self.extensionDelegate engineRuntime:self didUpdateExtensions:list];
  }
  [[NSNotificationCenter defaultCenter]
      postNotificationName:SXEngineRuntimeDidUpdateExtensionsNotification
                    object:self
                  userInfo:@{@"extensions" : list}];
}

- (NSArray<SXExtensionItem *> *)installedExtensions {
  return [[SXExtensionManager sharedManager] installedExtensions];
}

- (NSArray<SXExtensionItem *> *)installedExtensionsForTab:(nullable SXBrowserTab *)tab {
  return [[SXExtensionManager sharedManager] installedExtensionsForTab:tab];
}

- (void)loadUnpackedExtensionAtPath:(NSString *)directoryPath
                         completion:(nullable void (^)(SXExtensionItem * _Nullable,
                                                       NSError * _Nullable))completion {
  [[SXExtensionManager sharedManager] loadUnpackedExtensionAtPath:directoryPath
                                                       completion:completion];
}

- (void)installExtensionFromCRXAtPath:(NSString *)crxPath
                           completion:(nullable void (^)(SXExtensionItem * _Nullable,
                                                         NSError * _Nullable))completion {
  [[SXExtensionManager sharedManager] installExtensionFromCRXAtPath:crxPath
                                                         completion:completion];
}

- (void)installExtensionFromChromeWebStoreID:(NSString *)storeID
                                  completion:(nullable void (^)(SXExtensionItem * _Nullable,
                                                                NSError * _Nullable))completion {
  [[SXExtensionManager sharedManager] installExtensionFromChromeWebStoreID:storeID
                                                                completion:completion];
}

- (void)uninstallExtensionWithID:(NSString *)extensionID
                      completion:(nullable void (^)(BOOL, NSError * _Nullable))completion {
  [[SXExtensionManager sharedManager] uninstallExtensionWithID:extensionID
                                                    completion:completion];
}

- (void)setExtensionWithID:(NSString *)extensionID
                   enabled:(BOOL)enabled
                completion:(nullable void (^)(BOOL, NSError * _Nullable))completion {
  [[SXExtensionManager sharedManager] setExtensionWithID:extensionID
                                                 enabled:enabled
                                              completion:completion];
}

- (void)setExtensionWithID:(NSString *)extensionID
            allowInPrivate:(BOOL)allowInPrivate
                completion:(nullable void (^)(BOOL, NSError * _Nullable))completion {
  [[SXExtensionManager sharedManager] setExtensionWithID:extensionID
                                          allowInPrivate:allowInPrivate
                                              completion:completion];
}

- (void)clearStorageForExtensionWithID:(NSString *)extensionID
                            completion:(nullable void (^)(BOOL, NSError * _Nullable))completion {
  [[SXExtensionManager sharedManager] clearStorageForExtensionWithID:extensionID
                                                          completion:completion];
}

- (nullable NSView *)createExtensionPopupViewForExtensionID:(NSString *)extensionID
                                                      width:(CGFloat)width
                                                     height:(CGFloat)height
                                                 parentView:(nullable NSView *)parentView {
  return [[SXExtensionManager sharedManager] createPopupViewForExtensionID:extensionID
                                                                     width:width
                                                                    height:height
                                                                parentView:parentView];
}

- (nullable NSView *)createExtensionPopupViewForExtensionID:(NSString *)extensionID
                                                      width:(CGFloat)width
                                                     height:(CGFloat)height
                                                 parentView:(nullable NSView *)parentView
                                                  isPrivate:(BOOL)isPrivate {
  return [[SXExtensionManager sharedManager] createPopupViewForExtensionID:extensionID
                                                                     width:width
                                                                    height:height
                                                                parentView:parentView
                                                                 isPrivate:isPrivate];
}

- (void)closeExtensionPopupForExtensionID:(nullable NSString *)extensionID {
  [[SXExtensionManager sharedManager] closePopupForExtensionID:extensionID];
}

- (NSArray<SXExtensionContextMenuItem *> *)contextMenuItemsForExtensionID:(NSString *)extensionID {
  return [[SXExtensionManager sharedManager] contextMenuItemsForExtensionID:extensionID];
}

- (void)triggerContextMenuItemWithID:(NSString *)menuItemID
                      forExtensionID:(NSString *)extensionID
                             pageURL:(nullable NSURL *)pageURL {
  [[SXExtensionManager sharedManager] triggerContextMenuItemWithID:menuItemID
                                                    forExtensionID:extensionID
                                                           pageURL:pageURL];
}

- (void)postNewTabRequestForURL:(NSURL *)url {
  if (!url) {
    return;
  }
  dispatch_block_t work = ^{
    // Close any open extension popup when an extension opens an options page or new tab.
    [[SXExtensionManager sharedManager] closeAllPopups];
    [[NSNotificationCenter defaultCenter]
        postNotificationName:SXEngineRuntimeRequestNewTabNotification
                      object:self
                    userInfo:@{@"url" : url}];
  };
  if (NSThread.isMainThread) {
    work();
  } else {
    dispatch_async(dispatch_get_main_queue(), work);
  }
}

- (void)postNewTabRequestForURL:(NSURL *)url isPrivate:(BOOL)isPrivate {
  if (!url) {
    return;
  }
  dispatch_block_t work = ^{
    [[SXExtensionManager sharedManager] closeAllPopups];
    [[NSNotificationCenter defaultCenter]
        postNotificationName:SXEngineRuntimeRequestNewTabNotification
                      object:self
                    userInfo:@{@"url" : url, @"isPrivate" : @(isPrivate)}];
  };
  if (NSThread.isMainThread) {
    work();
  } else {
    dispatch_async(dispatch_get_main_queue(), work);
  }
}

- (void)postNewWindowRequestForURL:(NSURL *)url {
  if (!url) {
    return;
  }
  dispatch_block_t work = ^{
    [[SXExtensionManager sharedManager] closeAllPopups];
    [[NSNotificationCenter defaultCenter]
        postNotificationName:SXEngineRuntimeRequestNewWindowNotification
                      object:self
                    userInfo:@{@"url" : url}];
  };
  if (NSThread.isMainThread) {
    work();
  } else {
    dispatch_async(dispatch_get_main_queue(), work);
  }
}

/// SAFARIUM_QUIT_DEBUG=1: timestamps for each quit phase on stderr (where the time goes when quitting is slow).
static void SXQuitLog(const char *step) {
  static const bool on = getenv("SAFARIUM_QUIT_DEBUG") != nullptr;
  if (!on) return;
  fprintf(stderr, "[Quit] %.3f %s\n", CFAbsoluteTimeGetCurrent(), step);
  fflush(stderr);
}

- (void)shutdown {
  if (!self.initialized) {
    return;
  }
  SXQuitLog("shutdown begin");
  // Persist cookies now: if a wedged browser makes us skip CefShutdown below, nothing recent is lost.
  if (CefRefPtr<CefCookieManager> cookies = CefCookieManager::GetGlobalManager(nullptr)) {
    cookies->FlushStore(nullptr);
  }

  [self.pumpTimer invalidate];
  self.pumpTimer = nil;
  if (self.scrollPhaseMonitor) {
    [NSEvent removeMonitor:self.scrollPhaseMonitor];
    self.scrollPhaseMonitor = nil;
  }

  // Cancel and drop any tracked download callbacks before closing browsers.
  {
    std::lock_guard<std::mutex> lock(_downloadMutex);
    _downloads.clear();
  }

  // Initiate forced close on every open tab, then drop strong tab references so no
  // CefRefPtr<SXBrowserClient> or host NSView stays pinned across shutdown.
  {
    NSArray<SXBrowserTab *> *tabs = [self.mutableTabs copy];
    for (SXBrowserTab *tab in tabs) {
      [tab closeTab];
    }
  }

  // Shut down extension popups, popout windows, and hidden admin loader browsers.
  SXQuitLog("tabs closing requested");
  [[SXExtensionManager sharedManager] shutdown];
  SXQuitLog("extension manager shut down");

  // Release any off-the-record CefRequestContext before CefShutdown so CEF never hits
  // a live-object DCHECK on exit.
  _incognitoRequestContext = nullptr;

  // Pump the CEF message loop + NSRunLoop until EVERY tracked CefBrowser has completed OnBeforeClose (exits as
  // soon as liveBrowserCount reaches 0). The ceiling was 2.5 s: a busy page (e.g. Reddit) can take longer than
  // that to acknowledge a forced close, and the app sat in this loop for the whole ceiling on every quit. 1 s is
  // ample for normal pages; past it CefShutdown is skipped below exactly as before.
  for (int i = 0; i < 100 && (self.mutableTabs.count > 0 || [self liveBrowserCount] > 0); ++i) {
    CefDoMessageLoopWork();
    [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                             beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
  }

  SXQuitLog([[NSString stringWithFormat:@"browsers closed wait done (live=%ld tabs=%lu)", (long)[self liveBrowserCount],
                                         (unsigned long)self.mutableTabs.count] UTF8String]);
  for (SXBrowserTab *t in [self.mutableTabs copy]) {
    SXQuitLog([[NSString stringWithFormat:@"  still open: %@", t.currentURL.absoluteString ?: @"(nil)"] UTF8String]);
  }
  // Drain a few extra iterations so deferred UI-thread browser teardown tasks complete cleanly.
  for (int i = 0; i < 5; ++i) {
    CefDoMessageLoopWork();
    [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                             beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
  }

  [self.mutableTabs removeAllObjects];
  self.initialized = NO;
  _contextInitialized = NO;
  _startupExtensionsReady = NO;

  // Only invoke CefShutdown() when every CefBrowser has cleanly reached OnBeforeClose;
  // calling CefShutdown() with a wedged browser still alive triggers a fatal CEF SIGTRAP.
  if ([self liveBrowserCount] <= 0) {
    SXQuitLog("CefShutdown begin");
    CefShutdown();
    SXQuitLog("CefShutdown end");
    _app = nullptr;
    if (_cefLoaded) {
      cef_unload_library();
      _cefLoaded = NO;
    }
  } else {
    fprintf(stderr, "[BrowserCore] Skipping CefShutdown with %ld live browser(s) remaining after timeout\n",
            (long)[self liveBrowserCount]);
    fflush(stderr);
    _app = nullptr;
  }
}

@end
