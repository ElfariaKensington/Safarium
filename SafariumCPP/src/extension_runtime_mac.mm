// The Swift shell and the Metal shell use the same extension engine. Keep the
// CEF instance and message pump owned by the host, never load a second runtime.
#import "SXExtensionManager.h"
#import "SXInternal.h"
#import <objc/runtime.h>
#include "extension_runtime_mac.hpp"
#include <deque>
#include <filesystem>
#include <stdexcept>
#include "image.hpp"
#include "web_engine.hpp"
#include "json_lite.hpp"

static NSImage *currentSnapshot();
@interface MetalExtensionTab : NSObject
@property(nonatomic) int chromiumBrowserIdentifier;
@property(nonatomic, assign) safarium::WebTab *page;
@property(nonatomic, copy) NSURL *currentURL;
@property(nonatomic, copy) NSString *title;
@property(nonatomic) BOOL isPrivateBrowsing;
@property(nonatomic) BOOL isLoading;
@end
@implementation MetalExtensionTab
- (void)sendDevToolsMethod:(NSString *)method paramsJSON:(NSString *)params timeout:(NSTimeInterval)timeout
                completion:(void (^)(BOOL, NSString *))reply {
    safarium::Json arguments;
    if (!self.page || self.page->browserIdentifier() != self.chromiumBrowserIdentifier ||
        (params && !safarium::Json::parse(params.UTF8String, arguments))) { reply(NO, @""); return; }
    self.page->requestPageInfo(method.UTF8String, arguments, [reply](safarium::Json result) {
        reply(result.isObject(), @(result.dump().c_str()));
    });
}
- (void)reload {
    auto b = CefBrowserHost::GetBrowserByIdentifier(self.chromiumBrowserIdentifier);
    if (b) b->Reload();
}
- (void)captureSnapshotWithCompletion:(void (^)(NSImage *))reply {
    auto b = CefBrowserHost::GetBrowserByIdentifier(self.chromiumBrowserIdentifier);
    if (!b || self.isPrivateBrowsing) { reply(nil); return; }
    // The offscreen host supplies the actual image through its frame callback.
    reply(currentSnapshot());
}
@end

static MetalExtensionTab *current;
static uint64_t updateSequence = 1;
static std::deque<std::pair<std::string,bool>> openRequests;
static bool running;
static int liveWindows;

@interface MetalExtensionRuntime : NSObject
+ (instancetype)sharedRuntime;
- (NSArray<SXBrowserTab *> *)activeTabs;
- (SXBrowserTab *)foregroundTab;
- (BOOL)hasForegroundTabHint;
- (void)noteBrowserCreated;
- (void)noteBrowserClosed;
- (void)notifyExtensionsUpdated;
- (void)postNewTabRequestForURL:(NSURL *)url isPrivate:(BOOL)incognito;
- (void)postNewTabRequestForURL:(NSURL *)url;
- (NSString *)userAgent;
@end
@implementation MetalExtensionRuntime
+ (instancetype)sharedRuntime {
    static MetalExtensionRuntime *runtime = [MetalExtensionRuntime new];
    return runtime;
}
- (NSArray<SXBrowserTab *> *)activeTabs { return @[]; }
- (BOOL)hasForegroundTabHint { return YES; }
- (SXBrowserTab *)foregroundTab { return (SXBrowserTab *)current; }
- (void)noteBrowserCreated { ++liveWindows; }
- (void)noteBrowserClosed { --liveWindows; }
- (void)notifyExtensionsUpdated { ++updateSequence; }
- (void)postNewTabRequestForURL:(NSURL *)url isPrivate:(BOOL)incognito {
    if (running && [@[@"https", @"http", @"chrome-extension"] containsObject:url.scheme.lowercaseString])
        openRequests.emplace_back(url.absoluteString.UTF8String, incognito);
}
- (void)postNewTabRequestForURL:(NSURL *)url { [self postNewTabRequestForURL:url isPrivate:current.isPrivateBrowsing]; }
- (NSString *)userAgent { return @"Mozilla/5.0 AppleWebKit/537.36 Safari/537.36"; }
@end

