#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <Security/Security.h>
#import <CommonCrypto/CommonDigest.h>
#import <objc/runtime.h>
#include <algorithm>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <cmath>
#include <cstdlib>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <vector>
#include "cef_surface_mac.hpp"
#include "web_engine.hpp"
#include "renderer.hpp"
#include "include/cef_application_mac.h"
#include "include/cef_input_event_utils.h"

@interface SXNativeTabContainerView : NSView
@property (nonatomic, assign) int cefWidthPt;
@property (nonatomic, assign) int cefHeightPt;
@property (nonatomic, assign) BOOL hostedInFullscreen;
@property (nonatomic, assign) BOOL requestingFullscreenFocus;
@end

@implementation SXNativeTabContainerView
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.masksToBounds = YES;
        _cefWidthPt = std::max(1, (int)std::lround(frameRect.size.width));
        _cefHeightPt = std::max(1, (int)std::lround(frameRect.size.height));
    }
    return self;
}
- (BOOL)isFlipped { return YES; }
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (void)syncChildSubviews {
    const NSRect b = self.bounds;
    if (b.size.width < 1.0 || b.size.height < 1.0) return;
    for (NSView* sub in self.subviews) {
        sub.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        if (!NSEqualRects(sub.frame, b)) sub.frame = b;
        if (sub.isHidden) sub.hidden = NO;
        if (sub.alphaValue < 1.0) sub.alphaValue = 1.0;
        if (sub.layer && sub.layer.isHidden) sub.layer.hidden = NO;
    }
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

@interface SXNativeWebUnderlayView : NSView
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
        // Keep GlassMetalView / SXFullscreenLiveWebView as AppKit's firstResponder
        // so toolbar editing, custom shortcuts, and gesture routing stay unified.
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
    NSURL* infoPlistURL = [contentsURL URLByAppendingPathComponent:@"Info.plist"];

    if (!runSigningTool(@[@"--verify", @"--strict", bundlePath])) return;
    bool changed = false;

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

    // 2. Write SafariAppIcon.icns when stock Safari icon is selected (distinct filename defeats IconServices cache).
    NSString* desiredIconFile = stockIcon ? @"SafariAppIcon" : @"AppIcon";
    if (stockIcon && stockICNS.length > 0) {
        NSData* existingICNS = [NSData dataWithContentsOfURL:stockIconURL];
        if (!existingICNS || ![existingICNS isEqual:stockICNS]) {
            if ([stockICNS writeToURL:stockIconURL atomically:YES]) changed = true;
        }
    }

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
            NSString* curName = plist[@"CFBundleName"];
            NSString* curDisplay = plist[@"CFBundleDisplayName"];
            NSString* curDevRegion = plist[@"CFBundleDevelopmentRegion"];
            NSNumber* curLocalized = plist[@"LSHasLocalizedDisplayName"];
            NSArray* curLocs = plist[@"CFBundleLocalizations"];
            const bool hasEnLoc = [curLocs isKindOfClass:NSArray.class] && [curLocs containsObject:@"en"];
            if (![curIcon isEqualToString:desiredIconFile] ||
                ![curName isEqualToString:@"Safarium"] ||
                curDisplay != nil ||
                curDevRegion != nil ||
                !curLocalized.boolValue ||
                !hasEnLoc) {
                plist[@"CFBundleIconFile"] = desiredIconFile;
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

    if (changed) {
        char cacheBuf[PATH_MAX];
        if (confstr(_CS_DARWIN_USER_CACHE_DIR, cacheBuf, sizeof(cacheBuf)) > 0) {
            NSString* cachePath = [[NSString stringWithUTF8String:cacheBuf]
                stringByAppendingPathComponent:@"com.apple.dock.iconcache"];
            [fm removeItemAtPath:cachePath error:nil];
        }
    }

    NSImage* retainedIcon = [liveIcon retain];
    NSString* retainedName = [name retain];
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSWorkspace.sharedWorkspace noteFileSystemChanged:bundlePath];
        [NSProcessInfo processInfo].processName = retainedName;
        setRunningDisplayName(retainedName);
        if (retainedIcon) NSApp.applicationIconImage = retainedIcon;
        [NSApp.dockTile display];
        [retainedIcon release];
        [retainedName release];
    });
    runTool(@"/usr/bin/killall", @[@"Dock"]);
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

