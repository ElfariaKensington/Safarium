# macOS extension integration

## Component map

- SafariumCPP/cmake/ExtensionConverter.cmake builds SafariShell's ExtensionCompatibilityConverter.swift and JSStringLiteral.swift. The Swift entry point in extension_converter_mac.swift converts eligible packages inside a fresh per-import directory. The C++ scanner rejects unsupported packages before the job starts. Safari native messaging hosts and blocking MV2 listeners without declarative rules remain unsupported.
- SafariumCPP/src/extension_import_job.cpp stages packages, reserves destinations, rolls back failed replacements, and retains failed candidates for retry. The registry at Profile/SafariumExtensions/registry.json retains separate runtime and store IDs. The CEF data directory is ProfileCPP.
- SafariumCPP/src/extension_runtime_mac.mm compiles BrowserCore/src/SXExtensionManager.mm against the Metal host. The host supplies the active tab, browser lifecycle, menu actions, badge updates, snapshot and isolated page requests. It keeps the administrative browser off screen. Managed package removal disables the runtime entry before the host removes the package and registry entry.
- SafariumCPP/src/web_engine_cef.cpp passes popup metadata to BrowserCore/src/SXHelperMain.mm. Main-frame checks restrict popup requests to the extension origin. Store changes require confirmation on the matching store detail page. The UI blocks internal browser settings pages. Remote device inspection has no native implementation.
- SafariumCPP/src/safarium_app.cpp and browser_toolbar.cpp own icon refresh, menus and seven placement zones. Toolbar preferences are separate for regular and private windows. SafariShell and SafariumCPP compile the same UI/ExtensionPopoverController.swift. The Metal host uses extension_panel_mac.swift to anchor the Swift NSPanel to the toolbar cell and extension_runtime_mac.mm to attach the BrowserCore popup child view. The offscreen fallback has no extra header or inset. The foreground tab supplies popup metadata. Separate authentication window tracking and private snapshots are not provided by the Metal adapter.

## Reproduction

With the local CEF distribution available, run from SafariumCPP. CMake downloads and verifies LiquidGlassCPP on the first build. For offline builds, set `SAFARIUM_LIQUIDGLASS_DIR` to a clean checkout at the revision pinned in `SafariumCPP/CMakeLists.txt`.

```sh
cmake -S . -B build -DSAFARIUM_TEST_CEF=ON -DBUILD_TESTING=ON
cmake --build build --target SafariumCPP SafariumLiveTabTests SafariumStoreTests SafariumTabTests SafariumAIGateTests
ctest --test-dir build -R '^(SafariumExtensionTests|SafariumStoreTests|SafariumTabTests|SafariumAIGateTests)$' --output-on-failure
codesign --verify --strict --deep build/Safarium.app
```

The extension test uses a temporary profile and a local fixture. It exercises active-tab queries, enablement, private permissions, removal, described-extension revisions, popup dismissal and local package management. An unmanaged uninstall may require an explicit user gesture. The test verifies the error and exercises disabling in that case.

## Local verification

Build output was SafariumCPP/build/Safarium.app. The installed application and running session were left alone. Runtime probes linked the app objects with test entry points and used the bundled framework and helper. A separate test observer intercepted window ordering before presentation. The profile and popup probes use temporary profiles. They do not test a signed-in vault, live store downloads, or production macOS privacy grants.

The earlier macOS executable based on 1778b1d plus the working tree had SHA-256 bdeaf09704e635f1b0239d3b0c3e39b963237b372cfe91f67c3c66b3d597f9e0. Deep signature verification passed. All four named CTest targets passed. The Swift toolbar and converter suites passed 139 tests. The shared size cache lives in SafariShell/Sources/Safarium/UI/ExtensionPopupSizes.swift.

The converted Safari MV2 fixture injected its script, exchanged a worker message and blocked a local request both immediately and after relaunch. Removal restored the unmodified page and network request. An incomplete two-package batch retried only the failed package. Real uBlock Origin Lite and Bitwarden packages showed icons and their own panels on a loopback page. The ordering observer recorded one ordinary test window per process and no browser management window. CEF logged process scheduling warnings during the uBlock probe. The broader live suite stopped on the separate privacy report assertion about refreshing both panes after Clear Report. The independent extension test passed.

