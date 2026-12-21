#import <AppKit/AppKit.h>
#import <Security/Security.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <string>
#include "include/cef_application_mac.h"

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

// The Dock resolves the localized bundle name when it creates the tile.
// Only update the dedicated resource in our writable, ad-hoc development app.
static bool isAdHocBrowser(NSBundle* bundle) {
    if (![bundle.bundleIdentifier isEqualToString:@"com.safarium.browser.cpp"]) return false;
    SecStaticCodeRef code = nullptr;
    if (SecStaticCodeCreateWithPath((CFURLRef)bundle.bundleURL, kSecCSDefaultFlags, &code) != errSecSuccess)
        return false;
    CFDictionaryRef info = nullptr;
    const auto status = SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info);
    CFRelease(code);
    if (status != errSecSuccess) return false;
    const auto flags = [((NSDictionary*)info)[(NSString*)kSecCodeInfoFlags] unsignedIntValue];
    CFRelease(info);
    return flags & kSecCodeSignatureAdhoc;
}

static bool runSigningTool(NSArray<NSString*>* arguments) {
    NSTask* task = [[[NSTask alloc] init] autorelease];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/codesign"];
    task.arguments = arguments;
    if (![task launchAndReturnError:nil]) return false;
    [task waitUntilExit];
    return task.terminationStatus == 0;
}

static void syncDockName(NSString* name) {
    NSBundle* bundle = NSBundle.mainBundle;
    NSURL* file = [bundle.resourceURL URLByAppendingPathComponent:@"en.lproj/InfoPlist.strings"];
    NSData* previous = [NSData dataWithContentsOfURL:file];
    if (!previous) return;
    NSString* text = [NSString stringWithFormat:@"\"CFBundleDisplayName\" = \"%@\";\n\"CFBundleName\" = \"%@\";\n", name, name];
    NSData* desired = [text dataUsingEncoding:NSUTF8StringEncoding];
    if ([desired isEqual:previous] || !isAdHocBrowser(bundle)) return;
    NSString* path = bundle.bundlePath;
    NSArray* verify = @[@"--verify", @"--strict", path];
    NSArray* sign = @[@"--force", @"--sign", @"-", @"--preserve-metadata=entitlements,flags", path];
    if (!runSigningTool(verify) || ![desired writeToURL:file atomically:YES]) return;
    if (!runSigningTool(sign) || !runSigningTool(verify)) {
        [previous writeToURL:file atomically:YES];
        if (!runSigningTool(verify)) runSigningTool(sign);
        NSLog(@"Could not apply the localized Dock name");
        return;
    }
    [NSFileManager.defaultManager setAttributes:@{NSFileModificationDate: NSDate.date} ofItemAtPath:path error:nil];
    [NSWorkspace.sharedWorkspace noteFileSystemChanged:path];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (NSApp.activationPolicy != NSApplicationActivationPolicyRegular) return;
        BOOL active = NSApp.active;
        if (![NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory]) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            if (active) [NSApp activate];
        });
    });
}

void applyMacAppAppearance(const std::string& name, bool stockIcon) {
    @autoreleasepool {
        NSString* displayName = [NSString stringWithUTF8String:name.c_str()];
        [NSProcessInfo processInfo].processName = displayName;
        if (!setRunningDisplayName(displayName))
            NSLog(@"LaunchServices could not update the running application name");
        static dispatch_queue_t queue = dispatch_queue_create("browser.dock-name", DISPATCH_QUEUE_SERIAL);
        dispatch_async(queue, ^{ @autoreleasepool { syncDockName(displayName); } });
        NSWorkspace* workspace = [NSWorkspace sharedWorkspace];
        NSURL* safari = stockIcon ? [workspace URLForApplicationWithBundleIdentifier:@"com.apple.Safari"] : nil;
        // nil restores the signed bundle's original icon.
        NSImage* icon = safari ? [workspace iconForFile:safari.path] : nil;
        icon.size = NSMakeSize(128, 128);
        NSApp.applicationIconImage = icon;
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
} // namespace safarium
