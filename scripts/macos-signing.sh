#!/bin/bash
# Keep the certificate selector local. Never silently change the designated
# requirement when a keychain is locked or a certificate needs renewal.
safarium_signing_identity() {
    # Hosted CI builds have no local development certificate.
    if [[ "${SAFARIUM_CI_ADHOC_SIGNING:-0}" == 1 ]]; then
        printf '%s\n' '-'
        return 0
    fi
    local dir="$HOME/Library/Application Support/SafariumBuild"
    local pin="$dir/signing-identity" available identity
    available=$(/usr/bin/security find-identity -v -p codesigning 2>/dev/null |
        awk '/"Apple Development:/ && !/CSSMERR|REVOKED/ && length($2)==40 {print $2}') || return 1
    if [[ ! -f "$pin" ]]; then
        identity=$(printf '%s\n' "$available" | LC_ALL=C sort | head -n 1)
        if [[ ! "$identity" =~ ^[[:xdigit:]]{40}$ ]]; then
            echo "No valid Apple Development signing identity in Keychain." >&2
            return 1
        fi
        mkdir -p "$dir" || return 1
        (umask 077; set -C; printf '%s\n' "$identity" > "$pin") || [[ -f "$pin" ]] || return 1
    fi
    IFS= read -r identity < "$pin" || return 1
    if [[ ! "$identity" =~ ^[[:xdigit:]]{40}$ ]] || ! grep -Fxq -- "$identity" <<< "$available"; then
        echo "Pinned Apple Development identity unavailable. Check Keychain or renew the local signing pin at $pin." >&2
        return 1
    fi
    printf '%s\n' "$identity"
}

safarium_codesign() {
    if [[ "${SAFARIUM_CI_QUIET_SIGNING:-0}" == 1 ]]; then
        if ! /usr/bin/codesign "$@" >/dev/null 2>&1; then
            echo "Code signing or signature verification failed." >&2
            return 1
        fi
    else
        /usr/bin/codesign "$@"
    fi
}
