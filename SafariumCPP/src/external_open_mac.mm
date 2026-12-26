#import <AppKit/AppKit.h>
#import <CoreServices/CoreServices.h>
#include "external_open_mac.hpp"
#include "app_link.hpp"

namespace {
// A Finder internet location is a pointer to a web page. Never follow a
// script, local path or custom scheme embedded in a downloaded shortcut.
NSURL* webURL(NSString* value) {
    if (!value.length) return nil;
    NSURL* url = [NSURL URLWithString:value];
    NSString* scheme = url.scheme.lowercaseString;
    if (!url.host.length || (![scheme isEqualToString:@"https"] && ![scheme isEqualToString:@"http"])) return nil;
    return url;
}

NSURL* browserURL(NSURL* url) {
    if (!url.isFileURL) return webURL(url.absoluteString);
    if (url.host.length && ![url.host.lowercaseString isEqualToString:@"localhost"]) return nil;
    url = url.filePathURL ?: url;
    if (![url.pathExtension.lowercaseString isEqualToString:@"webloc"]) return url;
    NSNumber* size = nil;
    if (![url getResourceValue:&size forKey:NSURLFileSizeKey error:nil] || size.unsignedLongLongValue > 1024 * 1024)
        return nil;
    NSDictionary* location = [NSDictionary dictionaryWithContentsOfURL:url error:nil];
    NSString* value = location[@"URL"];
    return [value isKindOfClass:NSString.class] ? webURL(value) : nil;
}
} // namespace

@interface SXExternalOpen : NSObject {
@public
    safarium::ExternalOpenHandler handler;
    std::vector<std::string> pending;
    bool ready;
}
@end

@implementation SXExternalOpen
- (void)deliver {
    if (!ready || pending.empty() || !handler) return;
    std::vector<std::string> batch;
    batch.swap(pending);
    handler(batch);
}

- (void)willLaunch:(NSNotification*)notification {
    // AppKit installs its document handler during application startup.
    NSAppleEventManager* events = NSAppleEventManager.sharedAppleEventManager;
    [events setEventHandler:self andSelector:@selector(openEvent:reply:)
        forEventClass:kInternetEventClass andEventID:kAEGetURL];
    [events setEventHandler:self andSelector:@selector(openEvent:reply:)
        forEventClass:kCoreEventClass andEventID:kAEOpenDocuments];
}

- (void)didLaunch:(NSNotification*)notification {
    // Let the window host finish creating the first window before navigation.
    dispatch_async(dispatch_get_main_queue(), ^{
        self->ready = true;
        [self deliver];
    });
}

- (void)openEvent:(NSAppleEventDescriptor*)event reply:(NSAppleEventDescriptor*)reply {
    NSAppleEventDescriptor* items = [event paramDescriptorForKeyword:keyDirectObject];
    if (event.eventID == kAEGetURL) {
        // Launch Services can deliver a file URL here as well as in an open-documents event.
        NSURL* target = items.stringValue.length ? [NSURL URLWithString:items.stringValue] : nil;
        if (const char* url = browserURL(target).absoluteString.UTF8String)
            pending.emplace_back(url);
    } else {
        for (NSInteger i = 1; i <= items.numberOfItems; ++i) {
            auto* item = [items descriptorAtIndex:i];
            NSURL* file = item.fileURLValue ?: [item coerceToDescriptorType:typeFileURL].fileURLValue;
            if (const char* url = browserURL(file).absoluteString.UTF8String)
                pending.emplace_back(url);
        }
    }
    [self deliver];
}
@end

