# Safarium

See the [project map](docs/project-map.md) for the C++ desktop and Swift macOS entry points, gesture paths, platform differences, and targeted tests.

**Safarium** is a native macOS browser built with Swift and AppKit on top of a custom-patched Chromium 158 (CEF) engine. It pairs macOS 26/27 Liquid Glass design, 120 Hz Safari trackpad physics, and built-in tracker protection with Chromium's web compatibility and Chrome extension support.

<p align="center">
  <img src="docs/screenshots/start-page.png" alt="Safarium Start Page with Liquid Glass toolbar, Favorites, Recently Viewed, and Privacy Report" width="49%" />
  <img src="docs/screenshots/page-menu.png" alt="Safarium browsing with Compact Tab Bar, extension badges, and Page Menu popover" width="49%" />
</p>

## Quick Start: Build from Source

**Requirements:** Apple Silicon Mac (`arm64`), **macOS 26.0 or later**, Xcode 26/27 (or Xcode Command Line Tools), `cmake`, and `ninja` (`brew install cmake ninja`).

```bash
git clone https://github.com/ElfariaKensington/Safarium.git && cd Safarium
./scripts/build-chromium-framework.sh --mode=cef && ./scripts/run.sh
```

That downloads the prebuilt Safarium-patched CEF release from [`ElfariaKensington/cef`](https://github.com/ElfariaKensington/cef/releases), compiles `BrowserCore` and `SafariShell`, packages `build/Safarium.app`, and launches it.

### Build Options

- **Release `.app` bundle (no auto-launch):**
  ```bash
  SAFARIUM_CONFIG=release SAFARIUM_BUNDLE_COPY_ASSETS=1 SAFARIUM_NO_LAUNCH=1 ./scripts/run.sh
  ```
- **Build custom CEF/Chromium from source** (uses [`ElfariaKensington/cef`](https://github.com/ElfariaKensington/cef) branch `8127` with proprietary codecs, ThinLTO, and PGO; requires ~100 GB free disk space):
  ```bash
  ./scripts/build-chromium-framework.sh --mode=custom-chromium
  ```
- **Swap in your own `.framework` build** without touching `SafariShell`:
  ```bash
  ./scripts/build-chromium-framework.sh --swap-framework "/path/to/Chromium Embedded Framework.framework"
  ```

---

## Features

### Native Liquid Glass Interface
- **macOS 26/27 Liquid Glass Chrome** — Built directly with AppKit and `NSGlassEffectView`, including native toolbar pills, concentric geometry, and adaptive top-edge color sampling.
- **Scroll-Under Translucent Toolbar** — Web content flows seamlessly behind the translucent toolbar using native obscured top content inset patches in Chromium (preserving sticky headers, scroll-anchor, and scroll-snap behavior).
- **Flexible Tab Layouts** — Switch between **Compact** and **Separate** tab bar layouts, toggle the **Favorites Bar**, and customize toolbar items.
- **Start Page & Sidebar** — Customizable Start Page with Favorites, Recently Viewed cards, live 30-day Privacy Report, and wallpapers, plus a native Sidebar for Bookmarks and Reading List.
- **Tab Management** — Tab Hover Previews, interactive Tab Overview grid, drag-to-reorder and tear-off windows, tab muting, and tab arrangement by title or website.

### Privacy & Distraction Control
- **Hide Distracting Items (Distraction Control)** — Pick and remove annoying page elements right from the Page Menu with a dust-disintegration animation; rules persist automatically per domain.
- **Built-in C++ Privacy Engine** — Cross-site tracking prevention powered by a 250+ tracker entity dataset, URL tracking-parameter stripping, referrer trimming, WebRTC IP protection, HTTPS-Only mode, and Global Privacy Control.
- **Advanced Anti-Fingerprinting** — Available across all browsing or Private Browsing only, backed by a live 30-day **Privacy Report** popover and window.
- **Per-Site Website Settings** — Configure Content Blockers, Auto-Play, Page Zoom, Camera, Microphone, Screen Sharing, Location, Downloads, Pop-ups, and Notifications per domain.
- **Touch ID & Passkeys** — Native macOS authentication support for passkeys, AutoFill, and locking Private Browsing.

### Extensions, Media & Ecosystem
- **Chrome Extensions** — Run Chrome extensions with native toolbar icons, live badge counters, popups, and management in **Settings > Extensions**.
- **Native Liquid Glass Video HUD & Fullscreen** — Renders native Liquid Glass controls over HTML5 `<video>` elements and animates HTML5 video fullscreen into its own macOS Space at 120 Hz without white-frame flashes.
- **One-Click Browser Import** — Import data from Safari, Google Chrome (including Beta/Canary), Brave, Microsoft Edge, Arc, Vivaldi, Opera, Opera GX, Orion, Firefox, and Zen.
- **Opt-In Local AI Gate** — Built-in local Unix-socket / `127.0.0.1` API (`Settings > AI`) with explicit user approval prompts so local AI assistants can inspect and drive tabs while never exposing passwords, saved logins, cookies, extension data, or Private windows.
- **Developer Tools** — Full Chromium DevTools, remote debugging support, and cache controls via the Develop menu.

---

## Trackpad Gestures & 120 Hz Physics

| Gesture | Action |
| :--- | :--- |
| **Two-finger swipe right / left** | Navigate **Back / Forward** with live cached-page snapshots, edge shadow, and parallax dimming. Automatically yields when the page or an inner container can scroll horizontally. |
| **Pinch in / out (zoom)** | Smooth GPU visual-viewport zoom with cursor-anchored rubber-band overshoot at `1.0x` (pinching out from zoomed-in stops cleanly at `1.0x` instead of accidentally opening Tab Overview). Passes through to canvas apps like Maps, Figma, and PDFs. |
| **Pinch out at `1.0x`** | Interactively opens **Tab Overview** with 120 Hz GPU camera scaling and release velocity handoff; pinch in to return to the active tab. |
| **Pull down at top of page** | Native **Pull-to-Refresh** with Safari's GPU-driven spinner and hyperbolic elastic overscroll physics. |
| **Drag tab** | Reorder tabs in the strip, drag out into a new window, or merge windows. |

---

## Keyboard Shortcuts

| Shortcut | Action |
| :--- | :--- |
| `⌘T` / `⌘⇧T` | New Tab / Reopen Last Closed Tab |
| `⌘N` / `⌘⇧N` | New Window / New Private Window |
| `⌘W` / `⌘⇧W` | Close Tab / Close Window |
| `⌘L` | Focus Smart Address Bar |
| `⌘R` / `⌘⇧R` | Reload Page / Reload From Origin |
| `⌘⇧\` | Toggle Tab Overview |
| `⌘⇧L` | Toggle Sidebar (`⌃⌘1` Bookmarks, `⌃⌘2` Reading List) |
| `⌘⇧B` | Toggle Favorites Bar |
| `⌘⌥L` | Show Downloads |
| `⌘+` / `⌘-` / `⌘0` | Zoom In / Zoom Out / Actual Size |
| `⌘F` / `⌘G` / `⌘⇧G` | Find on Page / Find Next / Find Previous |
| `⌘⇧C` | Copy Page Address |
| `⌃Tab` / `⌃⇧Tab` | Next Tab / Previous Tab |
| `⌘1`–`⌘8` / `⌘9` | Select Tab 1–8 / Select Last Tab |
| `⌃⌘F` | Enter / Exit Full Screen |
| `⌘,` | Open Safarium Settings |
| `⌘⌥E` | Empty Caches (when Develop menu is enabled) |

---

## Architecture

Safarium splits the native UI and web engine cleanly across two layers:

- **`SafariShell/` (Swift + AppKit, macOS 26+)** — Native window chrome, Liquid Glass controls, tab strip, Start Page, gestures, Distraction Control, AI Gate, and settings. Links only against `BrowserCore/include/SafariumEngineBridge.h` and `libSafariumBrowserCore.dylib`.
- **`BrowserCore/` (Objective-C++ / C++20)** — Bridges `SafariShell` to Chromium via CEF, hosts `SXPrivacyEngine`, manages Chromium helper bundles, and dynamically loads `Chromium Embedded Framework.framework` at runtime.
- **Custom CEF Fork ([`ElfariaKensington/cef`](https://github.com/ElfariaKensington/cef), branch `8127`)** — Chromium 158 with native macOS obscured top content inset plumbing, centered modal dialogs, embedded WebAuthn host window/sandbox fixes, proprietary codecs, and ThinLTO + PGO optimization.

## Running Tests

```bash
# BrowserCore JS anti-fingerprinting tests
node BrowserCore/tests/antifp_runtime_test.mjs

# BrowserCore C++ privacy engine tests
./BrowserCore/build/BrowserCorePrivacyTests

# SafariShell Swift test suite
cd SafariShell && swift test --arch arm64
```

## License

See [LICENSE](LICENSE) for details.