## Native popup verification

The updated executable has SHA-256 727132fc3940ff0f202c644236bddcf16e679009b12d9c4baf744341a77d73b7. Deep signature verification, all four targeted CTest groups and 139 Swift tests passed. A temporary native-window harness linked the application objects, opened each toolbar panel against the bundled helper, checked its child view, and closed it. Bitwarden reached its login form with an empty email field. The body and clip both measured 380 by 600 points. uBlock Origin Lite showed the loopback site in a 273 by 375 point body. Both used the shared 22-point corner radius. Screenshots include the caret and outer edge. The test did not sign in, change the default password manager or replace the running application.

## Native permission and selected document verification

SXNativeWindowDialogs.inc and SXExtensionWindowClient.inc are shared by SXApp.mm and extension_runtime_mac.mm. The Metal host suppresses standalone browser windows. A request without representable controls closes with an AppKit notice. SXExtensionManager prepares startup directories for both hosts. The Metal host refreshes changed managed workers through the loader and leaves the profile-wide worker database intact.

The V18 worker bridge compares the full page URL and browsing mode. A delayed initial snapshot cannot supersede a newer tab event. In the loopback comparison, a background message caused the prior bridge to return the background document for an active current-window query. The revised bridge returned the selected document and delivered the response to its main frame. Both comparisons pumped the AppKit run loop. The regression is part of SafariumExtensionTests when Python is present. Two tabs with identical full URLs remain ambiguous if the engine supplies no distinct foreground tab ID.

The local Metal executable has SHA-256 3b85b5a353135c7a7ac7e95b499c8a8ed4f374711adfbf9a3a98445bf7729abb. Deep signature verification and all four targeted CTest groups passed. The Swift host's two affected Objective-C++ units compiled. The Swift converter and toolbar suites passed 139 tests. The Swift app was not replaced or relaunched.

Test entry points linked the Metal app objects with an isolated profile. The real Bitwarden permission request displayed the full extension name and privacy scope in AppKit. Deny returned the second button response. Mock actions exercised acceptance, denial, cancellation and unreadable controls. No real permission was granted. The local package also passed a separate install, restart and removal probe before the last dialog fallback adjustment. The signed-in inline list and the complete private browsing and authentication flows remain unverified.

## Page and private access verification

The updated local Metal executable has SHA-256 aec0ebc74ca2b63ba517aa9480843b520121cb758f6ab20fa126a4e46fea8d03. Deep signature verification, the BrowserCore extension manager object build, git diff checks and all four targeted CTest groups passed. No installed app or active user process was replaced.

SXExtensionManager now checks required page patterns and the current private-access registry when sending both initial and subsequent page metadata. A declared optional permission or activeTab alone no longer counts as a permanent grant for unsolicited updates. The engine handles temporary grants. The extension settings view shows the permission summary and the private switch. The per-site editor remains specific to described extensions.

The live CTest fixture sends a dummy label to the originating main frame after comparing tab ID, URL and private mode. Its cases cover same-host tabs, the same URL in normal and private browsing, private access off, enabled and revoked, and a host outside the script match pattern. A separate converted Safari fixture repeated these checks and exercised revocation without navigation. After revocation the fixture page cleared its own test field and received no new fill. Permission changes do not erase values already entered on a page. No real account, vault or saved password was used. Duplicate same-mode tabs with identical addresses and complex cross-origin forms remain unverified.

## Reload input and extension panel focus

The local Metal build in `SafariumCPP/build/Safarium.app` has executable SHA-256 `4e5a914aa36e335b2d70ff29e0b224a3faa2a2af59be66cefcb5f40cc33d9493`. Deep signature checks passed. The build was left in place without replacing an installed app or restarting an active session.