namespace safarium {
static SXExternalOpen* receiver;

std::optional<AppLinkTarget> resolveAppLink(const std::string& scheme, const std::string& url) {
    NSURL* link = [NSURL URLWithString:@(url.c_str())];
    if (!link || ![link.scheme.lowercaseString isEqualToString:@(scheme.c_str())]) return {};
    NSWorkspace* workspace = NSWorkspace.sharedWorkspace;
    NSURL* app = [workspace URLForApplicationToOpenURL:link];
    if (!app || [app.URLByResolvingSymlinksInPath isEqual:NSBundle.mainBundle.bundleURL.URLByResolvingSymlinksInPath] ||
        [[NSBundle bundleWithURL:app].bundleIdentifier isEqualToString:NSBundle.mainBundle.bundleIdentifier]) return {};
    NSString* name = [NSFileManager.defaultManager displayNameAtPath:app.path];
    if (!name.length) return {};
    return AppLinkTarget{name.UTF8String, [workspace, link, app] {
        [workspace openURLs:@[link] withApplicationAtURL:app configuration:[NSWorkspaceOpenConfiguration configuration]
          completionHandler:^(NSRunningApplication*, NSError* error) {
            if (!error) return;
            dispatch_async(dispatch_get_main_queue(), ^{
                // The system error can contain the entire authorization URL.
                [NSApp presentError:[NSError errorWithDomain:error.domain code:error.code
                    userInfo:@{NSLocalizedDescriptionKey: @"The application couldn’t open the link."}]];
            });
        }];
        return true;
    }};
}

static bool handlesScheme(NSString* scheme) {
    NSURL* sample = [NSURL URLWithString:[scheme stringByAppendingString:@"://example.com/"]];
    NSURL* app = [NSWorkspace.sharedWorkspace URLForApplicationToOpenURL:sample];
    return [app.URLByResolvingSymlinksInPath.path isEqualToString:NSBundle.mainBundle.bundleURL.URLByResolvingSymlinksInPath.path];
}

bool isDefaultBrowser() {
    return handlesScheme(@"http") && handlesScheme(@"https");
}

void requestDefaultBrowser(std::function<void(std::string)> completion) {
    NSURL* app = NSBundle.mainBundle.bundleURL;
    auto finish = ^(NSError* error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            completion(error.localizedDescription.UTF8String ?: "");
        });
    };
    auto requestHTTPS = ^(NSError* error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            // macOS normally changes both schemes after one confirmation.
            if (error || handlesScheme(@"https")) finish(error);
            else [NSWorkspace.sharedWorkspace setDefaultApplicationAtURL:app
                toOpenURLsWithScheme:@"https" completionHandler:finish];
        });
    };
    if (handlesScheme(@"http")) requestHTTPS(nil);
    else [NSWorkspace.sharedWorkspace setDefaultApplicationAtURL:app
        toOpenURLsWithScheme:@"http" completionHandler:requestHTTPS];
}

std::string browserDocumentURL(const std::string& url) {
    NSURL* file = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
    return browserURL(file).absoluteString.UTF8String ?: "";
}

bool openExternalArguments(const std::vector<std::string>& args) {
    if (!receiver) return false;
    const auto before = receiver->pending.size();
    for (const auto& arg : args) {
        if (arg.empty() || arg.front() == '-') continue;
        NSString* value = [NSString stringWithUTF8String:arg.c_str()];
        if (!value.length) continue;
        NSURL* url = value.isAbsolutePath ? [NSURL fileURLWithPath:value] : [NSURL URLWithString:value];
        if (const char* target = browserURL(url).absoluteString.UTF8String)
            receiver->pending.emplace_back(target);
    }
    if (receiver->pending.size() == before) return false;
    [receiver deliver];
    return true;
}

void installExternalOpenHandler(ExternalOpenHandler handler, int argc, char** argv) {
    receiver = [SXExternalOpen new];
    receiver->handler = std::move(handler);
    [NSNotificationCenter.defaultCenter addObserver:receiver selector:@selector(didLaunch:)
        name:NSApplicationDidFinishLaunchingNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:receiver selector:@selector(willLaunch:)
        name:NSApplicationWillFinishLaunchingNotification object:nil];
    if (argc > 1) openExternalArguments({argv + 1, argv + argc});
}

void removeExternalOpenHandler() {
    NSAppleEventManager* events = NSAppleEventManager.sharedAppleEventManager;
    [events removeEventHandlerForEventClass:kInternetEventClass andEventID:kAEGetURL];
    [events removeEventHandlerForEventClass:kCoreEventClass andEventID:kAEOpenDocuments];
    [NSNotificationCenter.defaultCenter removeObserver:receiver];
    receiver->handler = {};
    receiver = nil;
}
} // namespace safarium
