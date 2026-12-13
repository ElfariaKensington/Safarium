#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SHELL_DIR="$ROOT_DIR/SafariShell"
BUILD_DIR="${SAFARIUM_BUILD_DIR:-$ROOT_DIR/build}"
APP_BUNDLE="$BUILD_DIR/Safarium.app"
CONTENTS_DIR="$APP_BUNDLE/Contents"
MACOS_DIR="$CONTENTS_DIR/MacOS"
RESOURCES_DIR="$CONTENTS_DIR/Resources"
FRAMEWORKS_DIR="$CONTENTS_DIR/Frameworks"

CONFIG="${SAFARIUM_CONFIG:-debug}"

echo "[Safarium] Building SafariShell ($CONFIG) incrementally..."
cd "$SHELL_DIR"

# Compile incrementally via SwiftPM — if this fails, `set -e` exits immediately
# and ANY previously running Safarium instance remains untouched.
swift build -c "$CONFIG" --arch arm64

BIN_DIR="$(swift build -c "$CONFIG" --arch arm64 --show-bin-path)"
BUILT_BINARY="$BIN_DIR/Safarium"

if [[ ! -x "$BUILT_BINARY" ]]; then
    echo "[Safarium] ERROR: Compiled binary not found at $BUILT_BINARY" >&2
    exit 1
fi

echo "[Safarium] Packaging $APP_BUNDLE..."
mkdir -p "$MACOS_DIR" "$RESOURCES_DIR" "$FRAMEWORKS_DIR"

# rm first: cp -f rewrites the existing inode, which a still-running Safarium may have mapped.
rm -f "$MACOS_DIR/Safarium"
cp -f "$BUILT_BINARY" "$MACOS_DIR/Safarium"
cp -f "$SHELL_DIR/Info.plist" "$CONTENTS_DIR/Info.plist"
if [[ -f "$SHELL_DIR/Resources/AppIcon.icns" ]]; then
    cp -f "$SHELL_DIR/Resources/AppIcon.icns" "$RESOURCES_DIR/AppIcon.icns"
fi
rm -f "$RESOURCES_DIR/.safarium-stock-icon-active" "$RESOURCES_DIR/SafariumAppIcon.icns"
if [[ "$(defaults read com.safarium.browser Safarium.Pref.UseSafariAppName 2>/dev/null || echo 0)" == "1" ]]; then
    /usr/libexec/PlistBuddy -c "Set :CFBundleName Safari" "$CONTENTS_DIR/Info.plist" >/dev/null 2>&1 || true
    /usr/libexec/PlistBuddy -c "Set :CFBundleDisplayName Safari" "$CONTENTS_DIR/Info.plist" >/dev/null 2>&1 || true
fi
if [[ "$(defaults read com.safarium.browser Safarium.Pref.UseStockSafariAppIcon 2>/dev/null || echo 0)" == "1" && -f "$RESOURCES_DIR/SafariAppIcon.icns" ]]; then
    /usr/libexec/PlistBuddy -c "Set :CFBundleIconFile SafariAppIcon" "$CONTENTS_DIR/Info.plist" >/dev/null 2>&1 || true
fi
rm -rf "$BUILD_DIR/SafariX.app"

# Stamp native macOS 26.0/27.2 LC_BUILD_VERSION so macOS 27 Tahoe activates native 3D glossy
# 16pt traffic lights (23pt pitch) and full Tahoe chrome instead of Sequoia 15.0 compatibility mode.
if command -v vtool >/dev/null 2>&1; then
    vtool -set-build-version macos 26.0 27.2 -replace -output "$MACOS_DIR/Safarium" "$MACOS_DIR/Safarium"
fi

# Keep assets inside the signed bundle so macOS can validate it for notifications.
rm -rf "$RESOURCES_DIR/Reference" "$RESOURCES_DIR/Assets"
if [[ "${SAFARIUM_BUNDLE_COPY_ASSETS:-0}" == "1" ]] ||
   ! cp -cR "$SHELL_DIR/Resources/Assets" "$RESOURCES_DIR/Assets" 2>/dev/null; then
    ditto "$SHELL_DIR/Resources/Assets" "$RESOURCES_DIR/Assets"
fi

# Clear any runtime Finder custom icon (Icon\r) before codesign --verify --strict; the app re-applies
# the user's chosen icon at launch via AppIconManager.
rm -f "$APP_BUNDLE/$'Icon\r'" "$APP_BUNDLE"/Icon$'\r'
xattr -d com.apple.FinderInfo "$APP_BUNDLE" 2>/dev/null || true

