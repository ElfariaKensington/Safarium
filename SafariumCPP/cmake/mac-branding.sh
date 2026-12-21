#!/bin/bash
# CMake and the signing step must emit the same Info.plist, including on a
# configure-only run where there is no link or post-build command.
set -euo pipefail
plist=$1
resources=$2
settings="$HOME/Library/Application Support/SafariumCPP/settings-cpp.json"
if [[ -n "${SAFARIUM_PROFILE_DIR:-}" && -f "$SAFARIUM_PROFILE_DIR/settings-cpp.json" ]]; then
    settings="$SAFARIUM_PROFILE_DIR/settings-cpp.json"
fi
label=Safarium
icon=AppIcon
if [[ -f "$settings" ]]; then
    if [[ $(plutil -extract useSafariAppName raw "$settings" 2>/dev/null || true) == true ]]; then
        label=Safari
    fi
    if [[ -f "$resources/SafariAppIcon.icns" && $(plutil -extract useStockSafariAppIcon raw "$settings" 2>/dev/null || true) == true ]]; then
        icon=SafariAppIcon
    fi
fi
for key in CFBundleDisplayName CFBundleDevelopmentRegion; do
    if plutil -extract "$key" raw "$plist" >/dev/null 2>&1; then plutil -remove "$key" "$plist"; fi
done
plutil -replace CFBundleIconFile -string "$icon" "$plist"
plutil -replace LSHasLocalizedDisplayName -bool YES "$plist"
plutil -replace CFBundleLocalizations -json '["en"]' "$plist"
printf '%s' "$label"