// Compile the shared implementation here so the host can use its queued
// live loader directly for packages already staged by ExtensionImportJob.
#define SXEngineRuntime MetalExtensionRuntime
// PullRefreshController also owns gestures over native page children. A
// second CEF spinner can outlive a wheel sequence cancelled at the edge.
#define SX_METAL_EXTENSION_HOST 1
#include "SXExtensionManager.mm"
#undef SX_METAL_EXTENSION_HOST
#include "SXExtensionWindowClient.inc"
#undef SXEngineRuntime

@interface SXExtensionManager (MetalHost)
- (BOOL)queueCommand:(const std::string&)command forExtension:(SXExtensionItem *)item;
- (void)runOperation:(safarium::extensions::Operation)op argument:(NSString *)arg
              value:(bool)value done:(safarium::extensions::Completion)done;
@end
@implementation SXExtensionManager (MetalHost)
- (BOOL)queueCommand:(const std::string&)command forExtension:(SXExtensionItem *)item {
    NSString *path = item.installPath.stringByStandardizingPath.stringByResolvingSymlinksInPath;
    if (!path.length || !_bridgeRunning.load()) return NO;
    const auto key = SXBridgeKeyForDirectory(path);
    {
        std::lock_guard<std::mutex> lock(_bridgeMutex);
        if (!_bridgeDirByKey.count(key) || (_activeTabIncognito && !_privateExtensionDirs.count(path.UTF8String)))
            return NO;
        auto& pending = _pendingCommands[item.extensionID.UTF8String];
        // Bound the backlog if a worker has stopped responding.
        if (pending.size() >= 32) pending.pop_front();
        pending.push_back({command, std::chrono::steady_clock::now() + std::chrono::seconds(1)});
    }
    _bridgeCV.notify_all();
    return YES;
}
- (void)refreshStartupWorker:(NSString *)eid {
    _liveLoader->Reload(eid.UTF8String, [](bool ok, const std::string&) {
        if (!ok) NSLog(@"[Extensions] Startup worker refresh failed");
    });
}
- (void)runOperation:(safarium::extensions::Operation)op argument:(NSString *)arg
              value:(bool)value done:(safarium::extensions::Completion)done {
    using Op = safarium::extensions::Operation;
    auto reply = [done](bool ok, const std::string& result) { if (done) done(ok, result); };
    switch (op) {
        case Op::Load: {
            NSString *dir = arg.stringByResolvingSymlinksInPath;
            NSString *base = self.extensionsRootDir.stringByResolvingSymlinksInPath;
            if ([dir.stringByDeletingLastPathComponent isEqualToString:base])
                [self ensureServiceWorkerBridgeInDirectory:dir];
            _liveLoader->LoadUnpacked(arg.UTF8String, [self, dir, reply](bool ok, const std::string& result) {
                if (ok) {
                    NSString *eid = @(result.c_str());
                    [self.nativelyLoadedIDs addObject:eid];
                    [self injectManifestContentScriptsForExtensionID:eid directory:dir];
                }
                reply(ok, result);
            });
            break;
        }
        case Op::Enable: {
            NSString *path = [self registryEntryForID:arg][@"path"];
            if (value && path && ![self.nativelyLoadedIDs containsObject:arg]) {
                [self runOperation:Op::Load argument:path value:true done:reply];
                break;
            }
            _liveLoader->SetEnabled(arg.UTF8String, value, [self, arg, path, value, reply](bool ok, const std::string& result) {
                if (ok && !value) [self removeInjectedCSSForExtensionID:arg];
                if (ok && value && path) [self injectManifestContentScriptsForExtensionID:arg directory:path];
                reply(ok, result);
            });
            break;
        }
        case Op::PrivateAccess: _liveLoader->SetIncognitoAccess(arg.UTF8String, value, reply); break;
        case Op::Uninstall: {
            // A user-confirmed managed package can be disabled and removed from
            // disk like BrowserCore's described packages. Never delete a source.
            auto finish = [self, arg, reply](bool ok, const std::string& result) {
                if (ok) {
                    [self removeInjectedCSSForExtensionID:arg];
                    [self.nativelyLoadedIDs removeObject:arg];
                }
                reply(ok, result);
            };
            _liveLoader->Uninstall(arg.UTF8String, finish);
            break;
        }
        case Op::Details:
            _liveLoader->ExtensionDetails(arg.UTF8String, reply);
            break;
        case Op::RemoveDescribed: {
            auto finish = [self, arg, reply](bool ok, const std::string& result) {
                if (ok) {
                    [self removeInjectedCSSForExtensionID:arg];
                    [self.nativelyLoadedIDs removeObject:arg];
                }
                reply(ok, result);
            };
            _liveLoader->RemoveDescribed(arg.UTF8String, finish);
            break;
        }
    }
}
@end

