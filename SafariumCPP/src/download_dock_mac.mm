#import "download_dock.hpp"
#include "download_dock_target.hpp"
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <QuartzCore/QuartzCore.h>
#include <cmath>
#include <map>
#include <optional>
#include <vector>

namespace safarium {
namespace {

constexpr CGFloat kFlyCanvas = 96.0;

double cubicBezierEase(double t, double x1, double y1, double x2, double y2) {
    auto bx = [&](double s) {
        return 3 * s * (1 - s) * (1 - s) * x1 + 3 * s * s * (1 - s) * x2 + s * s * s;
    };
    auto by = [&](double s) {
        return 3 * s * (1 - s) * (1 - s) * y1 + 3 * s * s * (1 - s) * y2 + s * s * s;
    };
    double lo = 0.0, hi = 1.0, s = t;
    for (int i = 0; i < 48; ++i) {
        double x = bx(s);
        if (std::fabs(x - t) < 1e-7) break;
        if (x < t) lo = s; else hi = s;
        s = (lo + hi) * 0.5;
    }
    return by(s);
}

void drawFlyCompass(CGContextRef ctx) {
    const CGPoint c = CGPointMake(kFlyCanvas * 0.5, kFlyCanvas * 0.5);
    auto circle = [&](CGFloat r) {
        return CGRectMake(c.x - r, c.y - r, r * 2.0, r * 2.0);
    };

    CGContextSaveGState(ctx);
    CGContextSetShadowWithColor(ctx, CGSizeMake(0, -1), 6,
                                [NSColor colorWithWhite:0 alpha:0.30].CGColor);
    CGContextSetFillColorWithColor(ctx, NSColor.whiteColor.CGColor);
    CGContextFillEllipseInRect(ctx, circle(41.0));
    CGContextRestoreGState(ctx);

    CGContextSetFillColorWithColor(ctx, [NSColor colorWithWhite:156.0 / 255.0 alpha:1.0].CGColor);
    CGContextFillEllipseInRect(ctx, circle(36.75));

    CGContextSetStrokeColorWithColor(ctx, [NSColor colorWithWhite:1.0 alpha:0.78].CGColor);
    CGContextSetLineWidth(ctx, 1.3);
    CGContextSetLineCap(ctx, kCGLineCapButt);
    for (int k = 0; k < 48; ++k) {
        CGFloat a = (CGFloat)k * (M_PI / 24.0);
        CGContextMoveToPoint(ctx, c.x + std::cos(a) * 27.25, c.y + std::sin(a) * 27.25);
        CGContextAddLineToPoint(ctx, c.x + std::cos(a) * 33.0, c.y + std::sin(a) * 33.0);
    }
    CGContextStrokePath(ctx);

    const CGPoint axis = CGPointMake(std::cos(M_PI / 4.0), std::sin(M_PI / 4.0));
    const CGPoint perp = CGPointMake(-axis.y, axis.x);
    const CGFloat tip = 30.5, half = 4.9;
    const CGPoint ne = CGPointMake(c.x + axis.x * tip, c.y + axis.y * tip);
    const CGPoint sw = CGPointMake(c.x - axis.x * tip, c.y - axis.y * tip);
    const CGPoint sa = CGPointMake(c.x + perp.x * half, c.y + perp.y * half);
    const CGPoint sb = CGPointMake(c.x - perp.x * half, c.y - perp.y * half);

    CGContextSetFillColorWithColor(ctx, NSColor.whiteColor.CGColor);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, sa.x, sa.y);
    CGContextAddLineToPoint(ctx, ne.x, ne.y);
    CGContextAddLineToPoint(ctx, sb.x, sb.y);
    CGContextClosePath(ctx);
    CGContextFillPath(ctx);

    CGContextSetStrokeColorWithColor(ctx, NSColor.whiteColor.CGColor);
    CGContextSetLineWidth(ctx, 1.0);
    CGContextSetLineJoin(ctx, kCGLineJoinMiter);
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, sa.x, sa.y);
    CGContextAddLineToPoint(ctx, sw.x, sw.y);
    CGContextAddLineToPoint(ctx, sb.x, sb.y);
    CGContextClosePath(ctx);
    CGContextStrokePath(ctx);
}

