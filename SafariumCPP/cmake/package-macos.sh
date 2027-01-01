#!/bin/bash
set -euo pipefail
app=$1
cef=$2
helper=$3
client=$4
shader=$5
source_framework=$6
root=$(cd "$(dirname "$0")/../.." && pwd)
source "$root/scripts/macos-signing.sh"
sign_id=$(safarium_signing_identity)
core="$root/BrowserCore"
resources="$app/Contents/Resources"
frameworks="$app/Contents/Frameworks"
framework="$frameworks/Chromium Embedded Framework.framework"
mkdir -p "$frameworks" "$resources/Assets"
ditto "$root/SafariShell/Resources/Assets/Components" "$resources/Assets/Components"
cp "$root/SafariShell/Resources/AppIcon.icns" "$shader" "$resources/"
ln -sfn ../AppIcon.icns "$resources/Assets/AppIcon.icns"
mkdir -p "$resources/en.lproj"
# Remove only a previously staged stock catalog before replacing it.
if [[ -f "$resources/Assets.car" && -f "$resources/SafariAppIcon.car" ]] &&
   cmp -s "$resources/Assets.car" "$resources/SafariAppIcon.car"; then
    rm -f "$resources/Assets.car"
fi
python3 "$root/SafariumCPP/cmake/stage-stock-safari-icon.py" "$resources"
label=$(/bin/bash "$root/SafariumCPP/cmake/mac-branding.sh" "$app/Contents/Info.plist" "$resources" --install-catalog)
printf '"CFBundleName" = "%s";\n' "$label" > "$resources/InfoPlist.strings"
cp "$resources/InfoPlist.strings" "$resources/en.lproj/InfoPlist.strings"
cp "$client" "$app/Contents/MacOS/safarium-ai"
for notice in LICENSE.txt CREDITS.html; do
    if [[ -f "$cef/$notice" ]]; then cp "$cef/$notice" "$resources/CEF-$notice"; fi
done

# Preserve framework symlinks and sign only the copies in this product.
# Mirror the selected layout when switching between flat and versioned frameworks.
rsync -a --delete "$source_framework/" "$framework/"
"$core/scripts/make-helper-bundles.sh" "$helper" "$frameworks"
for lib in "$framework"/Libraries/*.dylib; do
    safarium_codesign --force --sign "$sign_id" "$lib"
done
safarium_codesign --force --sign "$sign_id" "$framework"
for bundle in "$frameworks"/Safarium\ Helper*.app; do
    safarium_codesign --force --sign "$sign_id" --entitlements "$core/Safarium.entitlements" "$bundle"
done
safarium_codesign --force --sign "$sign_id" "$app/Contents/MacOS/safarium-ai"
safarium_codesign --force --sign "$sign_id" --entitlements "$core/Safarium.entitlements" "$app"
# Only the main browser needs the credential container. Do not grant the
# entitlement to renderer helpers or the AI command-line client.
# Team-prefixed macOS groups do not need a provisioning profile.
if [[ "$sign_id" != "-" ]]; then
    team_id=$(/usr/bin/codesign -dv --verbose=4 "$app" 2>&1 | sed -n 's/^TeamIdentifier=//p')
    if [[ ! "$team_id" =~ ^[A-Z0-9]{10}$ ]]; then
        echo "Could not determine the Safarium signing team for the credential group." >&2
        exit 1
    fi
    main_entitlements=$(mktemp "${TMPDIR:-/tmp}/safarium-main-entitlements.XXXXXX")
    trap 'rm -f -- "$main_entitlements"' EXIT
    cp "$core/Safarium.entitlements" "$main_entitlements"
    /usr/libexec/PlistBuddy -c "Add :com.apple.security.application-groups array" "$main_entitlements"
    /usr/libexec/PlistBuddy -c "Add :com.apple.security.application-groups:0 string ${team_id}.com.safarium.browser.credentials" "$main_entitlements"
    safarium_codesign --force --sign "$sign_id" --entitlements "$main_entitlements" "$app"
fi
safarium_codesign --verify --strict --deep "$app"