# If BrowserCore is built and its bundler helper exists, embed Chromium/CEF frameworks cleanly
if [[ -x "$ROOT_DIR/BrowserCore/scripts/bundle-browsercore.sh" && -f "$ROOT_DIR/BrowserCore/build/libSafariumBrowserCore.dylib" ]]; then
    echo "[Safarium] Embedding BrowserCore frameworks..."
    "$ROOT_DIR/BrowserCore/scripts/bundle-browsercore.sh" "$APP_BUNDLE"
fi

# Pick BrowserCore entitlements if available, else SafariShell entitlements
ENTITLEMENTS="$SHELL_DIR/Safarium.entitlements"
if [[ -f "$ROOT_DIR/BrowserCore/Safarium.entitlements" ]]; then
    ENTITLEMENTS="$ROOT_DIR/BrowserCore/Safarium.entitlements"
fi

# Verify the signed bundle before registering it for macOS services.
SIGNED=0
while IFS= read -r SIGN_ID; do
    if codesign --force --sign "$SIGN_ID" --entitlements "$ENTITLEMENTS" "$APP_BUNDLE" >/dev/null 2>&1 &&
       codesign --verify --strict --deep "$APP_BUNDLE" >/dev/null 2>&1; then
        SIGNED=1
        break
    fi
done < <(security find-identity -v -p codesigning 2>/dev/null | awk '/Apple Development/ && !/REVOKED/ {print $2}')
if [[ "$SIGNED" == "0" ]]; then
    codesign --force --sign - --entitlements "$ENTITLEMENTS" "$APP_BUNDLE"
    codesign --verify --strict --deep "$APP_BUNDLE"
fi

# Register the updated app bundle with LaunchServices so macOS recognizes http/https default-browser support immediately
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$APP_BUNDLE" >/dev/null 2>&1 || true

if [[ "${SAFARIUM_NO_LAUNCH:-0}" == "1" ]]; then
    echo "[Safarium] Build & bundle complete (SAFARIUM_NO_LAUNCH=1)."
    exit 0
fi

# ONLY now — after compilation and packaging succeeded — terminate previous Safarium process(es)
PREV_PIDS="$(pgrep -f "$MACOS_DIR/Safarium" || true)"
if [[ -n "$PREV_PIDS" ]]; then
    echo "[Safarium] Stopping previous Safarium PID(s): $PREV_PIDS"
    kill $PREV_PIDS 2>/dev/null || true
    for _ in $(seq 1 30); do
        if ! pgrep -f "$MACOS_DIR/Safarium" >/dev/null 2>&1; then
            break
        fi
        sleep 0.15
    done
    REMAINING_PIDS="$(pgrep -f "$MACOS_DIR/Safarium" || true)"
    if [[ -n "$REMAINING_PIDS" ]]; then
        echo "[Safarium] Force-stopping remaining PID(s): $REMAINING_PIDS"
        kill -9 $REMAINING_PIDS 2>/dev/null || true
        for _ in $(seq 1 10); do
            if ! pgrep -f "$MACOS_DIR/Safarium" >/dev/null 2>&1; then
                break
            fi
            sleep 0.15
        done
    fi
fi

echo "[Safarium] Launching $APP_BUNDLE..."
if [[ -n "${SAFARIUM_DESKTOP:-}" ]]; then
    SAFARIUM_DESKTOP="$SAFARIUM_DESKTOP" open -g -n "$APP_BUNDLE"
elif [[ -n "${SAFARIUM_BACKGROUND:-}" ]]; then
    # Launch without activating (keeps the user's focus; used by automated checks).
    open -g -n ${SAFARIUM_FREEZE_DEBUG:+--env SAFARIUM_FREEZE_DEBUG=1} ${SAFARIUM_USER_DATA_DIR:+--env SAFARIUM_USER_DATA_DIR="$SAFARIUM_USER_DATA_DIR"} "$APP_BUNDLE"
else
    open -n "$APP_BUNDLE"
fi

NEW_PID=""
for _ in $(seq 1 20); do
    NEW_PID="$(pgrep -f "$MACOS_DIR/Safarium" | head -n 1 || true)"
    if [[ -n "$NEW_PID" ]]; then
        break
    fi
    sleep 0.15
done
sleep 0.6
if [[ -z "$NEW_PID" ]] || ! kill -0 "$NEW_PID" 2>/dev/null; then
    echo "[Safarium] ERROR: $APP_BUNDLE failed to stay running after launch." >&2
    exit 1
fi

echo "[Safarium] Launched successfully (PID $NEW_PID)."