NSImage* flyCompassImage() {
    static NSImage* image = nil;
    if (!image) {
        image = [NSImage imageWithSize:NSMakeSize(kFlyCanvas, kFlyCanvas)
                               flipped:NO
                        drawingHandler:^BOOL(NSRect) {
            CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
            if (!ctx) return NO;
            drawFlyCompass(ctx);
            return YES;
        }];
        image.accessibilityDescription = @"Download";
    }
    return image;
}

NSURL* onDiskProgressURL(const std::string& fullPath, CFAbsoluteTime sinceStart) {
    if (fullPath.empty()) return nil;
    NSString* path = [NSString stringWithUTF8String:fullPath.c_str()];
    if (!path.length) return nil;
    NSFileManager* fm = NSFileManager.defaultManager;
    for (NSString* candidate in @[[path stringByAppendingString:@".crdownload"],
                                  [path stringByAppendingString:@".download"],
                                  path]) {
        if ([fm fileExistsAtPath:candidate]) return [NSURL fileURLWithPath:candidate];
    }
    NSString* dir = path.stringByDeletingLastPathComponent;
    NSDate* startDate = [NSDate dateWithTimeIntervalSinceReferenceDate:sinceStart - 2.0];
    NSArray<NSString*>* names = [fm contentsOfDirectoryAtPath:dir error:nil];
    NSString* bestPath = nil;
    NSDate* bestDate = nil;
    for (NSString* name in names) {
        if (![name hasPrefix:@"Unconfirmed "] || ![name hasSuffix:@".crdownload"]) continue;
        NSString* cand = [dir stringByAppendingPathComponent:name];
        NSDictionary* attrs = [fm attributesOfItemAtPath:cand error:nil];
        NSDate* created = attrs[NSFileCreationDate];
        if (!created || [created compare:startDate] == NSOrderedAscending) continue;
        if (!bestDate || [created compare:bestDate] == NSOrderedDescending) {
            bestDate = created;
            bestPath = cand;
        }
    }
    return bestPath ? [NSURL fileURLWithPath:bestPath] : nil;
}

NSUInteger dockStackIndex(NSArray* others, NSURL* folder) {
    NSString* target = folder.URLByStandardizingPath.URLByResolvingSymlinksInPath.path;
    for (NSUInteger i = 0; i < others.count; ++i) {
        id entry = others[i];
        if (![entry isKindOfClass:NSDictionary.class]) continue;
        NSDictionary* td = entry[@"tile-data"];
        NSDictionary* fd = [td isKindOfClass:NSDictionary.class] ? td[@"file-data"] : nil;
        NSString* s = [fd isKindOfClass:NSDictionary.class] ? fd[@"_CFURLString"] : nil;
        if (![s isKindOfClass:NSString.class]) continue;
        NSURL* u = [NSURL URLWithString:s];
        NSString* p = u.URLByStandardizingPath.URLByResolvingSymlinksInPath.path;
        if (p && [p isEqualToString:target]) return i;
    }
    return NSNotFound;
}

bool dockStackContains(NSURL* folder) {
    NSUserDefaults* prefs = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.dock"];
    return dockStackIndex([prefs arrayForKey:@"persistent-others"], folder) != NSNotFound;
}

NSURL* downloadsFolder() {
    return [NSFileManager.defaultManager URLsForDirectory:NSDownloadsDirectory inDomains:NSUserDomainMask].firstObject;
}

