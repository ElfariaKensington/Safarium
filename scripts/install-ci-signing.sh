#!/bin/bash
set -euo pipefail
set +x
umask 077

if [[ -z "${BUILD_CERTIFICATE_BASE64:-}" || -z "${P12_PASSWORD:-}" ]]; then
    echo "Development signing secrets are missing." >&2
    exit 1
fi

certificate="$(mktemp "$RUNNER_TEMP/safarium-signing.XXXXXX")"
keychain="$RUNNER_TEMP/safarium-signing.keychain-db"
trap 'rm -f -- "$certificate"' EXIT
password="$(openssl rand -hex 32)"

quiet() {
    if ! "$@" >/dev/null 2>&1; then
        echo "Could not prepare the development signing keychain." >&2
        exit 1
    fi
}

if ! printf '%s' "$BUILD_CERTIFICATE_BASE64" | base64 --decode > "$certificate" 2>/dev/null; then
    echo "Invalid signing certificate encoding." >&2
    exit 1
fi
quiet security create-keychain -p "$password" "$keychain"
quiet security set-keychain-settings -lut 21600 "$keychain"
quiet security unlock-keychain -p "$password" "$keychain"
quiet security import "$certificate" -P "$P12_PASSWORD" -t cert -f pkcs12 -k "$keychain" -T /usr/bin/codesign
quiet security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k "$password" "$keychain"
quiet security list-keychains -d user -s "$keychain"

source "$(dirname "$0")/macos-signing.sh"
if ! safarium_signing_identity >/dev/null 2>&1; then
    echo "The imported development identity is unavailable or invalid." >&2
    exit 1
fi
echo "Development signing identity configured."
