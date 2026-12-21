#!/bin/bash
set -euo pipefail
app=$1
cef=$2
helper=$3
client=$4
shader=$5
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
if [[ ! -f "$resources/en.lproj/InfoPlist.strings" ]]; then
    printf '%s\n' '"CFBundleDisplayName" = "Safarium";' '"CFBundleName" = "Safarium";' > "$resources/en.lproj/InfoPlist.strings"
fi
cp "$client" "$app/Contents/MacOS/safarium-ai"
for notice in LICENSE.txt CREDITS.html; do
    if [[ -f "$cef/$notice" ]]; then cp "$cef/$notice" "$resources/CEF-$notice"; fi
done

# Preserve framework symlinks and sign only the copies in this product.
ditto "$cef/Release/Chromium Embedded Framework.framework" "$framework"
"$core/scripts/make-helper-bundles.sh" "$helper" "$frameworks"
for lib in "$framework"/Libraries/*.dylib; do
    safarium_codesign --force --sign "$sign_id" "$lib"
done
safarium_codesign --force --sign "$sign_id" "$framework"
for bundle in "$frameworks"/Safarium\ Helper*.app; do
    safarium_codesign --force --sign "$sign_id" --entitlements "$core/Safarium.entitlements" "$bundle"
done
safarium_codesign --force --sign "$sign_id" "$app/Contents/MacOS/safarium-ai"
safarium_codesign --force --sign "$sign_id" "$app"
safarium_codesign --verify --strict --deep "$app"