// Prefer the actual tile, including when the user magnifies the Dock.
std::optional<NSPoint> accessibleDownloadsTarget(NSScreen* screen) {
    if (!AXIsProcessTrusted()) return {};
    NSRunningApplication* dock = [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.dock"].firstObject;
    if (!dock) return {};
    auto attribute = [](AXUIElementRef element, CFStringRef key) -> id {
        CFTypeRef value = nullptr;
        if (AXUIElementCopyAttributeValue(element, key, &value) != kAXErrorSuccess) return nil;
        return CFBridgingRelease(value);
    };
    AXUIElementRef app = AXUIElementCreateApplication(dock.processIdentifier);
    NSArray* lists = attribute(app, kAXChildrenAttribute);
    CFRelease(app);
    NSString* path = downloadsFolder().URLByStandardizingPath.URLByResolvingSymlinksInPath.path;
    for (id list in lists) {
        NSArray* items = attribute((__bridge AXUIElementRef)list, kAXChildrenAttribute);
        for (id item in items) {
            AXUIElementRef el = (__bridge AXUIElementRef)item;
            NSURL* url = attribute(el, kAXURLAttribute);
            if (![url isKindOfClass:NSURL.class] ||
                ![url.URLByStandardizingPath.URLByResolvingSymlinksInPath.path isEqualToString:path]) continue;
            id position = attribute(el, kAXPositionAttribute);
            id size = attribute(el, kAXSizeAttribute);
            CGPoint pt;
            CGSize bounds;
            if (!position || !size ||
                !AXValueGetValue((__bridge AXValueRef)position, kAXValueTypeCGPoint, &pt) ||
                !AXValueGetValue((__bridge AXValueRef)size, kAXValueTypeCGSize, &bounds) ||
                bounds.width <= 0 || bounds.height <= 0) continue;
            const NSPoint center = NSMakePoint(pt.x + bounds.width / 2,
                NSMaxY(NSScreen.screens.firstObject.frame) - pt.y - bounds.height / 2);
            if (NSPointInRect(center, screen.frame)) return center;
        }
    }
    return {};
}

NSPoint estimatedDownloadsTarget(NSScreen* screen) {
    // No permission prompts. Estimate the position in the Dock on the
    // window's screen when accessibility cannot locate the stack.
    NSUserDefaults* prefs = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.dock"];
    NSString* orientation = [prefs stringForKey:@"orientation"];
    const auto side = [orientation isEqualToString:@"left"] ? DownloadDockLayout::Left :
                      [orientation isEqualToString:@"right"] ? DownloadDockLayout::Right : DownloadDockLayout::Bottom;
    NSArray* apps = [prefs arrayForKey:@"persistent-apps"];
    NSArray* others = [prefs arrayForKey:@"persistent-others"];
    const bool recents = ![prefs objectForKey:@"show-recents"] || [prefs boolForKey:@"show-recents"];
    NSArray* recent = recents ? [prefs arrayForKey:@"recent-apps"] : nil;
    NSMutableSet* known = [NSMutableSet setWithObject:@"com.apple.finder"];
    for (NSArray* tiles in @[apps ?: @[], recent ?: @[]]) {
        for (id tile in tiles) {
            NSDictionary* data = [tile isKindOfClass:NSDictionary.class] ? tile[@"tile-data"] : nil;
            NSString* name = [data isKindOfClass:NSDictionary.class] ? data[@"bundle-identifier"] : nil;
            if ([name isKindOfClass:NSString.class]) [known addObject:name];
        }
    }
    NSUInteger count = apps.count + recent.count + 1; // Finder
    for (NSRunningApplication* app in NSWorkspace.sharedWorkspace.runningApplications) {
        if (app.activationPolicy == NSApplicationActivationPolicyRegular && app.bundleIdentifier &&
            ![known containsObject:app.bundleIdentifier]) {
            [known addObject:app.bundleIdentifier];
            ++count;
        }
    }
    const auto stack = dockStackIndex(others, downloadsFolder());
    const DownloadDockLayout layout{side, [prefs doubleForKey:@"tilesize"], count, recent.count > 0,
                            others.count, stack};
    auto rect = [](NSRect r) {
        return lg::Rect{float(r.origin.x), float(r.origin.y), float(r.size.width), float(r.size.height)};
    };
    const auto p = layout.target(rect(screen.frame), rect(screen.visibleFrame));
    return NSMakePoint(p.x, p.y);
}

void postDownloadFinished(const std::string& finalPath) {
    if (finalPath.empty()) return;
    NSString* p = [NSString stringWithUTF8String:finalPath.c_str()];
    if (!p.length || ![NSFileManager.defaultManager fileExistsAtPath:p]) return;
    [NSDistributedNotificationCenter.defaultCenter
        postNotificationName:@"com.apple.DownloadFileFinished"
                      object:p
                    userInfo:nil
          deliverImmediately:YES];
}

struct PendingFlight {
    NSRect originRect;
    CFAbsoluteTime startedAt;
    DownloadDockItem lastItem;
    __weak NSWindow* hostWindow;
};

struct DockState {
    std::map<uint32_t, NSProgress*> progresses;
    std::map<uint32_t, PendingFlight> pendingFlights;
    NSMutableArray<NSWindow*>* flyOverlays = nil;
    std::function<void(uint32_t)> onCancel;
};

DockState& state() {
    static DockState s;
    if (!s.flyOverlays) s.flyOverlays = [NSMutableArray array];
    return s;
}

void animateFallbackFlight(const PendingFlight& flight) {
    NSWindow* hostWindow = flight.hostWindow;
    if (!hostWindow.isVisible) return;
    const NSRect originRect = flight.originRect;
    if (NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion) return;
    NSScreen* screen = hostWindow.screen ?: NSScreen.mainScreen;
    if (!screen) return;
    auto point = accessibleDownloadsTarget(screen);
    const auto target = point ? *point : estimatedDownloadsTarget(screen);
    const NSRect frame = screen.frame;
    const NSWindowLevel level = (NSWindowLevel)(CGWindowLevelForKey(kCGDockWindowLevelKey) - 1);

    NSWindow* overlay = [[NSWindow alloc] initWithContentRect:frame
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO
                                                       screen:screen];
    overlay.opaque = NO;
    overlay.backgroundColor = NSColor.clearColor;
    overlay.hasShadow = NO;
    overlay.ignoresMouseEvents = YES;
    overlay.releasedWhenClosed = NO;
    overlay.level = level;
    overlay.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorTransient |
                                 NSWindowCollectionBehaviorIgnoresCycle |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary;
    [overlay setFrame:frame display:NO];
    NSView* rootView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    rootView.wantsLayer = YES;
    overlay.contentView = rootView;

    const CGPoint s = CGPointMake(NSMidX(originRect) - NSMinX(frame), NSMidY(originRect) - NSMinY(frame));
    const CGPoint e = CGPointMake(target.x - NSMinX(frame), target.y - NSMinY(frame));
    const CGFloat dist = std::hypot(e.x - s.x, e.y - s.y);
    CGFloat rise1 = dist * 0.315;
    CGFloat rise2 = dist * 0.93;
    auto bezier = [&](CGFloat u, CGFloat r1, CGFloat r2) {
        CGPoint c1 = CGPointMake(s.x + (e.x - s.x) * 0.008, s.y + r1);
        CGPoint c2 = CGPointMake(e.x - (e.x - s.x) * 0.016, e.y + r2);
        CGFloat a = (1 - u) * (1 - u) * (1 - u);
        CGFloat b = 3 * u * (1 - u) * (1 - u);
        CGFloat c = 3 * u * u * (1 - u);
        CGFloat d = u * u * u;
        return CGPointMake(a * s.x + b * c1.x + c * c2.x + d * e.x,
                           a * s.y + b * c1.y + c * c2.y + d * e.y);
    };
    for (int i = 0; i < 24; ++i) {
        CGFloat apex = 0;
        for (int k = 0; k <= 20; ++k)
            apex = std::max(apex, bezier(k * 0.05, rise1, rise2).y);
        if (apex <= frame.size.height - 48.0) break;
        rise1 *= 0.9;
        rise2 *= 0.9;
    }

    CALayer* icon = [CALayer layer];
    icon.bounds = CGRectMake(0, 0, kFlyCanvas, kFlyCanvas);
    icon.contents = flyCompassImage();
    icon.contentsGravity = kCAGravityResizeAspect;
    icon.contentsScale = screen.backingScaleFactor;
    icon.position = e;
    icon.transform = CATransform3DMakeScale(0.46, 0.46, 1.0);
    [rootView.layer addSublayer:icon];

    constexpr int steps = 72;
    NSMutableArray* positions = [NSMutableArray arrayWithCapacity:steps + 1];
    NSMutableArray* scales = [NSMutableArray arrayWithCapacity:steps + 1];
    NSMutableArray* times = [NSMutableArray arrayWithCapacity:steps + 1];
    for (int i = 0; i <= steps; ++i) {
        double t = (double)i / (double)steps;
        CGFloat u = (CGFloat)cubicBezierEase(t, 0.425, 0.025, 0.575, 0.925);
        [positions addObject:[NSValue valueWithPoint:bezier(u, rise1, rise2)]];
        double sc = 1.0;
        if (t <= 0.36) sc = 1.0;
        else if (t >= 0.80) sc = 0.46;
        else {
            double k = (t - 0.36) / 0.44;
            sc = 1.0 - 0.54 * (k * k * (3.0 - 2.0 * k));
        }
        [scales addObject:@(sc)];
        [times addObject:@(t)];
    }
    CAKeyframeAnimation* pos = [CAKeyframeAnimation animationWithKeyPath:@"position"];
    pos.values = positions;
    pos.keyTimes = times;
    CAKeyframeAnimation* scale = [CAKeyframeAnimation animationWithKeyPath:@"transform.scale"];
    scale.values = scales;
    scale.keyTimes = times;
    CAAnimationGroup* group = [CAAnimationGroup animation];
    group.animations = @[pos, scale];
    group.duration = 0.68;
    group.fillMode = kCAFillModeForwards;
    group.removedOnCompletion = NO;

    [overlay orderFrontRegardless];
    [state().flyOverlays addObject:overlay];
    [CATransaction begin];
    [CATransaction setCompletionBlock:^{
        [overlay orderOut:nil];
        [state().flyOverlays removeObject:overlay];
    }];
    [icon addAnimation:group forKey:@"safariDownloadFly"];
    [CATransaction commit];
}

void publishProgress(uint32_t id, NSURL* fileURL, const DownloadDockItem& item,
                     NSImage* animImage, const NSRect* originRect) {
    auto& st = state();
    if (st.progresses.count(id)) return;
    NSMutableDictionary* info = [NSMutableDictionary dictionaryWithDictionary:@{
        NSProgressFileOperationKindKey: NSProgressFileOperationKindDownloading,
        NSProgressFileURLKey: fileURL
    }];
    NSProgress* p = [[NSProgress alloc] initWithParent:nil userInfo:info];
    p.kind = NSProgressKindFile;
    p.cancellable = YES;
    p.pausable = NO;
    p.totalUnitCount = item.totalBytes > 0 ? item.totalBytes : -1;
    p.completedUnitCount = std::max<int64_t>(0, item.receivedBytes);
    if (animImage && originRect) {
        [p setUserInfoObject:animImage forKey:NSProgressFileAnimationImageKey];
        [p setUserInfoObject:[NSValue valueWithRect:*originRect] forKey:NSProgressFileAnimationImageOriginalRectKey];
    }
    __weak NSProgress* weakP = p;
    p.cancellationHandler = ^{
        dispatch_async(dispatch_get_main_queue(), ^{
            auto it = state().progresses.find(id);
            if (it == state().progresses.end() || it->second != weakP) return;
            if (state().onCancel) state().onCancel(id);
        });
    };
    [p publish];
    st.progresses[id] = p;
}

} // namespace

