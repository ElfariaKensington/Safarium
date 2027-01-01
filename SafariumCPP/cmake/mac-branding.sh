#!/bin/bash
# CMake and the signing step must emit the same Info.plist, including on a
# configure-only run where there is no link or post-build command.
set -euo pipefail
plist=$1
resources=$2
install_catalog=${3:-}
settings="$HOME/Library/Application Support/SafariumCPP/settings-cpp.json"
if [[ -n "${SAFARIUM_PROFILE_DIR:-}" ]]; then
    settings="$SAFARIUM_PROFILE_DIR/settings-cpp.json"
fi
label=Safarium
icon=AppIcon
stock=true
if [[ -f "$settings" ]]; then
    if [[ $(plutil -extract useSafariAppName raw "$settings" 2>/dev/null || true) == true ]]; then
        label=Safari
    fi
    pref=$(plutil -extract useStockSafariAppIcon raw "$settings" 2>/dev/null || true)
    if [[ "$pref" == false ]]; then stock=false; fi
fi
if [[ "$stock" == true && -f "$resources/SafariAppIcon.icns" ]]; then
    icon=SafariAppIcon
fi
# The normal catalog name is required for IconServices to choose the OS
# appearance. Keep an independent staged catalog for switching preferences.
if [[ "$stock" == true && -s "$resources/SafariAppIcon.car" && -s "$resources/SafariAppIconName.txt" ]]; then
    if [[ "$install_catalog" == "--install-catalog" ]]; then
        cp -f "$resources/SafariAppIcon.car" "$resources/Assets.car"
    fi
    icon_name=$(cat "$resources/SafariAppIconName.txt")
    if plutil -extract CFBundleIconName raw "$plist" >/dev/null 2>&1; then
        plutil -replace CFBundleIconName -string "$icon_name" "$plist"
    else
        plutil -insert CFBundleIconName -string "$icon_name" "$plist"
    fi
else
    if [[ "$install_catalog" == "--install-catalog" && -f "$resources/Assets.car" && -f "$resources/SafariAppIcon.car" ]] &&
       cmp -s "$resources/Assets.car" "$resources/SafariAppIcon.car"; then
        rm -f "$resources/Assets.car"
    fi
    if plutil -extract CFBundleIconName raw "$plist" >/dev/null 2>&1; then
        plutil -remove CFBundleIconName "$plist"
    fi
fi
for key in CFBundleDisplayName CFBundleDevelopmentRegion; do
    if plutil -extract "$key" raw "$plist" >/dev/null 2>&1; then plutil -remove "$key" "$plist"; fi
done
plutil -replace CFBundleIconFile -string "$icon" "$plist"
plutil -replace LSHasLocalizedDisplayName -bool YES "$plist"
plutil -replace CFBundleLocalizations -json '["en"]' "$plist"
printf '%s' "$label"