void applyMacAppAppearance(const std::string& name, bool stockIcon) {
    @autoreleasepool {
        NSString* displayName = [[NSString stringWithUTF8String:name.c_str()] retain];
        [NSProcessInfo processInfo].processName = displayName;
        if (!setRunningDisplayName(displayName))
            NSLog(@"LaunchServices could not update the running application name");
        // nil restores the signed bundle's original icon (matches Swift AppIconManager.applyCurrentPreference).
        NSImage* icon = stockIcon ? resolveStockSafariIcon() : nil;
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
                NSApp.dockTile.contentView = imageView;
            }
            imageView.image = icon;
            [NSApp.dockTile display];
        } else {
            NSApp.dockTile.contentView = nil;
            NSApp.applicationIconImage = nil;
            [NSApp.dockTile display];
        }
        // Isolated profiles can style their own running instance, but must not
        // re-sign the shared bundle or rename the user's pinned Dock tile.
        const char* profileDir = std::getenv("SAFARIUM_PROFILE_DIR");
        if (profileDir && *profileDir) {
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
    if (text.empty()) return;
    NSString* str = [NSString stringWithUTF8String:text.c_str()];
    if (!str || str.length == 0) return;
    NSWindow* win = [NSApp keyWindow] ?: [NSApp mainWindow];
    NSView* view = win.contentView;
    if (!view) return;
    NSDictionary* attrs = @{ NSFontAttributeName: [NSFont systemFontOfSize:15.0] };
    NSAttributedString* attr = [[[NSAttributedString alloc] initWithString:str attributes:attrs] autorelease];
    NSPoint pt = view.isFlipped ? NSMakePoint(x, y) : NSMakePoint(x, view.bounds.size.height - y);
    [view showDefinitionForAttributedString:attr atPoint:pt];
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

    void clearSrcCacheLocked() {
        for (auto& e : srcCache) {
            if (e.texture) { [e.texture release]; e.texture = nil; }
        }
        srcCache.clear();
    }
    ~Impl() {
        clearSrcCacheLocked();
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
                if (impl_->slots.size() < 6) impl_->slots.push_back(dst);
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
                    if (impl_->srcCache.size() >= 6) {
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
        return dst;
    }
}

std::shared_ptr<lg::NativeImageSurface> CefMacSurfacePool::decodeEncodedImageToSurface(
    const uint8_t* bytes, size_t length, bool sampleBand, CefSurfaceStats& outStats) {
    outStats = {};
    if (!bytes || length == 0) return nullptr;
    @autoreleasepool {
        id<MTLDevice> dev = (__bridge id<MTLDevice>)lg::sharedMetalDeviceHandle();
        bool onRendererQueue = (dev != nil);
        if (!dev) dev = [MTLCreateSystemDefaultDevice() autorelease];
        if (!dev) return nullptr;

        CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, bytes, static_cast<CFIndex>(length), kCFAllocatorNull);
        if (!data) return nullptr;
        CGImageSourceRef src = CGImageSourceCreateWithData(data, nullptr);
        CFRelease(data);
        if (!src) return nullptr;
        CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, nullptr);
        CFRelease(src);
        if (!img) return nullptr;

        const int sw = static_cast<int>(CGImageGetWidth(img));
        const int sh = static_cast<int>(CGImageGetHeight(img));
        if (sw <= 0 || sh <= 0) {
            CGImageRelease(img);
            return nullptr;
        }
        const size_t bpr = ((size_t(sw) * 4u) + 63u) & ~size_t(63u);
        std::shared_ptr<MacIOSurfaceFrame> dst;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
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
                    CGImageRelease(img);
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
                    CGImageRelease(img);
                    return nullptr;
                }
                dst = std::make_shared<MacIOSurfaceFrame>(owned, dstTex, sw, sh, bpr, onRendererQueue);
                [dstTex release];
                CFRelease(owned);
                if (impl_->slots.size() < 6) impl_->slots.push_back(dst);
            }
        }

        if (IOSurfaceLock(dst->surface, 0, nullptr) != kIOReturnSuccess) {
            CGImageRelease(img);
            return nullptr;
        }
        void* baseAddr = IOSurfaceGetBaseAddress(dst->surface);
        const size_t surfaceBpr = IOSurfaceGetBytesPerRow(dst->surface);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
        const CGBitmapInfo bi = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                                static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
        CGContextRef ctx = CGBitmapContextCreate(baseAddr, size_t(sw), size_t(sh), 8, surfaceBpr, cs, bi);
        CGColorSpaceRelease(cs);
        if (ctx) {
            CGContextSetBlendMode(ctx, kCGBlendModeCopy);
            CGContextDrawImage(ctx, CGRectMake(0, 0, sw, sh), img);
            CGContextRelease(ctx);
        }
        CGImageRelease(img);

        outStats.width = sw;
        outStats.height = sh;
        const auto* base = static_cast<const uint8_t*>(baseAddr);
        if (base && ctx) {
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
        IOSurfaceUnlock(dst->surface, 0, nullptr);
        dst->setPendingBlit(nil, nullptr, onRendererQueue);
        return ctx ? dst : nullptr;
    }
}