void setDownloadDockCancelHandler(std::function<void(uint32_t)> handler) {
    state().onCancel = std::move(handler);
}

void beginDownloadDockFlight(DownloadDockItem item, float originXPt, float originYPt,
                             void* nativeWindowHandle) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow* win = nativeWindowHandle
            ? [NSApp windowWithWindowNumber:(NSInteger)(uintptr_t)nativeWindowHandle]
            : nil;
        if (!win) win = NSApp.keyWindow;
        if (!win) win = NSApp.mainWindow;
        if (!win) return;
        NSView* view = win.contentView;
        NSPoint click = (originXPt >= 0 && originYPt >= 0)
            ? NSMakePoint(originXPt, originYPt)
            : NSMakePoint(NSMidX(view.bounds), 140.0);
        if (!view.isFlipped) click.y = NSMaxY(view.bounds) - click.y;
        NSPoint p = [win convertPointToScreen:[view convertPoint:click toView:nil]];
        NSRect originRect = NSMakeRect(p.x - kFlyCanvas / 2, p.y - kFlyCanvas / 2, kFlyCanvas, kFlyCanvas);
        state().pendingFlights[item.id] = {originRect, CFAbsoluteTimeGetCurrent(), item, win};
        pollDownloadDockFlights();
    });
}

