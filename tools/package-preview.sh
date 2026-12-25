#!/bin/bash
set -euo pipefail
# Usage: tools/package-preview.sh https://github.com/OWNER/REPO/releases/download/TAG
url=${1:?release URL required}
[[ "$url" =~ ^https://github\.com/[a-zA-Z0-9_.-]+/[a-zA-Z0-9_.-]+/releases/download/[a-zA-Z0-9_.-]+$ ]]
app=$(COLLAB_SIGN_IDENTITY=- python3 tools/build-menu.py | tail -1)
codesign --verify --deep --strict "$app"
minimum=${MACOSX_DEPLOYMENT_TARGET:?Set the supported macOS version}
[[ "$minimum" =~ ^[0-9]+\.0$ ]]
for file in "$app"/Contents/{MacOS/*,Frameworks/*.dylib}; do
    lipo -verify_arch arm64 "$file"
    actual=$(otool -l "$file" | awk '/minos/ {print $2; exit}')
    echo "$(basename "$file") targets macOS $actual"
    [[ -n "$actual" ]]
    awk -v actual="$actual" -v minimum="$minimum" 'BEGIN {exit !(actual+0 <= minimum+0)}'
done
mkdir -p dist
out="$PWD/dist"
archive=collab-cli-macos-arm64.tar.gz
ditto -c -k --keepParent "$app" "$out/Collab-Menu-macos-arm64.zip"
COPYFILE_DISABLE=1 tar -C "$app/Contents" -czf "$out/$archive" MacOS/git-collab MacOS/git-collab-rtc Frameworks Resources/Licenses
sha=$(shasum -a 256 "$out/$archive" | cut -d' ' -f1)
sed -e "s|@ARCHIVE_URL@|$url/$archive|" -e "s/@SHA256@/$sha/" -e "s/@MACOS@/${minimum%.*}/g" tools/install-cli.sh > "$out/install.sh"
(cd "$out" && shasum -a 256 "$archive" Collab-Menu-macos-arm64.zip install.sh > SHA256SUMS)
