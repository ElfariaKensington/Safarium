#!/bin/bash
set -euo pipefail
app=$1
cef=$2
helper=$3
client=$4
shader=$5
root=$(cd "$(dirname "$0")/../.." && pwd)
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
    codesign --force --sign - "$lib"
done
codesign --force --sign - "$framework"
for bundle in "$frameworks"/Safarium\ Helper*.app; do
    codesign --force --sign - --entitlements "$core/Safarium.entitlements" "$bundle"
done
codesign --force --sign - "$app/Contents/MacOS/safarium-ai"
codesign --force --sign - "$app"
codesign --verify --strict --deep "$app"