bool useMacAcceleratedPaint() {
    static const bool enabled = [] {
        const char* env = std::getenv("SAFARIUM_DISABLE_ACCEL_PAINT");
        return !(env && env[0] == '1');
    }();
    return enabled;
}

static SXNativeWebUnderlayView* ensureUnderlayForWindow(NSWindow* window) {
    if (!window || !window.contentView) return nil;
    NSView* root = window.contentView;
    for (NSView* sub in root.subviews) {
        if ([sub isKindOfClass:[SXNativeWebUnderlayView class]])
            return static_cast<SXNativeWebUnderlayView*>(sub);
    }
    SXNativeWebUnderlayView* underlay = [[[SXNativeWebUnderlayView alloc] initWithFrame:root.bounds] autorelease];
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

void syncMacNativeTabChildView(uintptr_t containerHandle) {
    if (!containerHandle) return;
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    [container syncChildSubviews];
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

void resizeMacNativeTabContainer(uintptr_t containerHandle, int widthPt, int heightPt) {
    if (!containerHandle) return;
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    const int w = std::max(1, widthPt);
    const int h = std::max(1, heightPt);
    container.cefWidthPt = w;
    container.cefHeightPt = h;
    if (container.hostedInFullscreen && container.superview) {
        if (!NSEqualRects(container.frame, container.superview.bounds))
            container.frame = container.superview.bounds;
    } else {
        const NSRect cur = container.frame;
        const NSRect next = NSMakeRect(cur.origin.x, cur.origin.y, w, h);
        if (!NSEqualRects(cur, next)) container.frame = next;
    }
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
    if (container.superview != underlay) [underlay addSubview:container];
    for (NSView* sibling in underlay.subviews) {
        if (sibling != container && !sibling.isHidden) sibling.hidden = YES;
    }
    NSColor* nsBg = [NSColor colorWithSRGBRed:std::clamp(bgR, 0.f, 1.f)
                                        green:std::clamp(bgG, 0.f, 1.f)
                                         blue:std::clamp(bgB, 0.f, 1.f)
                                        alpha:1.0];
    CGColorRef cgBg = nsBg.CGColor;
    if (underlay.layer) underlay.layer.backgroundColor = cgBg;
    if (container.layer) container.layer.backgroundColor = cgBg;
    for (NSView* sub in container.subviews) {
        if (sub.layer) sub.layer.backgroundColor = cgBg;
    }
    if (!win.backgroundColor || ![win.backgroundColor isEqual:nsBg]) {
        win.backgroundColor = nsBg;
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
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        layer.sublayerTransform = transform;
        [CATransaction commit];
    }
    syncMacNativeTabChildView(containerHandle);
    if (container.isHidden) container.hidden = NO;
    if (underlay.isHidden) underlay.hidden = NO;
    return true;
}

void hideMacNativeWebUnderlay(uintptr_t hostWindowNumber) {
    if (!hostWindowNumber) return;
    NSWindow* win = [NSApp windowWithWindowNumber:static_cast<NSInteger>(hostWindowNumber)];
    if (!win || !win.contentView) return;
    for (NSView* sub in win.contentView.subviews) {
        if ([sub isKindOfClass:[SXNativeWebUnderlayView class]]) {
            if (!sub.isHidden) sub.hidden = YES;
            break;
        }
    }
}

void attachMacNativeTabContainerToFullscreenView(uintptr_t containerHandle, void* nsFullscreenView) {
    if (!containerHandle || !nsFullscreenView) return;
    SXNativeTabContainerView* container = reinterpret_cast<SXNativeTabContainerView*>(containerHandle);
    NSView* host = static_cast<NSView*>(nsFullscreenView);
    container.layer.sublayerTransform = CATransform3DIdentity;
    container.hostedInFullscreen = YES;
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

uintptr_t createMacOffscreenTestWindow(int widthPt, int heightPt) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSRect screenRect = NSScreen.mainScreen ? NSScreen.mainScreen.visibleFrame : NSMakeRect(0.0, 0.0, 1440.0, 900.0);
        NSRect rect = NSMakeRect(screenRect.origin.x + 40.0, screenRect.origin.y + 40.0,
                                 std::max(200, widthPt), std::max(200, heightPt));
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        NSWindow* win = [[NSWindow alloc] initWithContentRect:rect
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

} // namespace safarium
