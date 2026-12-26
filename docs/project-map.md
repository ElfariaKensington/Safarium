# Safarium project map

Start with the target that produced the app. The two browser shells have separate windows, event handlers, and gesture engines. Both use Chromium through CEF.

[First launch](#first-launch) · [Desktop gestures](#input-gestures-and-presentation) · [Feature index](#feature-index) · [Profiles and sessions](#profile-and-session-data) · [Platform boundaries](#platform-boundaries) · [Swift shell](#swift-macos-shell) · [Tests](#locate-and-verify-a-change)

| Target | Entry point | Build and test definitions |
| --- | --- | --- |
| C++ desktop on macOS, Windows and Linux | [main.cpp](../SafariumCPP/src/main.cpp) · [SafariumApp](../SafariumCPP/src/safarium_app.hpp) | [CMakeLists.txt](../SafariumCPP/CMakeLists.txt) · [desktop CI](../.github/workflows/build-desktop.yml) |
| Swift and AppKit on macOS | [main.swift](../SafariShell/Sources/Safarium/main.swift) · [AppDelegate.swift](../SafariShell/Sources/Safarium/AppDelegate.swift) | [Package.swift](../SafariShell/Package.swift) · [run.sh](../scripts/run.sh) · [tests](../.github/workflows/test.yml) |
| Chromium integration for Swift and shared helper code | [SafariumEngineBridge.mm](../BrowserCore/src/SafariumEngineBridge.mm) · [SXBrowserClient.mm](../BrowserCore/src/SXBrowserClient.mm) | [BrowserCore CMake](../BrowserCore/CMakeLists.txt) · [CEF setup](../scripts/build-chromium-framework.sh) |

## C++ desktop

All short filenames in this section are relative to [SafariumCPP/src](../SafariumCPP/src). Use the symbol names with Go to Definition or `rg -n`. Many methods on the same class live in different files.

1. `main.cpp` enters through `RunWinMain` on Windows and `main` elsewhere. `WebEngine::executeSubprocess` runs first. Check `initialize` and `enableMockFallback` when launch succeeds but real pages do not load.
2. `SafariumApp` owns a window. [safarium_app.hpp](../SafariumCPP/src/safarium_app.hpp) defines its state, the shared `BrowserProfile`, each `ProfileRuntime`, and per-tab `WebTabSlot`. Trace `configureNativeApplication`, `openInitialTabs`, `lg::runPlatformApp`, `closeWebTabs`, then engine shutdown.
3. [safarium_app.cpp](../SafariumCPP/src/safarium_app.cpp) routes `onInput`, advances state in `tick`, and composes `buildDrawList`. For page geometry follow `webBounds`, `resizeWebTabs`, and `drawWebView`. Check `slotId` when a callback can outlive a tab reorder.
4. [web_engine.hpp](../SafariumCPP/src/web_engine.hpp) defines `WebTab`, `WebTabCallbacks`, and `PageViewport`. Follow `ensureWebTabFor` into [web_engine_cef.cpp](../SafariumCPP/src/web_engine_cef.cpp) at `WebEngine::createTab`, `CefWebTab` for outgoing commands and `SafariumCefClient` for incoming events. Check whether the tab has a native child view or uses off-screen rendering.

### First launch

- `main.cpp` checks `BrowserSettingsStore::isNewInstallation` before constructing the profile. Only an empty or absent app support directory starts the film. [app_welcome.cpp](../SafariumCPP/src/app_welcome.cpp) saves `welcomePending` until Start Browsing or Skip. A pending setup resumes directly at the controls. An incoming URL dismisses setup in `openExternalURLs`.
- [welcome_film.cpp](../SafariumCPP/src/welcome_film.cpp) decodes the silent 60 fps intro. CMake packages [the film, background and wordmark](../SafariShell/Resources/Assets/welcome) under `Assets/welcome`. [welcome.cpp](../SafariumCPP/src/welcome.cpp) animates the wordmark into the live heading and handles clicks, Tab, arrows, Return and Escape. Reduced motion and missing media go straight to setup.
- `welcomeInput` routes import actions to the existing `openBrowserProfileImport` and `openBookmarkFileDialog` paths. Browser discovery runs when the picker opens. Confirmed imports take effect immediately. Layout, search and wallpaper remain previews until `finishWelcome` saves them. `startWallpaper` in `start_page.cpp` supplies the background.
- Test with a new, isolated `SAFARIUM_PROFILE_DIR`. Reuse that directory to verify resume and completed launches. [welcome_cases.hpp](../SafariumCPP/tests/welcome_cases.hpp) runs in SafariumTabTests and [stores.cpp](../SafariumCPP/tests/stores.cpp) covers installation detection and the pending flag. See [macOS permissions and Dock updates](macos-extension-integration.md#macos-permissions-and-dock-updates) for both shells.

### Input, gestures and presentation

Start at `SafariumApp::onInput`, then [page_gestures.cpp](../SafariumCPP/src/page_gestures.cpp) for browser routing and `configureGestures` for callbacks. Check the event phase, momentum, contact count, precise deltas, selected tab and active overlays before changing a controller.

Track three scales separately. The renderer has its own pixel scale. `SafariumApp::webDeviceScale` sets the CEF backing scale from Windows DPI or uses 2× on macOS and Linux. The page's `visualViewport.scale` changes during pinch. Compare the page's CSS coordinates with `webBounds` and `WebTabSlot::lastResizeScale` when diagnosing seams or scrolling at high zoom.

| Symptom | Follow these symbols and files | Closest tests |
| --- | --- | --- |
| Pinch, return through 1×, overshoot, tab overview | `pageMagnify` → [page_pinch.cpp](../SafariumCPP/src/page_pinch.cpp) → `CefWebTab::sendPinch`. Chromium applies in-range zoom. At 1×, inspect `PagePinchCoordinator::handle`, `overshootTick` and `PageOvershootSpring::observeViewport`. Compare the last submitted scale and the painted scale when a second gesture starts before paint. | `page_pinch_cases.hpp`, NativeGesture, NativePageMotion, LightboxPinch |
| Pixels behind the toolbar during zoom | `ToolbarGlassBacking::beginPinch` captures the pre-zoom frame. `updateAndDraw` draws it. Check the first frame after changing tabs or scale in [toolbar_glass_backing_mac.mm](../SafariumCPP/src/toolbar_glass_backing_mac.mm) on macOS and [toolbar_glass_backing.hpp](../SafariumCPP/src/toolbar_glass_backing.hpp) on Windows and Linux. | Tab, ZoomScroll |
| Background behind the toolbar stops or jumps while scrolling | For either toolbar style on macOS, follow `onViewport` → `requestBackgroundSnapshot` → `drawWebView` in [safarium_app.cpp](../SafariumCPP/src/safarium_app.cpp). The JPEG carries its request position through `CefCaptureViewport`. With refractive glass, `settledNativeGlass` hands off from the pinch snapshot once enough rows are available at the new scale. `paintedScrollDelta` aligns overlapping frames and [ToolbarRows](../SafariumCPP/src/toolbar_rows.hpp) restores the rows at the live position. Check sticky headers, offscreen video and settled magnification. | ToolbarMotion, ToolbarScroll, VideoScroll |
| Space, Shift+Space and vertical arrows | Trace `sx.space_scroll` from `SXHelperMain.mm` on macOS or `cef_render_process.cpp` on Windows and Linux. In [page_gestures.cpp](../SafariumCPP/src/page_gestures.cpp), `webGlide` and `startKeyboardScroll` enter [ElasticScrollEngine](../SafariumCPP/src/elastic_scroll.cpp). `advanceGlide` limits the delivered delta at the edge. `keyboardImpact` waits for the web viewport to reach it. | Tab, KeyboardScroll |
| Start Page toolbar brightness | In [safarium_app.cpp](../SafariumCPP/src/safarium_app.cpp), `drawBackdrop` selects the plain window material. The `sampleIsStart` branch of `buildDrawList` fades its toolbar tint as `startPageVisualScrollY` brings in the scroll edge. Check the toolbar and page separately at rest and after rebound. | LiveTab |
| Scroll, momentum, rubber band, nested scrollers | `pageScroll` checks pull to refresh first. Native child views pass ordinary wheel events and momentum to Chromium via `sendTrackpadScroll`. A diagram can cancel the wheel without moving the page. Off-screen web views, Start Page and keyboard scrolling use [elastic_scroll.cpp](../SafariumCPP/src/elastic_scroll.cpp). Trace `syncPageScroll`, `stepScroll`, `onViewport` and `onScrollOffset`. | `elastic_scroll_cases.hpp`, NativePageMotion, NestedScroll, ToolbarScroll, VideoScroll |
| Discrete wheel jumps | Start at [scroll_units.hpp](../SafariumCPP/src/scroll_units.hpp) and `pageEvent` in `SafariumApp::onInput`. X11 buttons carry 42 logical pixels per click while the page handlers expect discrete steps. Keep the precise flag intact. Check Windows `pageWheelDelta` separately. When zoomed, measure `visualViewport.pageTop` as well as the DOM wheel delta and layout scroll. | DesktopGesture, ToolbarScroll, Tab |
| Quick switch from scroll to pinch | Check `CefWebTab::sendMouseWheel` and `sendPinch` in `web_engine_cef.cpp`. On Linux, `finishWheel` ends a prior wheel sequence before pinch begins. Overlapping deltas use precise CEF pixels and end with the pinch. Test a burst of clicks while zooming back through 1× at the top of a page. Verify the same document receives each click since a renderer restart can reset the scale. macOS and Windows also have a precise path through `sendTrackpadScroll`. | DesktopGesture, NativeGesture |
| Pull to refresh | `pageScroll` → [pull_refresh.cpp](../SafariumCPP/src/pull_refresh.cpp), `inferred_wheel_pull.hpp`. Check inner scrolling, zoom, touch end, and cancellation. On macOS, also check for a second spinner in the native page. | `pull_refresh_cases.hpp`, NativeGesture, ToolbarScroll, NativeTabColor |
| Toolbar flashes the old color on a tab change | In `drawWebView`, check both the frame path and the native path waiting for a capture. [DefaultToolbarReflection::beginDocument](../SafariumCPP/src/default_toolbar_reflection.hpp) discards the old tint. The first toolbar backdrop and controls need the same page color. | NativeTabColor |
| Dark or light band during overscroll | [syncMacNativeTabContainer](../SafariumCPP/src/cef_application_mac.mm) updates the window's shared underlay and the selected tab's layer. Compare them after switching from a contrasting page. A Metal capture alone omits the layers below the transparent region. | NativeTabColor, ToolbarScroll |
| Pinch or scroll during reload | Trace `releaseNavigationCoverForInput` from the actual input to the held frame. On macOS follow `nativeReloadBoundary_`, `takeNativeReloadBoundary` and `directScroll_` in `web_engine_cef.cpp`. A finger can remain down across a reload. Check the new document receives wheel events. | NativeGesture, NativeHistory |
| Back or forward intent, progress, release | `pageSwipe` → [swipe_navigation.cpp](../SafariumCPP/src/swipe_navigation.cpp) · `horizontalIntent`, `input`, `tick`, `visuals` → `onCommitNavigation`, `stepHistory`, `stepShellHistory`. Check `canSwipeBackToClose` for a child tab. | `swipe_navigation_cases.hpp`, `trackpad_replay_cases.hpp`, NativeHistory |
| Blurry or wrong page after reopening a session | `rememberFrame` freezes a viewport. `historyTimeline` and `stacksAt` keep its visit key beside the URL. `persistedTabHistory` saves retained visits through [tab_thumbnail_cache.cpp](../SafariumCPP/src/tab_thumbnail_cache.cpp). Check `HistoryPreviewKeys` in [browsing_stores.cpp](../SafariumCPP/src/browsing_stores.cpp) and the secondary window encoder. A `.preview` belongs to one visit and exact URL. The 560 px overview card can be shared across tabs. | RestoredHistory, Store, Tab |
| Old page flashes after releasing a swipe in a restored tab | In [page_gestures.cpp](../SafariumCPP/src/page_gestures.cpp), trace `onBeginSwipe` and `onCommitNavigation`. `jumpToRestoredHistory` records the departing visit before splitting the stacks. `updateNavigationEntries` binds the held preview to its Chromium entry. Entry zero means the ID is still unknown. `revealSwipeIfReady` checks the destination paint. | RestoredHistory (cancel, commit, delayed paint, toolbar tint and repeated swipes), NativeHistory (live history) |
| Wrong preview, blur, flash, or seam | `rememberFrame`, `historyImage`, `onBeginSwipe`, `drawSwipe`, `revealSwipeIfReady`. Check the slot, history entry, device scale, clipping and first meaningful paint. Tab returns use `rememberTabPreview` and `returnPreview`. Overview images use `tab_thumbnail_cache.cpp`. | NativeGesture, NativeHistory, PageTransition, TabPreview |
| Toolbar zoom, site zoom, video zoom | `applyZoomToActiveTab`, `restoreZoomForActiveTab`, `fullscreen_zoom.cpp`. These operate separately from touch magnification. | Tab, VideoScroll |

On macOS, `PullRefreshController` draws the spinner inside the exposed gap. The custom Chromium build can independently create `SXCEFPullToRefreshOverlay`. The C++ host selects `SX_METAL_EXTENSION_HOST` in [extension_runtime_mac.mm](../SafariumCPP/src/extension_runtime_mac.mm) and calls `SXInstallExtensionPullToRefreshGuard` in `extensions::ready` after CEF loads. Test a normal tab before opening any extension popup. Popup initialization can hide a startup failure. For a fast pull, check both cancellation and momentum after releasing the gesture.

### Feature index

| Task | Start here | Then check |
| --- | --- | --- |
| New, closed, moved, or restored tabs and windows | `selectTab`, `moveTabsToWindow`, `transferTabToWindow`, `saveSession`, `restorePendingSecondaryWindows` | `application_menu.cpp`, `tab_drop_window*`, `browser_toolbar.cpp`, `browsing_stores.cpp` |
| Toolbar, address field, tab shapes, layout | `browser_toolbar.cpp`, `tab_layouts.cpp`, `separate_strip.cpp`, `vertical_rail.cpp` | `toolbar_rows*`, `toolbar_customization.cpp`, `glass_button_style.hpp`, `safarium_metrics.hpp`, `toolbar_glass_backing*` |
| Active address and inactive tab hover cards | [BrowserToolbar::drawTabPreview](../SafariumCPP/src/browser_toolbar.cpp) uses the toolbar's backdrop appearance for the glass and both text colors. On macOS follow `syncMacNativePreviewGlass` in `cef_application_mac.mm`. | TabPreview |
| Commands, shortcuts, popups, dismissal | `application_menu.cpp`, `toolbar_actions*`, `onInput` | `toolbar_menu_style.hpp`, `menu_dismissal.hpp`, `sheet_actions*`, `browser_alert*` |
| Open links in other apps, OAuth callbacks | [app_link.hpp](../SafariumCPP/src/app_link.hpp), `SafariumApp::promptForAppLink`, `WebTabCallbacks::onAppLink` | Check `OnBeforeBrowse`, `OnLoadError`, `OnBeforePopup`, `OnOpenURLFromTab` in `web_engine_cef.cpp`. For pasted links follow both `BrowserToolbar::input` and `SafariumApp::commitAddressRow`. A selected suggestion handles Return first. |
| Profiles, sessions, groups, recently closed | `profile_store.cpp`, `profiles_settings.cpp`, `setActiveProfile`, `activeRuntime` | `activeHistoryStore`, `activeTabGroupStore`, `activeClosedEntries`, `loadTabGroup`, `saveSecondaryWindowsSession` |
| History list, bookmarks, imports, favorites | `history_page.cpp`, `bookmark_sidebar.hpp`, `bookmark_import.cpp` | `browsing_stores.cpp`, `favorites_bar.cpp`, `favorite_icons.cpp`, `start_page.cpp` |
| Settings and persistent data | `browser_settings.cpp`, `settings_forms*`, `settings_ui_state.hpp` | `BrowserSettingsStore::appSupportDir`, `store_json.hpp`, `json_lite.hpp`, `utf8.hpp` |
| Cookies, Clear History, permissions | `confirmClearHistory`, `profileRequestContext`, `site_data_cef.cpp`, `site_storage.hpp` | `website_data*`, `website_settings_pane*`, `site_permission*`, `private_lock*` |
| Tracking protection and report | `privacy_engine.cpp`, `privacy_report.cpp` | [SXPrivacyEngine.mm](../BrowserCore/src/SXPrivacyEngine.mm) and request callbacks in `web_engine_cef.cpp`. Trace `refreshSummaryAsync`, `clearReport` and `SharedState::refreshLocked` for report reads and writes. |
| Video, fullscreen, Picture in Picture | `fullscreen_controller*`, `video_overlay*`, `pip_controller*` | `togglePictureInPictureForActiveTab`, `handlePipEvent`, `closePictureInPicture`, `pip_overlay*`, `pip_page_script*`, `pip_window*`, `fullscreen_*` |
| Translate and restore original | `syncTranslateControls`, `refreshTranslateAvailability`, `translateTabToLanguage`, `pumpNextTranslateBatch`, `restoreOriginalTab` | `page_translate_core.cpp` holds `pageTranslateScript`. The toolbar compares the detected language with all system preferences before offering translation. Check per-tab generation and the DOM node maps when switching languages. |
| Download permissions, blank target tabs | In [web_engine_cef.cpp](../SafariumCPP/src/web_engine_cef.cpp) trace navigation attachments through `CanDownload`, then `OnBeforeDownload` and `authorizedDownloads_`. CEF may report progress before approval. | Follow the requesting slot through `requestDownloadPermission`, `downloadPrompt`, `resolveDownloadPermission` and deferred tab cleanup in `safarium_app.cpp`. Test with `SafariumDownloadTests`. |
| Explicit downloads and filenames | `startDownload` checks permission before starting. For `is_download`, `OnBeforeResourceLoad` holds the original request while `DownloadPermissionTask` checks on the UI thread. | `SafariumDownloadNameTests` checks cancellation before network access and two different `download` names for one URL. |
| Download flight and popover | `download_flight*`, `download_dock_mac.mm`, `download_dock_target.hpp` | For the popover's context menu check `download_popover*` and `menu_dismissal.hpp`. Exercise attached and detached popovers with `SafariumMenuDismissalTests`. |
| Reader appearance and extraction | `toggleReaderMode`, `readerSurround`, `reader_mode.cpp` and [src/reader](../SafariumCPP/src/reader) | Edit `article.js` for content, `sheet.css` for layout and `sheet.js` for interaction. [Reader.cmake](../SafariumCPP/cmake/Reader.cmake) embeds these sources. Check the address field cap in `browser_toolbar.cpp`. |
| Reader summary and lifetime | [ReaderSession](../SafariumCPP/src/reader_session.cpp) follows the tab's main document. Check `open`, `watch`, `handleAction`, `close` and `resetReaderState`. | `AIFeature::Reader` uses the primary provider in `ai_provider.cpp`. [reader_cases.hpp](../SafariumCPP/tests/reader_cases.hpp) and `notify_loopback.py` exercise request, retry, cancellation and navigation with a local provider in `SafariumReaderTests`. |
| Distraction control | `finishDistractionControlForTab`, `syncDistractionControls` | `distraction_dust*`, [script generators](../SafariumCPP/cmake) |
| Extensions and described actions | `extension_settings.cpp`, `extension_import_job*`, `extension_compatibility.cpp` | `described_extension*`, `extension_runtime_mac.mm`, [macOS integration](macos-extension-integration.md) |
| Page notifications and AI | `notify_page.cpp`, `notify_plan.cpp`, `notify_panel.cpp`, `ai_workflow.cpp` | `ai_provider.cpp`, `ai_gate_integration.cpp`, `ai_gate.cpp`, `ai_gate_transport.cpp` |
| Notify Me banner and saved alerts | `showNotifyMe` and `syncNotifyBanner` in `notify_actions.cpp`, selection in `notify_banner.cpp` | [Notify Me tests](../SafariumCPP/tests/notify_live_cases.hpp) open the page menu during tab animation. Use `captureVisualTabRects` for the visible position and `tabRect` for the final layout. |

### Profile and session data

Start at `BrowserSettingsStore::appSupportDir()`. The desktop override is `SAFARIUM_PROFILE_DIR`. For a window-specific operation, follow `activeProfileId()` into `activeRuntime()` before reading a store. New windows need their profile before the toolbar or any tab is initialized.

| Scope | Storage relative to the app support directory | Read and write paths |
| --- | --- | --- |
| Shared | `settings-cpp.json`, `profiles.json`, `bookmarks-cpp.json`, `downloads-cpp.json`, `NotifyMe.json` | `BrowserSettingsStore`, `ProfileStore`, [browsing_stores.cpp](../SafariumCPP/src/browsing_stores.cpp) |
| Personal and secondary | Personal uses the root. Others use `Profiles/<id>/`. Each holds `browsing-history.json`, `suggestion-usage.json`, `distraction-control.json`, `tab-groups-cpp.json` | `ProfileStore::dataDirectoryFor`, `BrowserProfile::secondaryProfileRuntime`, `setActiveProfile`. Recently closed entries live in memory. |
| Tab and Reading List previews | Personal uses `BrowserSettingsStore::iconCacheDir()/TabThumbnails`. Others use `Profiles/<id>/Cache/TabThumbnails`. | `activeThumbnailCache`, `updateAndPersistThumbnail`, `hydrateThumbnailFromCache`, `requestReadingListPreview`. Save outgoing frames before changing the active profile. |
| Session | `session-windows-cpp.json` plus each profile's tab groups | `saveSession` saves the primary group. `saveSecondaryWindowsSession` records secondary tabs and profile IDs, plus a primary ID when required. `openInitialTabs` reads that ID before selecting the group. |
| Website data | CEF root `ProfileCPP/`, default storage under `Default/`, named contexts under `Safarium-<id>/` | `WebEngine::initialize`, `profileRequestContext`, `configureWebsiteData`, `clearWebsiteData`. Check `site_storage::schedule` and `resume` on the next launch for locked storage. |

- **Window ownership** follows `selectedGroupId_` and `windowDefault_`. Trace `captureWindowTabs`, `saveCurrentTabGroup` and `tabGroupAt` for a window switching between its own tabs and a named group. `saveForQuit` in [application_menu.cpp](../SafariumCPP/src/application_menu.cpp) saves the window list before the platform detaches it.
- **Context startup** runs through `BrowserContext::create`. `ContextPreferences::OnRequestContextInitialized` applies queued settings once CEF can accept them. Private windows share a separate in-memory context.
- **Website data after restart** depends on the CEF profile being an immediate child of the cache root with native path separators. A directory on disk alone does not show that CEF accepted it. Load the same origin in a second process. Check both the older `Local Storage` and `Session Storage` directories and SQLite files named `LocalStorage` and `SessionStorage` in [site_storage.hpp](../SafariumCPP/src/site_storage.hpp).
- **Clear History and Manage Website Data** use the browser profile selected when the respective sheet opens. The Settings window can outlive the browser that created it. Check `setClearHistorySheetOpen`, `clearHistoryProfileId_` and `confirmClearHistory` for confirmation or cancellation, and `configureWebsiteData` and `WebsiteDataSheet::open` for asynchronous cookie listings. The privacy report is shared.
- **Profile removal** starts at `SafariumApp::deleteProfile`. `ProfileStore` reserves IDs in `pendingDeletions` until `finishPendingDeletions` cleans up after CEF shutdown or on a subsequent launch. A new profile with the same display name needs a separate storage partition. `site_storage::removeTree` checks each component below the app support directory, including `Profiles` and `ProfileCPP`. Cleanup stays pending if a directory was redirected through a symbolic link.

### Platform boundaries

- **macOS** uses `cef_application_mac.mm`, `cef_surface_mac.hpp`, `toolbar_glass_backing_mac.mm`, and native `*_mac.mm` windows. [ExtensionConverter.cmake](../SafariumCPP/cmake/ExtensionConverter.cmake) builds a Swift library from selected SafariShell sources for the viewport scroller, extension conversion and popovers. Follow `web_scroller_mac.swift`, `extension_panel_mac.swift` and `extension_converter_mac.swift` across that boundary. The Swift address bar belongs to the separate shell.
- **Windows and Linux** share `cef_render_process.cpp`, `fullscreen_desktop.cpp`, `pip_window_desktop.cpp`, `devtools_window.cpp` and `tab_drop_window.cpp`. Both bundle artwork from `SafariShell/Resources`. Linux compiles no Swift. On Windows the [Swift URL bridge](windows-swift-port.md) requires `SAFARIUM_SWIFT_BRIDGE=ON` and defaults to off.
- **Windows start-up** uses CEF bootstrap executables. Check the exports and dependencies of both `Safarium.dll` and `SafariumHelper.dll` if only the parent starts. Follow `RunWinMain` in `main.cpp` and `cef_subprocess_win.cpp`, then the `SafariumCPP` and `SafariumCEFHelper` link options in CMake. The [Windows renderer smoke test](../scripts/windows-renderer-smoke.py) checks page load, wheel precision and fullscreen return.
- **Privacy Settings and private windows** use `lg::queryDeviceAuthCapabilities` while preparing controls. See `privatePreferenceCaps_` in `settings_forms.cpp` and `privateAuthCaps_` in `private_lock.cpp`. If the pane fails before drawing Manage Website Data, check the capability query separately from the CEF cookie operations. Record the compiler, OS and whether a compatibility layer was involved.
- **Outgoing app links** use `NSWorkspace` in [external_open_mac.mm](../SafariumCPP/src/external_open_mac.mm) on macOS. [app_link_desktop.cpp](../SafariumCPP/src/app_link_desktop.cpp) uses `AssocQueryStringW` and `ShellExecuteW` on Windows and GIO (`gio-2.0`) on Linux. [BrowserAlert](../SafariumCPP/src/browser_alert.hpp) asks before opening the resolved app. Compare `SXBrowserTab.promptForExternalURL` in the [Swift bridge](../BrowserCore/src/SafariumEngineBridge.mm). Server redirects can lack a user gesture. Keep the callback out of error text, saved tabs and logs. Incoming links to Safarium follow `installExternalOpenHandler` in `main.cpp`.
- **Page scripts** for media and web controls come from [SXHelperMain.mm](../BrowserCore/src/SXHelperMain.mm) via [WebElements.cmake](../SafariumCPP/cmake/WebElements.cmake). Inspect `DistractionScripts.cmake`, `FullscreenVideo.cmake`, and `NotifyPage.cmake` for other generated headers. Edit the generator inputs.
- **LiquidGlassCPP** is an independent, read-only dependency. Keep browser integration and tests in Safarium. Use the public APIs and leave dependency sources, overrides and existing patches untouched.

## Swift macOS shell

Start in [SafariWindowController.swift](../SafariShell/Sources/Safarium/UI/SafariWindowController.swift). The short filenames below are in [UI](../SafariShell/Sources/Safarium/UI) unless a directory is shown.

| Task | Entry points and related files |
| --- | --- |
| Pinch, physical release, overview | `magnifyMonitor` → `handleMagnify` → `PinchGestureCoordinator.swift`. Track `handleIndirectTouchCount`, `isWaitingForPhysicalRelease`, `didUpdatePageScale` and `TabOverviewView.swift`. |
| Scroll, residual motion, overshoot | `scrollWheelMonitor` → `ElasticScrollEngine.swift` at `handleDirectTouchEvent` and `handleMomentumEvent`. Check `syncElasticMetrics`, `dispatchSyntheticMomentumScroll`, `PullToRefreshView.swift` and `WebViewportScrollerView.swift`. |
| Back and forward | `SwipeNavigationController.swift` at `handleScrollWheel` and `handleCompositorHorizontalOverscroll` → `resolveSwipeSnapshot`, `NavigationSnapshotStore.swift`, `NavigationTransitionCoordinator.swift`. |
| Tabs, drag, restoration | `selectTab`, `closeTab`, `persistCurrentSession`, `SafariTabDragCoordinator.swift`. [AppDelegate.swift](../SafariShell/Sources/Safarium/AppDelegate.swift) owns `openWindow`, `recordClosedWindow` and `persistAllStateImmediately`. |
| Toolbar, field, suggestions | `CompactTabAddressBar.swift` at `updateActiveHoverControls`, `ToolbarGlassView.swift`, `AddressBarPopoverView.swift`, [Engine](../SafariShell/Sources/Safarium/Engine) at `CompactTabMetrics.swift` and `URLInputNormalizer.swift`. |
| Library and settings | `StartPageView.swift`, `SafariSidebarView.swift`, `HistoryPageView.swift`, `SafariSettingsWindowController.swift`, `WebsiteDataSheetController.swift`, `Engine/BrowserSettings.swift`. |

The [engine interface](../SafariShell/Sources/Safarium/Engine/BrowserEngine.swift) has Chromium and mock implementations. Follow [ChromiumBrowserEngine.swift](../SafariShell/Sources/Safarium/Engine/ChromiumBrowserEngine.swift) through the BrowserCore bridge to `SXApp.mm`, `SXBrowserClient.mm` and the helper. Swift regression tests live in [SafariumTests](../SafariShell/Tests/SafariumTests).

## Locate and verify a change

Run searches from the repository root. The first finds definitions across translation units. The second connects a live failure message or mode to the CTest launcher.

```sh
rg -n 'SafariumApp::(onInput|pageScroll|pageSwipe|pageMagnify|tick|drawSwipe|buildDrawList)\(' SafariumCPP/src
rg -n 'NativeHistoryTests|SAFARIUM_TEST_NATIVE_GESTURES|History preview' SafariumCPP/{CMakeLists.txt,tests}
```

For a separate macOS desktop build with local CEF and its wrapper available, use an unused build directory. The [desktop workflow](../.github/workflows/build-desktop.yml) gives the matching SDK, CEF and package steps for each OS. Set `SAFARIUM_CEF_ROOT` and `SAFARIUM_CEF_WRAPPER` as CMake cache variables if needed.

```sh
build=SafariumCPP/build/check
cmake -S SafariumCPP -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 -DBUILD_TESTING=ON -DSAFARIUM_TEST_CEF=ON
SAFARIUM_CI_ADHOC_SIGNING=1 cmake --build "$build"
ctest --test-dir "$build" -N
ctest --test-dir "$build" --output-on-failure -R 'TabTests|Gesture|NativePageMotion|Pinch|Scroll|NativeHistory|NativeTabColor|PageTransition|TabPreview'
```

- [tabs.cpp](../SafariumCPP/tests/tabs.cpp) includes portable gesture and UI cases. [stores.cpp](../SafariumCPP/tests/stores.cpp) exercises persistence. Also check `SafariumAIGateTests`, `SafariumNotifyTests`, and `SafariumDescribedExtensionTests`.
- On Windows and Linux configure with the platform CEF root and `-DBUILD_TESTING=ON -DSAFARIUM_TEST_CEF=ON`. Build the full project, including the helper. Run `ctest --test-dir "$build" -C Release --output-on-failure` on Windows or `xvfb-run -a ctest --test-dir "$build" --output-on-failure` on headless Linux with GLX. [desktop_cef.cpp](../SafariumCPP/tests/desktop_cef.cpp) runs `SafariumDesktopGestureTests` with replayed input on local CEF pages. It also hosts the page tool tests. On Windows [desktop_cef_win.cmake](../SafariumCPP/tests/desktop_cef_win.cmake) gives each test an empty profile directory and removes it after the sandbox process exits.
- All three desktop targets use [page_tool_cases.hpp](../SafariumCPP/tests/page_tool_cases.hpp) for `SafariumPipTests` and `SafariumTranslateTests`. `SafariumTranslatePreferenceTests` uses the HTTP fixture in `notify_loopback.py` to check the toolbar on preferred and foreign pages. The other fixtures exercise video detachment and return, local translation batches, restore and language changes. No translation service is required.
- [live_tabs.cpp](../SafariumCPP/tests/live_tabs.cpp) runs the macOS CEF fixtures. Use CTest to supply the right mode and [loopback server](../SafariumCPP/tests/notify_loopback.py). For profile changes run `ctest --test-dir "$build" -R 'Store|Profile' --output-on-failure`. Run the full suite by omitting `-R`.
- For a macOS timeout, distinguish the fixture result from the process exit. In the live test's `main`, follow `runHeadlessSession`, `closeWebTabs` and then `WebEngine::shutdown`. A process sample during the stall can show whether it has reached `CefShutdown`. Record both the last completed check and the exit status. A successful scroll trace alone cannot establish a clean shutdown.
- In [profile_window_cases.hpp](../SafariumCPP/tests/profile_window_cases.hpp), `exerciseProfileWindows` tests session, preview and window ownership without CEF. For screenshots see `--verify-settings-previews`, `--verify-menu-fade` and `--verify-described-editor` in the live test runner.
- With Python available, run `ctest --test-dir "$build" -R 'AppLink|ProfileData' --output-on-failure`. [App link tests](../SafariumCPP/tests/app_link_cases.hpp) exercise a loopback redirect, scripted navigation, Open, Cancel, address entry, subframes and saved data with a disposable handler. [Profile data tests](../SafariumCPP/tests/profile_data_cases.hpp) keep a single origin across seed, clear, verify and reopen processes. On Windows the test uses Clear History directly. Set `SAFARIUM_TEST_PROFILE_SETTINGS=1` to exercise Privacy Settings and its Windows Hello query as well.
- For the Swift shell, run `swift test --package-path SafariShell --arch arm64`. Use `--filter 'Pinch|Scroll|Swipe|NavigationSnapshot'` for a focused pass. Set `SAFARIUM_TEST_SHOTS_DIR` to isolate screenshot output. [Package.swift](../SafariShell/Package.swift) detects a local BrowserCore build at configuration time.
- For a manual app run, set `SAFARIUM_PROFILE_DIR` to an empty disposable directory. Record the OS, build, scale, native or off-screen route and test name. Check pinch in and out through 1×, both overshoots, nested scroll, momentum, and back and forward through cancellation, commit and live reveal. Recorded events and headless tests still need a physical trackpad pass to confirm feel.

### Compare macOS desktop renders

Run each build's `SafariumLiveTabTests` beside its own app bundle. Use a new output directory for each run. The executable creates a temporary profile. Keep scale, appearance and Paste availability the same for both runs.

```sh
shots=$(mktemp -d "$build/captures-XXXXXX")
mkdir "$shots/transitions" "$shots/zoom" "$shots/settings"
SAFARIUM_TEST_TRANSITIONS=1 SAFARIUM_TEST_TRANSITION_SHOTS="$shots/transitions" \
  "$build/SafariumLiveTabTests" --test-type
SAFARIUM_TEST_ZOOM_SCROLL_DIR="$shots/zoom" "$build/SafariumLiveTabTests" --test-type
"$build/SafariumLiveTabTests" --verify-settings-previews "$shots/settings"
```

For transition frames see `exercisePageTransitions`. For the 100-frame scroll check see `exerciseZoomScrollFlicker`. For pinch timing set `SAFARIUM_TEST_PINCH_PERF=1` alone with `--test-type`. Compare the unchanged build against itself first to identify timing variation in animated controls. Check native view alignment separately with `SafariumNativeHistoryTests`.
