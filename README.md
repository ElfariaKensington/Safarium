# Safarium

**Safarium** is a fast, privacy-focused desktop web browser for **macOS**, **Windows**, and **Linux** built on **Chromium 158 (CEF)** and [**LiquidGlassCPP**](https://github.com/ElfariaKensington/LiquidGlassCPP). It brings Safari-inspired Liquid Glass design, 120 Hz gesture physics, and built-in tracking protection together with Chromium's web compatibility and Chrome extension support.

<p align="center">
  <img src="docs/screenshots/start-page.png" alt="Safarium Start Page with Liquid Glass toolbar, Favorites, Recently Viewed, and Privacy Report" width="49%" />
  <img src="docs/screenshots/page-menu.png" alt="Safarium browsing with Compact Tab Bar, extension badges, and Page Menu popover" width="49%" />
</p>

## Supported Platforms

| Platform | Architecture | Graphics Backend | Packaging |
| :--- | :--- | :--- | :--- |
| **macOS 26.0+** | Apple Silicon (`arm64`) | Metal + AppKit | Signed `Safarium.app` (`.zip`) |
| **Windows 11 / 10** | `x64`, `arm64` | Direct3D 11 + Win32 | Portable `.zip` (`Safarium.exe`) |
| **Linux** | `x64`, `arm64` | OpenGL + X11 | `AppImage` & `.tar.gz` |

---

## Features

### Interface & Tab Management
- **Liquid Glass Chrome** — Custom GPU-rendered Liquid Glass controls via `LiquidGlassCPP` (Metal on macOS, Direct3D 11 on Windows, OpenGL on Linux) with adaptive top-edge color sampling, toolbar customization, and scroll-under translucent headers on macOS.
- **Three Tab Layouts** — Switch anytime between **Compact**, **Separate**, and **Vertical** tab layouts, plus a toggleable **Favorites Bar**.
- **Tabs, Groups & Overview** — Interactive **Tab Overview** grid, **Tab Hover Previews**, **Tab Groups**, cross-window drag and drop, drag-and-drop links or files directly onto tabs, tab muting, and tab sorting by title or website.
- **Profiles & Session Restore** — Create separate profiles with isolated history, tab groups, previews, and website storage, backed by crash-safe session recovery.
- **Customizable Start Page & Sidebar** — Drag to reorder Start Page sections (**Favorites**, **Recently Viewed** with in-place topic view, **Frequently Visited / Suggestions**, **Reading List**, and live **30-day Privacy Report**), pick custom wallpapers, and browse Bookmarks, Reading List, and full History.

### Reading, Translation & Media
- **Reader Mode** — Clean article reading view toggled from the Page Menu, by holding the Page Menu button for 350 ms, with `⌘⇧R` / `Ctrl+Shift+R`, or automatically per site, with optional AI article summaries.
- **Built-in Page Translation** — Translate pages in place with one-click restore to the original text.
- **Video HUD, Fullscreen & Picture in Picture** — Liquid Glass controls over HTML5 `<video>`, 120 Hz video fullscreen transitions, and floating **Picture in Picture (PiP)** windows.
- **macOS Native Media Tools** — On-device VisionKit **Live Text** selection and data detectors on images and paused video, plus **Force Touch Look Up**.

### Privacy & Distraction Control
- **Hide Distracting Items** — Pick and remove unwanted page elements from the Page Menu with a dust-disintegration animation; hidden rules persist per domain.
- **C++ Privacy Engine (`SXPrivacyEngine`)** — Blocks cross-site trackers using a 250+ tracker dataset with same-entity exemptions to avoid breaking sites, plus URL tracking-parameter stripping, referrer trimming, WebRTC IP protection, HTTPS-Only mode, Global Privacy Control, and anti-fingerprinting (all browsing or Private Browsing only), all surfaced in a live **30-day Privacy Report**.
- **Per-Site Website Settings** — Fine-grained domain overrides for Content Blockers, Auto-Play, Page Zoom, Camera, Microphone, Screen Sharing, Location, Downloads, Pop-up Windows, and Notifications.
- **Private Browsing & Passkeys** — Isolated in-memory Private windows with device-authentication locking (Touch ID on macOS and supported platform authenticators) and native WebAuthn / Passkey support.

### Extensions & Browser Import
- **Chrome Extensions** — Install from the Chrome Web Store or load local `.crx`, `.zip`, or unpacked extensions with native toolbar icons, badge counters, popups, and shortcuts. On macOS, Safari Web Extensions can also be imported and converted.
- **Describe Extension** — Create lightweight custom page extensions directly from a plain-English description.
- **One-Click Browser Import** — Import bookmarks, history, and (on macOS) Safari Web Extensions from Safari, Chrome (Stable, Beta, Canary), Brave, Edge, Arc, Vivaldi, Opera, Opera GX, Orion, Firefox, and Zen, as well as HTML bookmark files.

### Built-in AI & Opt-In Local AI Gate
- **Flexible AI Providers** — Configure local CLI providers (**Antigravity**, **Claude Code**, **Codex**) or API endpoints (**OpenAI**, **Claude**, **Gemini**, **OpenAI-compatible**, **Local**) in **Settings > AI** to power **Reader summaries**, **Notify Me** automated page-change alerts with native notifications, and **Describe Extension**.
- **Local AI Gate (`safarium-ai`)** — Opt-in local Unix-socket / loopback interface (`tabs`, `windows`, `whoami`, `disconnect`) protected by explicit approval prompts. Private windows are always hidden and page script execution is disabled.

### Developer Tools
- Full **Chromium DevTools / Web Inspector** (`⌘⌥I` / `Ctrl+Alt+I`), Developer Settings, and cache controls via the Develop menu.

---

## Trackpad & Scroll Physics

| Gesture / Input | Action |
| :--- | :--- |
| **Two-finger swipe right / left** (or `Shift` + mouse wheel) | Navigate **Back / Forward** with live cached snapshots, edge shadow, and parallax dimming. Automatically yields to horizontal scrollers inside the page. |
| **Pinch in / out** | Smooth cursor-anchored GPU zoom with rubber-band stop at `1.0x` so zooming out never opens Tab Overview accidentally. Passes through to canvas apps such as Maps, Figma, and PDFs. |
| **Pinch out at `1.0x`** | Interactively opens **Tab Overview** with velocity handoff; pinch in to return to the active tab. |
| **Pull down at top of page** | Native **Pull-to-Refresh** with hyperbolic elastic overscroll and a GPU-rendered spinner. |
| **Mouse wheel & keyboard scroll** | Smooth `WheelGlide` velocity easing and elastic boundary rebound for mouse wheels, `Space`, `Shift+Space`, and arrow keys. |
| **Drag tab** | Reorder tabs, tear off into a new window, or drop into another window's tab bar. |

---

## Keyboard Shortcuts

On Windows and Linux, use `Ctrl` in place of `⌘` and `Alt` in place of `⌥`.

| Shortcut (macOS) | Action |
| :--- | :--- |
| `⌘T` / `⌘⇧T` | New Tab / Reopen Last Closed Tab, Window, or Tab Group |
| `⌘N` / `⌘⇧N` | New Window / New Private Window |
| `⌘W` / `⌘⇧W` / `⌘⌥⇧W` | Close Tab / Close Window / Close All Windows |
| `⌘L` / `⌘⌥F` | Focus Smart Address Bar / Search Web |
| `⌘R` / `⌘⌥R` / `⌘.` | Reload Page / Reload Page From Origin / Stop Loading |
| `⌘⇧R` | Toggle Reader Mode |
| `⌘[` / `⌘]` | Back / Forward |
| `⌘⇧\` | Toggle Tab Overview |
| `⌘⇧L` | Toggle Sidebar (`⌃⌘1` Bookmarks, `⌃⌘2` Reading List) |
| `⌘⇧B` | Toggle Favorites Bar |
| `⌘⌥L` | Show Downloads |
| `⌘Y` | Show All History |
| `⌘D` / `⌘⇧D` | Add Bookmark / Add to Reading List |
| `⌘+` / `⌘-` / `⌘0` | Zoom In / Zoom Out / Actual Size |
| `⌘F` / `⌘G` / `⌘⇧G` | Find on Page / Find Next / Find Previous |
| `⌘⇧C` | Copy Page Address |
| `⌃Tab` / `⌃⇧Tab` | Next Tab / Previous Tab |
| `⌘1`–`⌘8` / `⌘9` | Select Tab 1–8 / Select Last Tab |
| `⌃⌘F` | Enter / Exit Full Screen |
| `⌘,` | Open Safarium Settings |
| `⌘⌥I` | Show Web Inspector (when Develop menu is enabled) |
| `⌘P` | Print Page |

---

## Building from Source

Safarium pins its Chromium 158 (CEF) distributions in `scripts/fetch-ci-cef.py` and automatically fetches the pinned `LiquidGlassCPP` release during CMake configuration.

### macOS (Apple Silicon `arm64`, macOS 26.0+)

**Requirements:** Apple Silicon Mac, **macOS 26.0 or later**, Xcode 26/27 (or Command Line Tools), `cmake`, `ninja`, and `python3` (`brew install cmake ninja`).

```bash
git clone https://github.com/ElfariaKensington/Safarium.git && cd Safarium

# 1. Fetch pinned patched CEF and build libcef_dll_wrapper
python3 scripts/fetch-ci-cef.py macosarm64
cmake -S BrowserCore -B build/ci-wrapper -G Ninja \
  -DPROJECT_ARCH=arm64 -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 -DCMAKE_BUILD_TYPE=Release \
  -DCEF_ROOT="$PWD/build/ci-cef"
cmake --build build/ci-wrapper --target libcef_dll_wrapper

# 2. Configure, build, and launch Safarium
cmake -S SafariumCPP -B SafariumCPP/build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 \
  -DSAFARIUM_CEF_ROOT="$PWD/build/ci-cef" \
  -DSAFARIUM_CEF_WRAPPER="$PWD/build/ci-wrapper/libcef_dll_wrapper/libcef_dll_wrapper.a"
SAFARIUM_CI_ADHOC_SIGNING=1 cmake --build SafariumCPP/build --target SafariumCPP
open SafariumCPP/build/Safarium.app
```

> **Tip:** Set `SAFARIUM_PROFILE_DIR=/path/to/empty-dir` when launching to test with a clean, isolated profile.

#### Optional: Native Swift/AppKit macOS Shell & Custom CEF Builds

The repository also includes the macOS-only Swift/AppKit shell (`SafariShell/`):

```bash
./scripts/build-chromium-framework.sh --mode=cef && ./scripts/run.sh
```

- **Build custom CEF/Chromium from source** ([`ElfariaKensington/cef`](https://github.com/ElfariaKensington/cef) branch `8127` with proprietary codecs, ThinLTO, and PGO; requires ~100 GB free disk space):
  ```bash
  ./scripts/build-chromium-framework.sh --mode=custom-chromium
  ```
- **Swap in a local `.framework` build** without modifying shell code:
  ```bash
  ./scripts/build-chromium-framework.sh --swap-framework "/path/to/Chromium Embedded Framework.framework"
  ```

### Windows (`x64` / `arm64`)

**Requirements:** Visual Studio 2022 (MSVC C++20), `cmake`, `python`, and `vcpkg`.

```powershell
git clone https://github.com/ElfariaKensington/Safarium.git
cd Safarium

# Use windows64 / x64-windows / x64, or windowsarm64 / arm64-windows / ARM64
python scripts/fetch-ci-cef.py windows64
vcpkg install sqlite3:x64-windows

cmake -S SafariumCPP -B build-win -A x64 `
  -DVCPKG_TARGET_TRIPLET="x64-windows" `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DSAFARIUM_CEF_ROOT="$PWD/build/ci-cef"
cmake --build build-win --config Release --target SafariumCPP

.\build-win\Release\Safarium.exe
```

### Linux (`x64` / `arm64`)

**Requirements:** C++20 compiler, `cmake`, `ninja-build`, `pkg-config`, `python3`, X11/OpenGL/FreeType/SQLite3/OpenSSL/libsecret dev libraries, and CEF runtime libraries.

```bash
# Ubuntu / Debian dependencies
sudo apt-get update && sudo apt-get install -y --no-install-recommends \
  cmake ninja-build pkg-config file bzip2 \
  libx11-dev libxext-dev libxrandr-dev libxi-dev libxcursor-dev libxfixes-dev \
  libgl1-mesa-dev libglu1-mesa-dev \
  libfreetype-dev libpng-dev libfontconfig1-dev libglib2.0-dev \
  libsqlite3-dev libssl-dev libsecret-1-dev \
  libnss3 libnspr4 libatk1.0-0t64 libatk-bridge2.0-0t64 \
  libcups2t64 libdrm2 libgbm1 libasound2t64 libpango-1.0-0 libcairo2

git clone https://github.com/ElfariaKensington/Safarium.git && cd Safarium

# Use linux64 for x86_64 or linuxarm64 for aarch64
python3 scripts/fetch-ci-cef.py linux64
cmake -S SafariumCPP -B build-linux -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DSAFARIUM_CEF_ROOT="$PWD/build/ci-cef"
cmake --build build-linux --target SafariumCPP

./build-linux/Safarium
```

---

## Architecture

Safarium separates its UI shells from the shared Chromium integration layer:

- **`SafariumCPP/` (C++20 + `LiquidGlassCPP`)** — Primary cross-platform desktop browser for macOS, Windows, and Linux. Implements the browser window, tabs, gestures, Start Page, Reader, Translate, Distraction Control, AI providers, `safarium-ai` CLI, and settings.
- **`BrowserCore/` (Objective-C++ / C++20)** — Shared Chromium/CEF bridge, subprocess helpers, and `SXPrivacyEngine` tracking protection.
- **`SafariShell/` (Swift + AppKit, macOS 26+)** — Native macOS Swift shell and shared asset bundle (`Resources/Assets`) used across targets.
- **Custom CEF Fork ([`ElfariaKensington/cef`](https://github.com/ElfariaKensington/cef), branch `8127`)** — Chromium 158 with native macOS obscured top content inset plumbing, centered modal dialogs, embedded WebAuthn fixes, proprietary codecs, and ThinLTO + PGO optimization.

---

## Running Tests

### Cross-Platform Desktop (`SafariumCPP`)

```bash
# Build and run core unit tests (macOS / Linux)
cmake --build SafariumCPP/build --target SafariumTabTests SafariumStoreTests SafariumAIGateTests
ctest --test-dir SafariumCPP/build -R "SafariumTabTests|SafariumStoreTests|SafariumAIGateTests" --output-on-failure

# On Windows, add --config Release / -C Release
# To enable live CEF integration tests, configure with -DBUILD_TESTING=ON -DSAFARIUM_TEST_CEF=ON
```

### `BrowserCore` & `SafariShell` (macOS)

```bash
# BrowserCore JS anti-fingerprinting runtime tests
node BrowserCore/tests/antifp_runtime_test.mjs

# BrowserCore C++ privacy engine tests (after building BrowserCore)
./BrowserCore/build/BrowserCorePrivacyTests

# SafariShell Swift test suite
cd SafariShell && swift test --arch arm64
```

---

## License

Safarium is licensed under the **PolyForm Noncommercial License 1.0.0**. See [LICENSE](LICENSE) for full terms.
