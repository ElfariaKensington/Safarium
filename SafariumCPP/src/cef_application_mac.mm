#import <AppKit/AppKit.h>
#import <objc/runtime.h>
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