void pollDownloadDockFlights() {
    auto& st = state();
    if (st.pendingFlights.empty()) return;
    const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    std::vector<uint32_t> done;
    std::vector<PendingFlight> fallback;
    for (auto& [id, flight] : st.pendingFlights) {
        NSURL* fileURL = onDiskProgressURL(flight.lastItem.fullPath, flight.startedAt);
        NSURL* folder = fileURL.URLByDeletingLastPathComponent;
        if (folder && [folder.URLByResolvingSymlinksInPath.path isEqualToString:downloadsFolder().URLByResolvingSymlinksInPath.path]
            && dockStackContains(folder)) {
            publishProgress(id, fileURL, flight.lastItem, flyCompassImage(), &flight.originRect);
            done.push_back(id);
            if (!flight.lastItem.inProgress)
                finishDownloadDockProgress(id, flight.lastItem.fullPath,
                                           flight.lastItem.complete && !flight.lastItem.canceled);
        } else if (now - flight.startedAt > 0.9 || !flight.lastItem.inProgress) {
            fallback.push_back(flight);
            done.push_back(id);
        }
    }
    for (uint32_t id : done) st.pendingFlights.erase(id);
    for (const auto& flight : fallback) {
        if (!flight.lastItem.canceled) animateFallbackFlight(flight);
        syncDownloadDockProgress(flight.lastItem);
    }
}

