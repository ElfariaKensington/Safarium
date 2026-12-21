#import "download_dock.hpp"
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <QuartzCore/QuartzCore.h>
#include <cmath>
#include <map>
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

bool dockStackContains(NSURL* folder) {
    if (!folder) return false;
    NSString* target = folder.URLByStandardizingPath.URLByResolvingSymlinksInPath.path;
    NSUserDefaults* dockDefaults = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.dock"];
    NSArray* others = [dockDefaults arrayForKey:@"persistent-others"];
    if (!others.count) {
        NSURL* dl = [NSFileManager.defaultManager URLsForDirectory:NSDownloadsDirectory inDomains:NSUserDomainMask].firstObject;
        NSString* dlPath = dl.URLByStandardizingPath.URLByResolvingSymlinksInPath.path;
        return dlPath && [dlPath isEqualToString:target];
    }
    for (id entry in others) {
        if (![entry isKindOfClass:NSDictionary.class]) continue;
        NSDictionary* td = entry[@"tile-data"];
        NSDictionary* fd = [td isKindOfClass:NSDictionary.class] ? td[@"file-data"] : nil;
        NSString* s = [fd isKindOfClass:NSDictionary.class] ? fd[@"_CFURLString"] : nil;
        if (![s isKindOfClass:NSString.class]) continue;
        NSURL* u = [NSURL URLWithString:s];
        NSString* p = u.URLByStandardizingPath.URLByResolvingSymlinksInPath.path;
        if (p && [p isEqualToString:target]) return true;
    }
    return false;
}

struct DockTarget {
    NSPoint point;
    CGFloat tileSize;
};