#define SX_EMBEDDED_BROWSER_WINDOWS 1
#include "SXNativeWindowDialogs.inc"
#undef SX_EMBEDDED_BROWSER_WINDOWS

static char errorKey;
void SXHideNativeLoadErrorOverlay(NSView *view) {
    [objc_getAssociatedObject(view, &errorKey) removeFromSuperview];
    objc_setAssociatedObject(view, &errorKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
void SXShowNativeLoadErrorOverlay(NSView *view, NSInteger, NSString *error, NSURL *) {
    if (!view) return;
    SXHideNativeLoadErrorOverlay(view);
    auto label = [NSTextField wrappingLabelWithString:error.length ? error : @"Unable to open this extension."];
    label.frame = view.bounds;
    label.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    label.drawsBackground = YES;
    label.backgroundColor = NSColor.windowBackgroundColor;
    [view addSubview:label];
    objc_setAssociatedObject(view, &errorKey, label, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
void SXEraseChromiumErrorPageInFrame(CefRefPtr<CefFrame> frame) {
    if (frame && frame->IsValid() && frame->GetURL().ToString().starts_with("chrome-error:"))
        frame->ExecuteJavaScript("document.documentElement.replaceChildren()", frame->GetURL(), 0);
}

static lg::Image snapshot;
static NSImage *currentSnapshot() {
    if (!snapshot) return nil;
    auto bytes = snapshot.pixels();
    if (bytes.size() < size_t(snapshot.width()) * snapshot.height() * 4) return nil;
    auto bitmap = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nil pixelsWide:snapshot.width()
        pixelsHigh:snapshot.height() bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:snapshot.width()*4 bitsPerPixel:32];
    if (!bitmap.bitmapData) return nil;
    memcpy(bitmap.bitmapData, bytes.data(), size_t(bitmap.bytesPerRow) * bitmap.pixelsHigh);
    NSImage *image = [[NSImage alloc] initWithSize:bitmap.size];
    [image addRepresentation:bitmap];
    return image;
}

namespace safarium::extensions {
// Use the same CRX parser, ditto/unzip fallback and nested-package handling as
// the Swift shell. ExtensionImportJob still owns conversion and rollback.
std::string unpackLocalArchive(const std::vector<uint8_t>& bytes, const std::string& destination,
                               std::vector<uint8_t>& key, void (*validate)(const uint8_t*, size_t)) {
    @autoreleasepool {
        NSData* raw = [NSData dataWithBytesNoCopy:const_cast<uint8_t*>(bytes.data()) length:bytes.size() freeWhenDone:NO];
        NSError* error = nil;
        NSData* publicKey = nil;
        NSData* zip = SXExtractZipFromCRXData(raw, nil, &publicKey, &error);
        auto validatePayload = ^(NSData* payload) {
            validate(static_cast<const uint8_t*>(payload.bytes), payload.length);
        };
        auto validateTree = ^(NSString* root) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(root.fileSystemRepresentation))
                if (entry.is_symlink()) throw std::runtime_error("Extension archives cannot contain symbolic links.");
        };
        NSData* nestedKey = nil;
        if (!zip || !SXUnpackZipDataToDirectory(zip, @(destination.c_str()), &error, validatePayload, validateTree, &nestedKey))
            throw std::runtime_error(error.localizedDescription.UTF8String ?: "Could not unpack extension archive.");
        if (!publicKey.length) publicKey = nestedKey;
        if (publicKey.length) {
            const auto* first = static_cast<const uint8_t*>(publicKey.bytes);
            key.assign(first, first + publicKey.length);
        }
        return (publicKey.length ? SXChromiumIDFromBytes(publicKey.bytes, publicKey.length)
                                 : SXChromiumIDFromBytes(zip.bytes, MIN(zip.length, (NSUInteger)4096))).UTF8String;
    }
}
static SXExtensionManager *manager() { return [SXExtensionManager sharedManager]; }
static std::vector<Shortcut> activeShortcuts;
const std::vector<Shortcut>& shortcuts() { return activeShortcuts; }

static void refreshShortcuts() {
    Json query = Json::object();
    query["shortcutIDs"] = Json::array();
    for (SXExtensionItem *item in [manager() installedExtensions]) {
        if (item.enabled && item.extensionID.length == 32)
            query["shortcutIDs"].push(item.extensionID.UTF8String);
    }
    if (query.get("shortcutIDs").aval.empty()) {
        activeShortcuts.clear();
        return;
    }
    perform(Operation::Details, Json::escape(query.dump(0), true), false, {});
}

bool sendCommand(const std::string& id, const std::string& command, bool incognito) {
    if (!running) return false;
    auto item = [manager() extensionWithIDOrStoreID:@(id.c_str())];
    if (!item.enabled || (incognito && !item.allowInPrivate)) return false;
    return [manager() queueCommand:command forExtension:item];
}

bool sidebarKeyEquivalent() {
    NSEvent *event = NSApp.currentEvent;
    if (event.type != NSEventTypeKeyDown) return false;
    const auto mask = NSEventModifierFlagCommand | NSEventModifierFlagShift |
                      NSEventModifierFlagControl | NSEventModifierFlagOption;
    return (event.modifierFlags & mask) == (NSEventModifierFlagCommand | NSEventModifierFlagShift) &&
        [event.charactersIgnoringModifiers.lowercaseString isEqualToString:@"l"];
}

bool repeatingShortcut() {
    NSEvent *event = NSApp.currentEvent;
    return event.type == NSEventTypeKeyDown && event.isARepeat;
}
extern "C" bool SafariumShowNativePanel(const void*, intptr_t, double, double, double, double,
    const char*, const char*, const char*, const char*, bool, bool,
    void* (^)(double, double, void*), void (^)(bool));
extern "C" void SafariumCloseNativePanel(const void*);

bool showPanel(const void* owner, intptr_t window, double x, double y, double w, double h,
               const std::string& identifier, bool dark, bool incognito, WebTab* page,
               std::function<void()> remove) {
    if (!running || !window) return false;
    NSString *eid = @(identifier.c_str());
    auto item = [manager() extensionWithIDOrStoreID:eid];
    if (!item.enabled || (incognito && !item.allowInPrivate)) return false;
    MetalExtensionTab *tab = current;
    if (page && tab.chromiumBrowserIdentifier == page->browserIdentifier()) tab.page = page;
    return SafariumShowNativePanel(owner, window, x, y, w, h, eid.UTF8String,
        item.name.UTF8String ?: "", item.version.UTF8String ?: "", item.popupURL.absoluteString.UTF8String,
        dark, incognito, ^void*(double width, double height, void* host) {
            NSView *view = [manager() createPopupViewForExtensionID:eid width:width height:height
                                                       parentView:(__bridge NSView*)host isPrivate:incognito];
            return (__bridge void*)view;
        }, ^(bool requestedRemoval) {
            tab.page = nullptr;
            if (!running) return;
            if (requestedRemoval) remove();
            else [manager() closePopupForExtensionID:eid];
        });
}
extern "C" bool SafariumOwnsActivePanel(const void*);
bool ownsActivePanel(const void* owner) { return SafariumOwnsActivePanel(owner); }
void closePanel(const void* owner) { SafariumCloseNativePanel(owner); }

void deliverDescribedPage(WebTab* tab, int popupID, const std::string& identifier) {
    if (!running || !tab || !current || current.isPrivateBrowsing ||
        current.chromiumBrowserIdentifier != tab->browserIdentifier()) return;
    auto item = [manager() extensionWithIDOrStoreID:@(identifier.c_str())];
    if (!item.enabled || !SXIsDescribedExtension(item.installPath)) return;
    NSString *path = [item.installPath stringByAppendingPathComponent:@"safarium-described-extension.json"];
    NSDictionary *draft = SXDescribedJSON([NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil]);
    NSDictionary *plan = [draft[@"plan"] isKindOfClass:NSDictionary.class] ? draft[@"plan"] : nil;
    NSArray *allowed = [draft[@"allowedSites"] isKindOfClass:NSArray.class] ? draft[@"allowedSites"] : @[];
    NSString *host = current.currentURL.host.lowercaseString;
    bool authorized = host.length && [allowed containsObject:host];
    NSMutableArray *effects = [NSMutableArray array];
    if (![plan[@"rules"] isKindOfClass:NSArray.class]) return;
    for (NSDictionary *rule in plan[@"rules"]) {
        if (![rule isKindOfClass:NSDictionary.class]) continue;
        if ([@[@"openGraph", @"readingTime", @"pageCitation", @"focusTimer"] containsObject:rule[@"effect"] ?: NSNull.null])
            [effects addObject:rule[@"effect"]];
    }
    if (!effects.count) return;
    NSString *request = SXDescribedJSONString(@{@"hosts":authorized ? @[host] : @[], @"effects":effects});
    auto target = [MetalExtensionTab new];
    target.chromiumBrowserIdentifier = tab->browserIdentifier();
    target.page = tab;
    std::string expected = "chrome-extension://" + identifier + "/popup.html";
    SXReadDescribedPage(authorized ? (SXBrowserTab *)target : nil, request, ^(id result) {
        if (!running) return;
        auto popup = CefBrowserHost::GetBrowserByIdentifier(popupID);
        if (!popup) return;
        auto frame = popup->GetMainFrame();
        if (!frame || !frame->IsValid() || frame->GetURL().ToString() != expected) return;
        std::string event = "window.dispatchEvent(new CustomEvent('safarium-described-page',{detail:";
        event.append(SXDescribedJSONString(result).UTF8String ?: "null").append("}));");
        frame->ExecuteJavaScript(event, expected, 0);
    });
}

static bool registryChanged;
bool takeRegistryChange() { return std::exchange(registryChanged, false); }
bool closingBrowsers() { return liveWindows > 0; }

void storeRequest(CefFrame *source, const std::string& name, const std::string& id) {
    if (!running || id.size()!=32 || id.find_first_not_of("abcdefghijklmnop")!=std::string::npos) return;
    CefRefPtr<CefFrame> frame = source;
    auto page = frame->GetURL().ToString();
    if (!page.starts_with("https://chromewebstore.google.com/detail/") &&
        !page.starts_with("https://chrome.google.com/webstore/detail/")) return;
    auto path = page.substr(0, page.find_first_of("?#"));
    if (path.ends_with('/')) path.pop_back();
    if (!path.ends_with("/" + id)) return;
    NSString *sid = @(id.c_str());
    auto reply = ^(NSError *error) {
        if (!running || !frame->IsValid() || frame->GetURL().ToString()!=page) return;
        auto message = CefProcessMessage::Create("sx.cws_state");
        auto args = message->GetArgumentList();
        args->SetString(0, sid.UTF8String);
        args->SetBool(1, [manager() isStoreIDInstalled:sid]);
        args->SetBool(2, [manager() isStoreIDBusy:sid]);
        args->SetString(3, error.localizedDescription.UTF8String ?: "");
        frame->SendProcessMessage(PID_RENDERER, message);
    };
    bool install = name == "sx.cws_install";
    if ((!install && name != "sx.cws_uninstall") || [manager() isStoreIDBusy:sid] ||
        [manager() isStoreIDInstalled:sid] == install) { reply(nil); return; }
    NSWindow *window = NSApp.keyWindow;
    if (!window || window.attachedSheet || !current || current.isPrivateBrowsing ||
        current.chromiumBrowserIdentifier != frame->GetBrowser()->GetIdentifier()) { reply(nil); return; }
    NSAlert *prompt = [NSAlert new];
    prompt.messageText = install ? @"Install this extension?" : @"Remove this extension?";
    prompt.informativeText = [NSString stringWithFormat:@"%@\n%@", current.title ?: @"", sid];
    [prompt addButtonWithTitle:@"Cancel"];
    [prompt addButtonWithTitle:install ? @"Install" : @"Remove"];
    [prompt beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
        if (!running || !frame->IsValid() || frame->GetURL().ToString()!=page) return;
        if (response != NSAlertSecondButtonReturn) { reply(nil); return; }
        if (install) {
            [manager() installExtensionFromChromeWebStoreID:sid completion:^(SXExtensionItem *item, NSError *error) {
                if (item) registryChanged = true;
                reply(error);
            }];
        } else {
            [manager() uninstallExtensionWithID:sid completion:^(BOOL ok, NSError *error) {
                if (ok) registryChanged = true;
                reply(error);
            }];
        }
    }];
}

void popout(const std::string& address, bool incognito, double width, double height, double left, double top) {
    NSURL *url = [NSURL URLWithString:@(address.c_str())];
    SXExtensionItem *item = [manager() extensionWithIDOrStoreID:url.host];
    if (!running || !item.enabled || (incognito && !item.allowInPrivate) || ![item.extensionID isEqual:url.host]) return;
    [manager() openPopoutWindowForExtensionID:item.extensionID url:url width:width height:height
                                         left:left top:top isPrivate:incognito];
}

// Renderer processes cannot read the managed registry in the browser sandbox.
static std::mutex namesLock;
static std::string names;
std::string rendererNames() {
    std::lock_guard lock(namesLock);
    return names;
}
static void refreshNames() {
    std::string result;
    for (SXExtensionItem *item in [manager() installedExtensions]) {
        if (!item.enabled || !item.name.length || item.extensionID.length != 32) continue;
        std::string label(item.name.UTF8String);
        for (auto& ch : label) if (ch == ';' || ch == '=' || (unsigned char)ch < 32) ch = ' ';
        if (result.size() + label.size() + 34 > 4096) break;
        if (!result.empty()) result.push_back(';');
        result.append(item.extensionID.lowercaseString.UTF8String).append("=").append(label);
    }
    std::lock_guard lock(namesLock);
    names = std::move(result);
}
void configure(const std::string& profile) {
    SXInstallStealthWindowBlocker();
    [manager() configureWithProfileDirectory:@(profile.c_str())];
    // C++ shares the package registry with Swift but owns a separate CEF
    // profile. Never clear either host's site-wide service worker database.
    manager().profileRootDir = @((profile + "CPP").c_str());
    refreshNames();
}
static NSArray<NSString *> *changedWorkers;
std::string startupDirectories() {
    NSMutableArray *changed = [NSMutableArray array];
    NSArray *dirs = [manager() prepareStartupDirectories:changed managedOnly:YES];
    changedWorkers = changed;
    return [dirs componentsJoinedByString:@","].UTF8String;
}
CefRefPtr<CefClient> makeWindowClient() {
    return new SXRogueChromeWindowTrapClient();
}
void ready() {
    // CEF loads dynamically, after the shared guard's constructor can run.
    // Install before the first web tab, even when no popup is ever opened.
    SXInstallExtensionPullToRefreshGuard();
    running = true;
    [manager() captureSessionIDBase];
    // Refresh only changed managed workers before the loader's queued startup sync.
    for (NSString *eid in changedWorkers) {
        if (eid.length != 32 || [eid rangeOfCharacterFromSet:
            [NSCharacterSet characterSetWithCharactersInString:@"abcdefghijklmnop"].invertedSet].location != NSNotFound) continue;
        [manager() refreshStartupWorker:eid];
    }
    changedWorkers = nil;
    __block bool prepared = false;
    [manager() waitForStartupExtensionsReadyWithCompletion:^{ prepared = true; }];
    const auto deadline = CACurrentMediaTime() + 4.0;
    while (!prepared && CACurrentMediaTime() < deadline) {
        CefDoMessageLoopWork();
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    }
    refreshShortcuts();
}
void shutdown() {
    closePanel(nullptr);
    running = false;
    current = nil;
    snapshot = {};
    openRequests.clear();
    activeShortcuts.clear();
    [manager() shutdown];
}
void perform(Operation op, const std::string& arg, bool value, Completion done) {
    if (!running) { if (done) done(false, "Extension manager unavailable."); return; }
    if (op == Operation::Details) {
        done = [callback = std::move(done)](bool ok, std::string result) {
            Json data;
            if (running && ok && Json::parse(result, data) && data.has("shortcuts")) {
                activeShortcuts.clear();
                for (const auto& row : data.get("shortcuts").aval) {
                    if (row.aval.size() != 3) continue;
                    activeShortcuts.push_back({row.aval[0].asString(), row.aval[1].asString(), row.aval[2].asString()});
                }
            }
            if (callback) callback(ok, std::move(result));
        };
    }
    [manager() runOperation:op argument:@(arg.c_str()) value:value done:std::move(done)];
}
void reloadRegistry() {
    if (running) { [manager() loadRegistryFromDisk]; refreshNames(); refreshShortcuts(); ++updateSequence; }
}
void registerBrowser(int id, bool add) {
    auto b = CefBrowserHost::GetBrowserByIdentifier(id);
    if (!running || !b) return;
    if (add) [manager() registerActiveBrowser:b];
    else [manager() unregisterActiveBrowser:b];
}
void setTab(int id, const std::string& url, const std::string& title, bool incognito, bool loading,
            const lg::Image& frame) {
    if (!running) return;
    snapshot = incognito ? lg::Image{} : frame;
    NSString *address = @(url.c_str());
    if (current && current.chromiumBrowserIdentifier == id && current.isPrivateBrowsing == incognito &&
        current.isLoading == loading && [current.currentURL.absoluteString isEqual:address] &&
        [current.title isEqual:@(title.c_str())]) return;
    if (!id && !current) return;
    current = id ? [MetalExtensionTab new] : nil;
    current.chromiumBrowserIdentifier = id;
    current.currentURL = [NSURL URLWithString:address];
    current.title = @(title.c_str());
    current.isPrivateBrowsing = incognito;
    current.isLoading = loading;
    [manager() notifyActiveTabChanged];
    ++updateSequence;
}
int resolvedTabID() { return running ? [manager() resolvedRealTabIdForTab:(SXBrowserTab *)current] : 1; }
uint64_t revision() { return updateSequence; }
std::vector<Action> actions(bool icons) {
    std::vector<Action> result;
    if (!running) return result;
    for (SXExtensionItem *item in [manager() installedExtensionsForTab:(SXBrowserTab *)current]) {
        if (!item.enabled || (current.isPrivateBrowsing && !item.allowInPrivate)) continue;
        Action a{item.extensionID.UTF8String, item.badgeText.UTF8String ?: "", {}};
        NSColor *color = [item.badgeColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
        if (color) a.badgeColor = (uint32_t(color.redComponent*255)<<16) |
                                  (uint32_t(color.greenComponent*255)<<8) | uint32_t(color.blueComponent*255);
        if (icons && item.icon) {
            auto bitmap = [[NSBitmapImageRep alloc] initWithData:item.icon.TIFFRepresentation];
            NSData *png = [bitmap representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            if (png.length) a.icon.assign((const uint8_t *)png.bytes, (const uint8_t *)png.bytes + png.length);
        }
        result.push_back(std::move(a));
    }
    return result;
}
static std::vector<MenuItem> items(NSArray<SXExtensionContextMenuItem *> *list) {
    std::vector<MenuItem> result;
    for (SXExtensionContextMenuItem *i in list) {
        std::vector<std::string> ctxs;
        for (NSString *c in i.contexts) {
            if (c.length) ctxs.emplace_back(c.UTF8String);
        }
        result.push_back({i.itemID.UTF8String ?: "", i.title.UTF8String ?: "", bool(i.enabled),
                          bool(i.checked), bool(i.separator), items(i.children), std::move(ctxs)});
    }
    return result;
}
std::vector<MenuItem> menu(const std::string& id) {
    return running ? items([manager() contextMenuItemsForExtensionID:@(id.c_str())]) : std::vector<MenuItem>{};
}
void click(const std::string& id, const std::string& item, const ClickContext& ctx) {
    if (!running) return;
    NSMutableDictionary *info = [NSMutableDictionary dictionary];
    NSString *page = ctx.pageUrl.empty() ? current.currentURL.absoluteString : @(ctx.pageUrl.c_str());
    if (page.length) info[@"pageUrl"] = page;
    if (!ctx.frameUrl.empty()) info[@"frameUrl"] = @(ctx.frameUrl.c_str());
    if (!ctx.linkUrl.empty()) info[@"linkUrl"] = @(ctx.linkUrl.c_str());
    if (!ctx.srcUrl.empty()) info[@"srcUrl"] = @(ctx.srcUrl.c_str());
    if (!ctx.mediaType.empty()) info[@"mediaType"] = @(ctx.mediaType.c_str());
    if (!ctx.selectionText.empty()) info[@"selectionText"] = @(ctx.selectionText.c_str());
    info[@"editable"] = @(ctx.editable);
    [manager() triggerContextMenuItemWithID:@(item.c_str()) forExtensionID:@(id.c_str()) contextInfo:info];
}
bool takeURL(std::string& url, bool& incognito) {
    if (openRequests.empty()) return false;
    std::tie(url, incognito) = std::move(openRequests.front());
    openRequests.pop_front();
    return true;
}
}

extern "C" bool safariumVerifyExtensionPullToRefreshGuardForTesting() {
    Class cls = objc_getClass("SXCEFPullToRefreshOverlay");
    if (!cls) return false;
    id overlay = [[cls alloc] init];
    if (!overlay) return false;

    SEL selEnsure = NSSelectorFromString(@"ensureViewAttachedTo:topInset:darkMode:");
    SEL selUpdate = NSSelectorFromString(@"updateOverscrollY:directTouch:rwhv:");
    SEL selEnded  = NSSelectorFromString(@"handleDirectTouchEndedForRwhv:");
    if (![overlay respondsToSelector:selEnsure] || ![overlay respondsToSelector:selUpdate] ||
        ![overlay respondsToSelector:selEnded]) return false;
    auto suppressed = [&](NSView *host) {
        ((void (*)(id, SEL, NSView *, double, BOOL))objc_msgSend)(overlay, selEnsure, host, 0.0, NO);
        if (SXCEFPTRSpinnerHostView(overlay) || host.subviews.count) {
            SXCEFPTRInvalidateIfNeeded(overlay);
            return false;
        }
        ((void (*)(id, SEL, double, BOOL, void *))objc_msgSend)(overlay, selUpdate, -85.0, YES, nullptr);
        ((void (*)(id, SEL, void *))objc_msgSend)(overlay, selEnded, nullptr);
        return host.subviews.count == 0 && !SXCEFPTRSpinnerHostView(overlay);
    };

    // Test the ordinary page first. Creating a popup installs the guard
    // itself, which would mask a missing call on normal browser startup.
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 360, 480)
                                                  styleMask:NSWindowStyleMaskBorderless
                                                    backing:NSBackingStoreBuffered
                                                      defer:YES];
    NSView *page = [[NSView alloc] initWithFrame:window.contentView.bounds];
    [window.contentView addSubview:page];
    if (!suppressed(page)) return false;

    NSPanel *panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 360, 480)
                                                styleMask:NSWindowStyleMaskBorderless
                                                  backing:NSBackingStoreBuffered
                                                    defer:YES];
    SXExtensionPopupView *popupHost = [[SXExtensionPopupView alloc] initWithFrame:NSMakeRect(0, 0, 360, 480)];
    NSView *fakeRwhv = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 360, 480)];
    [popupHost addSubview:fakeRwhv];
    [panel.contentView addSubview:popupHost];

    return suppressed(fakeRwhv);
}