void syncDownloadDockProgress(DownloadDockItem item) {
    dispatch_async(dispatch_get_main_queue(), ^{
        auto& st = state();
        auto pit = st.pendingFlights.find(item.id);
        if (pit != st.pendingFlights.end()) {
            pit->second.lastItem = item;
            pollDownloadDockFlights();
            return;
        }
        if (!st.progresses.count(item.id) && item.inProgress) {
            NSURL* fileURL = onDiskProgressURL(item.fullPath, 0);
            if (fileURL) publishProgress(item.id, fileURL, item, nil, nil);
        }
        if (item.inProgress) {
            auto it = st.progresses.find(item.id);
            if (it == st.progresses.end()) return;
            NSProgress* p = it->second;
            if (item.totalBytes > 0) p.totalUnitCount = item.totalBytes;
            p.completedUnitCount = std::max<int64_t>(0, item.receivedBytes);
            if (item.bytesPerSecond >= 1.0) {
                [p setUserInfoObject:@((NSInteger)item.bytesPerSecond) forKey:NSProgressThroughputKey];
                if (item.totalBytes > item.receivedBytes) {
                    NSTimeInterval eta = (double)(item.totalBytes - item.receivedBytes) / item.bytesPerSecond;
                    [p setUserInfoObject:@(eta) forKey:NSProgressEstimatedTimeRemainingKey];
                }
            }
        } else {
            finishDownloadDockProgress(item.id, item.fullPath, item.complete && !item.canceled);
        }
    });
}

void finishDownloadDockProgress(uint32_t id, std::string finalPath, bool success) {
    dispatch_async(dispatch_get_main_queue(), ^{
        auto& st = state();
        st.pendingFlights.erase(id);
        auto it = st.progresses.find(id);
        if (it == st.progresses.end()) {
            if (success) postDownloadFinished(finalPath);
            return;
        }
        NSProgress* p = it->second;
        st.progresses.erase(it);
        p.cancellationHandler = nil;
        if (success && p.totalUnitCount > 0) p.completedUnitCount = p.totalUnitCount;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [p unpublish];
            if (success) postDownloadFinished(finalPath);
        });
    });
}

void unpublishAllDownloadDockProgress() {
    dispatch_async(dispatch_get_main_queue(), ^{
        auto& st = state();
        for (auto& [id, p] : st.progresses) {
            p.cancellationHandler = nil;
            [p unpublish];
        }
        st.progresses.clear();
        st.pendingFlights.clear();
    });
}

} // namespace safarium
