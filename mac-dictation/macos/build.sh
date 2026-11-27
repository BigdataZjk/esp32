#!/bin/zsh
set -euo pipefail
cd "${0:A:h}"

repo_dir="$(cd ../.. && pwd)"
shared_dir="$repo_dir/xiaozhi/shared"
app="${1:-$repo_dir/.build/ESP32 听写助手.app}"
opus_root="${XIAOZHI_OPUS_ROOT:-$(brew --prefix opus)}"
arch="$(uname -m)"
signing_dir="${XIAOZHI_SIGNING_DIR:-$HOME/Library/Application Support/XiaozhiMac/Signing}"
signer=-
signing_args=()
if [[ -d "$signing_dir" ]]; then
    signing_keychain="$signing_dir/companion.keychain-db"
    if [[ ! -s "$signing_dir/identity" || ! -f "$signing_keychain" ]]; then
        print -u2 '听写助手的本机签名凭据不完整。'
        exit 1
    fi
    signer="$(< "$signing_dir/identity")"
    if [[ ! "$signer" =~ '^[[:xdigit:]]{40}$' ]]; then
        print -u2 '听写助手的本机签名身份无效。'
        exit 1
    fi
    signing_password="$(security find-generic-password -s com.local.xiaozhi.macbridge.build-signer -a local -w)"
    security unlock-keychain -p "$signing_password" "$signing_keychain"
    unset signing_password
    trap 'security lock-keychain "$signing_keychain" >/dev/null 2>&1 || true' EXIT
    bundle_id="$(/usr/libexec/PlistBuddy -c 'Print CFBundleIdentifier' Info.plist)"
    requirement="identifier \"$bundle_id\" and certificate leaf = H\"$signer\""
    signing_args=(--keychain "$signing_keychain" --timestamp=none -r "=designated => $requirement")
fi

mkdir -p "$app/Contents/MacOS"
cp Info.plist "$app/Contents/Info.plist"
xcrun swiftc -swift-version 6 -O -target "$arch-apple-macos26.0" \
    -I "$shared_dir/Opus" -Xcc "-I$opus_root/include" Sources/*.swift \
    "$shared_dir/BadgeFrame.swift" "$shared_dir/Voice.swift" "$opus_root/lib/libopus.a" \
    -o "$app/Contents/MacOS/XiaozhiMac"
codesign --force --sign "$signer" "${signing_args[@]}" "$app"
codesign --verify --deep --strict "$app"
