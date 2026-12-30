// SXExtensionManager.h
// Manages persistent Chromium MV3 extensions (Chrome Web Store CRX3, unpacked, .crx/.zip),
// live hot-loading via Chromium 156 Extensions.loadUnpacked/uninstall, and real
// chrome-extension:// popup NSViews.

#pragma once

#import "SafariumEngineBridge.h"
#include "include/cef_browser.h"

NS_ASSUME_NONNULL_BEGIN

@interface SXExtensionManager : NSObject

+ (instancetype)sharedManager;

/// Configures persistent storage under `<profileDir>/SafariumExtensions/`.
/// Must be called before `CefInitialize` so `startupExtensionDirectories` is populated.
- (void)configureWithProfileDirectory:(NSString *)profileDirectory;

/// Returns comma-joinable absolute paths of all enabled extensions to pass via `--load-extension`.
- (NSArray<NSString *> *)startupExtensionDirectories;

/// Makes Chromium's per-extension incognito access match the registry's `allowInPrivate`. Cheap when in sync
/// (reads the prefs file only). Call after the global context is initialized.
- (void)reconcilePrivateBrowsingAccessWithRetries:(int)retries;
/// Waits briefly at startup for private-browsing reconciliation and dynamic content-script re-registration
/// (cleared on launch by `--load-extension`) before initial/restored tabs start loading, bounded by a short timeout.
/// Always invokes `completion` on the main queue.
- (void)waitForStartupExtensionsReadyWithCompletion:(void (^)(void))completion;
/// Records Chromium's session-ID counter (tab IDs are allocated from it) so service workers can find tabs that
/// `chrome.tabs.query` does not enumerate. Call on the CEF UI thread once the context is initialized.
- (void)captureSessionIDBase;

/// Shows an extension page that Chromium refused to load in a private tab (spanning-mode extension pages are
/// blocked in off-the-record profiles) over that tab. Returns NO when it does not apply (not an installed,
/// private-allowed extension's web-accessible or explicitly browser-opened page), in which case the caller shows
/// the normal error.
- (BOOL)presentBlockedExtensionPageURL:(NSURL *)url inPrivateTab:(SXBrowserTab *)tab;
/// Removes the overlay for `tab` unless it is showing `url` (nil removes it unconditionally).
- (void)dismissExtensionPageOverlayForTab:(SXBrowserTab *)tab unlessURL:(nullable NSString *)url;
/// Updates an active private extension-page overlay frame when `tab.topContentInset` changes.
- (void)updateExtensionPageOverlayInsetForTab:(SXBrowserTab *)tab;
/// Reloads an active private extension-page overlay if one is shown for `tab`.
- (BOOL)reloadExtensionPageOverlayForTab:(SXBrowserTab *)tab ignoreCache:(BOOL)ignoreCache;

/// Returns current list of installed extensions with resolved icons, localized names, and `chrome-extension://` popup URLs.
- (NSArray<SXExtensionItem *> *)installedExtensions;

/// Returns current list of installed extensions with badges resolved specifically for `tab`
/// (or global-only badges when `tab` is nil).
- (NSArray<SXExtensionItem *> *)installedExtensionsForTab:(nullable SXBrowserTab *)tab;

- (nullable SXExtensionItem *)extensionWithIDOrStoreID:(NSString *)identifier;
- (BOOL)isStoreIDInstalled:(NSString *)storeID;
- (BOOL)isStoreIDBusy:(NSString *)storeID;
- (BOOL)hasActivePasskeyExtension;

- (void)loadUnpackedExtensionAtPath:(NSString *)directoryPath
                         completion:(nullable void (^)(SXExtensionItem * _Nullable item,
                                                       NSError * _Nullable error))completion;

- (void)installExtensionFromCRXAtPath:(NSString *)crxPath
                           completion:(nullable void (^)(SXExtensionItem * _Nullable item,
                                                         NSError * _Nullable error))completion;

- (void)installExtensionFromChromeWebStoreID:(NSString *)storeID
                                  completion:(nullable void (^)(SXExtensionItem * _Nullable item,
                                                                NSError * _Nullable error))completion;

- (void)uninstallExtensionWithID:(NSString *)extensionID
                      completion:(nullable void (^)(BOOL success,
                                                    NSError * _Nullable error))completion;

- (void)setExtensionWithID:(NSString *)extensionID
                   enabled:(BOOL)enabled
                completion:(nullable void (^)(BOOL success,
                                              NSError * _Nullable error))completion;

- (void)setExtensionWithID:(NSString *)extensionID
            allowInPrivate:(BOOL)allowInPrivate
                completion:(nullable void (^)(BOOL success,
                                              NSError * _Nullable error))completion;

- (void)clearStorageForExtensionWithID:(NSString *)extensionID
                            completion:(nullable void (^)(BOOL success,
                                                          NSError * _Nullable error))completion;

- (nullable NSView *)createPopupViewForExtensionID:(NSString *)extensionID
                                             width:(CGFloat)width
                                            height:(CGFloat)height
                                        parentView:(nullable NSView *)parentView;
- (nullable NSView *)createPopupViewForExtensionID:(NSString *)extensionID
                                             width:(CGFloat)width
                                            height:(CGFloat)height
                                        parentView:(nullable NSView *)parentView
                                         isPrivate:(BOOL)isPrivate;

- (void)closePopupForExtensionID:(nullable NSString *)extensionID;
- (void)closeAllPopups;
- (void)openPopoutWindowForExtensionID:(NSString *)extensionID
                                   url:(NSURL *)url
                                 width:(CGFloat)width
                                height:(CGFloat)height
                                  left:(CGFloat)left
                                   top:(CGFloat)top;
- (void)openPopoutWindowForExtensionID:(NSString *)extensionID
                                   url:(NSURL *)url
                                 width:(CGFloat)width
                                height:(CGFloat)height
                                  left:(CGFloat)left
                                   top:(CGFloat)top
                             isPrivate:(BOOL)isPrivate;
- (void)closePopoutWindow:(NSWindow *)window;
- (void)closeAllPopoutWindows;
- (void)shutdown;

/// Registers a live CefBrowser used to execute Chromium `Extensions.loadUnpacked` / `Extensions.uninstall`.
- (void)registerActiveBrowser:(CefRefPtr<CefBrowser>)browser;
- (void)unregisterActiveBrowser:(CefRefPtr<CefBrowser>)browser;

/// Notifies the extension manager when the active visible tab changes so per-tab badges refresh immediately.
- (void)notifyActiveTabChanged;

/// Returns live `chrome.contextMenus` items registered by `extensionID`.
- (NSArray<SXExtensionContextMenuItem *> *)contextMenuItemsForExtensionID:(NSString *)extensionID;

/// Dispatches a `chrome.contextMenus.onClicked` event to `extensionID`'s service worker.
- (void)triggerContextMenuItemWithID:(NSString *)menuItemID
                      forExtensionID:(NSString *)extensionID
                             pageURL:(nullable NSURL *)pageURL;
- (void)triggerContextMenuItemWithID:(NSString *)menuItemID
                      forExtensionID:(NSString *)extensionID
                         contextInfo:(nullable NSDictionary<NSString *, id> *)contextInfo;

@end

NS_ASSUME_NONNULL_END