DockTarget dockDownloadsTarget(NSScreen* screen) {
    const NSRect full = screen.frame;
    const NSRect visible = screen.visibleFrame;
    NSUserDefaults* dockDefaults = [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.dock"];
    double rawTile = [dockDefaults doubleForKey:@"tilesize"];
    CGFloat tileSize = std::clamp<CGFloat>(rawTile > 0 ? rawTile : 48.0, 32.0, 96.0);

    if (AXIsProcessTrusted()) {
        NSRunningApplication* dockApp = [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.dock"].firstObject;
        if (dockApp) {
            AXUIElementRef axApp = AXUIElementCreateApplication(dockApp.processIdentifier);
            CFTypeRef childrenRef = nullptr;
            if (AXUIElementCopyAttributeValue(axApp, kAXChildrenAttribute, &childrenRef) == kAXErrorSuccess && childrenRef) {
                NSArray* children = (__bridge_transfer NSArray*)childrenRef;
                for (id child in children) {
                    CFTypeRef listRef = nullptr;
                    if (AXUIElementCopyAttributeValue((__bridge AXUIElementRef)child, kAXChildrenAttribute, &listRef) != kAXErrorSuccess || !listRef)
                        continue;
                    NSArray* items = (__bridge_transfer NSArray*)listRef;
                    for (id item in items) {
                        AXUIElementRef el = (__bridge AXUIElementRef)item;
                        CFTypeRef urlRef = nullptr, titleRef = nullptr;
                        AXUIElementCopyAttributeValue(el, kAXURLAttribute, &urlRef);
                        AXUIElementCopyAttributeValue(el, kAXTitleAttribute, &titleRef);
                        NSURL* u = urlRef ? (__bridge_transfer NSURL*)urlRef : nil;
                        NSString* title = titleRef ? (__bridge_transfer NSString*)titleRef : @"";
                        NSString* lowerPath = u.path.lowercaseString ?: @"";
                        NSString* lowerTitle = title.lowercaseString ?: @"";
                        if (![lowerTitle isEqualToString:@"downloads"] && ![lowerPath hasSuffix:@"/downloads"])
                            continue;
                        CFTypeRef posRef = nullptr, sizeRef = nullptr;
                        if (AXUIElementCopyAttributeValue(el, kAXPositionAttribute, &posRef) == kAXErrorSuccess &&
                            AXUIElementCopyAttributeValue(el, kAXSizeAttribute, &sizeRef) == kAXErrorSuccess &&
                            posRef && sizeRef) {
                            CGPoint cgPos = CGPointZero;
                            CGSize cgSize = CGSizeZero;
                            AXValueGetValue((AXValueRef)posRef, kAXValueTypeCGPoint, &cgPos);
                            AXValueGetValue((AXValueRef)sizeRef, kAXValueTypeCGSize, &cgSize);
                            CFRelease(posRef);
                            CFRelease(sizeRef);
                            CFRelease(axApp);
                            CGFloat primaryH = NSScreen.screens.firstObject.frame.size.height;
                            if (primaryH <= 0) primaryH = full.size.height;
                            CGFloat cocoaY = primaryH - (cgPos.y + cgSize.height * 0.5);
                            return {NSMakePoint(cgPos.x + cgSize.width * 0.5, cocoaY), std::min(cgSize.width, cgSize.height)};
                        }
                        if (posRef) CFRelease(posRef);
                        if (sizeRef) CFRelease(sizeRef);
                    }
                }
            }
            CFRelease(axApp);
        }
    }

    NSString* orientation = ([dockDefaults stringForKey:@"orientation"] ?: @"bottom").lowercaseString;
    NSArray* persistentApps = [dockDefaults arrayForKey:@"persistent-apps"] ?: @[];
    NSArray* recentApps = [dockDefaults arrayForKey:@"recent-apps"] ?: @[];
    NSArray* persistentOthers = [dockDefaults arrayForKey:@"persistent-others"] ?: @[];
    id showRecentsObj = [dockDefaults objectForKey:@"show-recents"];
    BOOL showRecents = showRecentsObj ? [showRecentsObj boolValue] : YES;

    NSInteger downloadsIdx = std::max<NSInteger>(0, (NSInteger)persistentOthers.count - 1);
    for (NSUInteger i = 0; i < persistentOthers.count; ++i) {
        NSDictionary* dict = [persistentOthers[i] isKindOfClass:NSDictionary.class] ? persistentOthers[i] : nil;
        NSDictionary* td = [dict[@"tile-data"] isKindOfClass:NSDictionary.class] ? dict[@"tile-data"] : nil;
        if (!td) continue;
        NSString* rawLabel = [td[@"file-label"] isKindOfClass:NSString.class] ? (NSString*)td[@"file-label"] : @"";
        NSString* label = rawLabel.lowercaseString;
        NSDictionary* fd = [td[@"file-data"] isKindOfClass:NSDictionary.class] ? td[@"file-data"] : nil;
        NSString* rawUrl = [fd[@"_CFURLString"] isKindOfClass:NSString.class] ? (NSString*)fd[@"_CFURLString"] : @"";
        NSString* cfurl = rawUrl.lowercaseString;
        if ([label isEqualToString:@"downloads"] || [cfurl containsString:@"/downloads"]) {
            downloadsIdx = (NSInteger)i;
            break;
        }
    }

    NSMutableSet<NSString*>* seenBundleIDs = [NSMutableSet setWithObject:@"com.apple.finder"];
    for (id a in persistentApps) {
        NSDictionary* dict = [a isKindOfClass:NSDictionary.class] ? a : nil;
        NSDictionary* td = [dict[@"tile-data"] isKindOfClass:NSDictionary.class] ? dict[@"tile-data"] : nil;
        NSString* bid = [td[@"bundle-identifier"] isKindOfClass:NSString.class] ? td[@"bundle-identifier"] : nil;
        if (bid.length) [seenBundleIDs addObject:bid];
    }
    NSInteger recentCount = 0;
    if (showRecents) {
        for (id a in recentApps) {
            NSDictionary* dict = [a isKindOfClass:NSDictionary.class] ? a : nil;
            NSDictionary* td = [dict[@"tile-data"] isKindOfClass:NSDictionary.class] ? dict[@"tile-data"] : nil;
            NSString* bid = [td[@"bundle-identifier"] isKindOfClass:NSString.class] ? td[@"bundle-identifier"] : nil;
            if (bid.length) [seenBundleIDs addObject:bid];
            ++recentCount;
        }
    }
    NSInteger extraRunning = 0;
    for (NSRunningApplication* app in NSWorkspace.sharedWorkspace.runningApplications) {
        if (app.activationPolicy != NSApplicationActivationPolicyRegular) continue;
        NSString* bid = app.bundleIdentifier;
        if (!bid.length || [seenBundleIDs containsObject:bid]) continue;
        [seenBundleIDs addObject:bid];
        ++extraRunning;
    }
    NSInteger appCount = (NSInteger)persistentApps.count + 1 + extraRunning;
    NSInteger otherCount = std::max<NSInteger>(1, (NSInteger)persistentOthers.count) + 1;
    NSInteger totalIcons = appCount + recentCount + otherCount;
    CGFloat dividerExtra = recentCount > 0 ? 50.0 : 25.0;
    CGFloat slotsFromEnd = (CGFloat)(otherCount - downloadsIdx) - 0.5;

    if ([orientation isEqualToString:@"left"] || [orientation isEqualToString:@"right"]) {
        CGFloat dockW = [orientation isEqualToString:@"left"]
            ? std::max<CGFloat>(56.0, NSMinX(visible) - NSMinX(full))
            : std::max<CGFloat>(56.0, NSMaxX(full) - NSMaxX(visible));
        CGFloat pitch = std::min(tileSize + 4.0, (full.size.height - 80.0 - dividerExtra) / std::max<NSInteger>(1, totalIcons));
        CGFloat totalH = totalIcons * pitch + dividerExtra;
        CGFloat bottomOfDock = NSMidY(full) - totalH * 0.5;
        CGFloat x = [orientation isEqualToString:@"left"] ? NSMinX(full) + dockW * 0.5 : NSMaxX(full) - dockW * 0.5;
        return {NSMakePoint(x, bottomOfDock + slotsFromEnd * pitch), tileSize};
    }
    CGFloat dockH = std::max<CGFloat>(56.0, NSMinY(visible) - NSMinY(full));
    CGFloat pitch = std::min(tileSize + 4.0, (full.size.width - 80.0 - dividerExtra) / std::max<NSInteger>(1, totalIcons));
    CGFloat totalW = totalIcons * pitch + dividerExtra;
    CGFloat rightEdgeOfDock = NSMidX(full) + totalW * 0.5;
    return {NSMakePoint(rightEdgeOfDock - slotsFromEnd * pitch, NSMinY(full) + dockH * 0.5), tileSize};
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

void animateFallbackFlight(NSRect originRect, NSWindow* hostWindow) {
    if (NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion) return;
    NSScreen* screen = hostWindow.screen ?: NSScreen.mainScreen;
    if (!screen) return;
    const DockTarget target = dockDownloadsTarget(screen);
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
    const CGPoint e = CGPointMake(target.point.x - NSMinX(frame), target.point.y - NSMinY(frame));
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

void beginDownloadDockFlight(const DownloadDockItem& item, float originXPt, float originYPt,
                             float windowHeightPt, void* nativeWindowHandle) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSWindow* win = nativeWindowHandle
            ? [NSApp windowWithWindowNumber:(NSInteger)(uintptr_t)nativeWindowHandle]
            : nil;
        if (!win) win = NSApp.keyWindow;
        if (!win) win = NSApp.mainWindow;
        if (!win) return;
        NSPoint clickInWin = (originXPt > 0 && originYPt > 0)
            ? NSMakePoint(originXPt, std::max<CGFloat>(0, windowHeightPt - originYPt))
            : NSMakePoint(win.frame.size.width * 0.5, win.frame.size.height - 140.0);
        NSPoint p = [win convertPointToScreen:clickInWin];
        NSRect originRect = NSMakeRect(p.x, p.y, kFlyCanvas, kFlyCanvas);
        state().pendingFlights[item.id] = {originRect, CFAbsoluteTimeGetCurrent(), item, win};
        pollDownloadDockFlights();
    });
}

void pollDownloadDockFlights() {
    auto& st = state();
    if (st.pendingFlights.empty()) return;
    const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    std::vector<uint32_t> done;
    std::vector<std::tuple<uint32_t, NSRect, NSWindow*, DownloadDockItem, bool>> fallback;
    for (auto& [id, flight] : st.pendingFlights) {
        NSURL* fileURL = onDiskProgressURL(flight.lastItem.fullPath, flight.startedAt);
        if (fileURL && dockStackContains(fileURL.URLByDeletingLastPathComponent)) {
            publishProgress(id, fileURL, flight.lastItem, flyCompassImage(), &flight.originRect);
            done.push_back(id);
            if (!flight.lastItem.inProgress)
                finishDownloadDockProgress(id, flight.lastItem.fullPath,
                                           flight.lastItem.complete && !flight.lastItem.canceled);
        } else if (now - flight.startedAt > 0.9 || !flight.lastItem.inProgress) {
            fallback.emplace_back(id, flight.originRect, flight.hostWindow, flight.lastItem, true);
            done.push_back(id);
        }
    }
    for (uint32_t id : done) st.pendingFlights.erase(id);
    for (auto& [id, origin, host, snap, animate] : fallback) {
        if (animate) animateFallbackFlight(origin, host);
        syncDownloadDockProgress(snap);
    }
}

void syncDownloadDockProgress(const DownloadDockItem& item) {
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

void finishDownloadDockProgress(uint32_t id, const std::string& finalPath, bool success) {
    dispatch_async(dispatch_get_main_queue(), ^{
        auto& st = state();
        auto it = st.progresses.find(id);
        if (it == st.progresses.end()) {
            if (success) postDownloadFinished(finalPath);
            return;
        }
        NSProgress* p = it->second;
        st.progresses.erase(it);
        p.cancellationHandler = nil;
        if (success && p.totalUnitCount > 0) p.completedUnitCount = p.totalUnitCount;
        std::string copyPath = finalPath;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [p unpublish];
            if (success) postDownloadFinished(copyPath);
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