- PullRefreshController releases the gesture as the gap closes and leaves the reload running. The tab suite checks precise, momentum and discrete input. The four targeted CTest suites (AI gate, stores, tabs and extensions) passed. The two Swift toolbar and conversion suites passed 139 tests.
- An isolated headless probe linked the application objects with a test entry point. It reloaded a visible 7000 px document with an image delayed five seconds. After two animation frames, synthetic input through SafariumApp::onInput moved the viewport by 145 px (25 + 120) while loading remained true in three consecutive runs. In an earlier empty document without visible text, early events reached the engine but did not scroll. Physical trackpad behavior and input before visible content remain unverified.
- ExtensionPopoverController avoids a second key-window request after opening and preserves attached permission sheets. The native panel bridge reports its active parent to the toolbar. Verify visual focus on hardware by switching panels, moving to another app during opening, and returning to the original window.
- The microphone recording shows one system consent and one site consent. Both remain in place. The system prompt's bundle label was not reproduced.

## Site permission presentation across desktop platforms

The macOS Swift and Metal windows share `BrowserCore/src/SXPermissionAlert.h`. The Metal bridge in `SafariumCPP/src/site_permission_mac.mm` checks the owner window, defers presentation while another sheet is attached and invalidates the completion on cancellation. A hidden AppKit test parent with simulated key status presented a 260 by 192 point sheet. Allow and deny each produced one response, cancellation produced none, and a second presentation was rejected while the sheet was attached. BrowserCore's SXBrowserClient object compiled separately.

Windows, Linux and offscreen sessions use `SafariumCPP/src/site_permission.hpp` with the same question, application icon and decision order. The portable tests in `tests/tabs.cpp` exercise wide and narrow layouts, long hostnames, button clicks, repeated mouse release, Escape and cancellation. These ran on macOS. Native Windows and Linux operation remains unverified. No device permission was granted or reset. The operating system may independently request application authorization on first use.

The local macOS executable has SHA-256 `a3395f9d5de121232dcb76e951f6cc3bd70206d05197eb8bc1dd5b353ecb07aa`. Its deep signature passed verification. No installed copy or running session was replaced.

## macOS permissions and Dock updates

Neither browser shell requests device access at launch. Website prompts and feature-specific requests remain in their respective handlers. Users can manage optional Accessibility and Full Disk Access grants in System Settings. Branding updates refresh the application’s own Dock tile and leave the Dock process and its icon cache alone.

## Signed desktop build and inline menu regression

The C++ browser was relaunched from the build bundle with executable SHA-256 8636de7f9ffe8cd29881a654aa7008275e535344b5538a62f099a1a1ac70ddbe. The designated requirement matched across three builds. Both packaging paths use scripts/macos-signing.sh and the local Apple Development selector under ~/Library/Application Support/SafariumBuild. A missing pinned certificate stops packaging. Actual persistence of OS grants across launches remains unverified.

The V19 worker bridge defers activation events until it knows a real tab ID. An isolated Bitwarden worker probe previously threw synchronously on negative IDs and now received two replies. In the signed-in normal window, both Reddit fields showed an empty menu before the update. The username field offered the expected match after restart. The second field was not rechecked. No login was submitted. The bare D theme toggle was reproduced and removed. Four targeted CTest groups including the private start page regression and 140 Swift tests passed.

## Desktop extension commands

The macOS C++ host resolves manifest keys and saved overrides in `extension_settings.cpp`. It checks the active window, profile, enabled state and private permission before consuming a shortcut. A popup action uses the existing toolbar anchor or the selected tab for a hidden item. Keyboard repeat does not invoke the command twice.

For other actions, `extension_runtime_mac.mm` supplies the active CEF tab and queues a command for the matching extension. The V20 bridge in `SXExtensionManager.mm` tracks command and action listeners. Its in-memory queue holds up to 32 entries per extension for one second. Changing the tab or document discards pending commands. The worker checks the tab sequence before dispatch.

Use `SafariumExtensionDetailTests` and `SafariumExtensionTests` for binding and dispatch checks. In an isolated profile, check the popup and the autofill command separately. Check that entering a suggestion from the field still permits a click after the worker has been idle for at least 30 seconds. A signed-out popup or a synthetic suggestion only exercises that part of the path. Confirm vault-backed filling separately with a test account.
