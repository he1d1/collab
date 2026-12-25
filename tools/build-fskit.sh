#!/bin/sh
set -eu
if [ -z "${DEVELOPER_DIR:-}" ] && [ ! -x "$(xcode-select -p)/usr/bin/xcodebuild" ] && [ -d /Applications/Xcode-beta.app ]; then
    export DEVELOPER_DIR=/Applications/Xcode-beta.app/Contents/Developer
fi
case "${1:-}" in
    --unsigned) set -- CODE_SIGNING_ALLOWED=NO ;;
    --provision) set -- -allowProvisioningUpdates ;;
    "") set -- ;;
    *) echo 'Usage: sh tools/build-fskit.sh [--unsigned|--provision]' >&2; exit 2 ;;
esac
if [ "${1:-}" != CODE_SIGNING_ALLOWED=NO ]; then
    team=${DEVELOPMENT_TEAM:-$(security find-certificate -c 'Apple Development:' -p | openssl x509 -noout -subject -nameopt multiline | awk '/organizationalUnitName/ {print $NF;exit}')}
    [ -n "$team" ] || { echo 'Set DEVELOPMENT_TEAM to the Apple development team ID.' >&2; exit 1; }
    set -- "$@" DEVELOPMENT_TEAM="$team"
fi
# File Provider can attach FinderInfo to bundles under a synced Desktop,
# which prevents codesign from signing them.
derived=${COLLAB_DERIVED_DATA:-"$HOME/Library/Developer/Xcode/DerivedData/CollabFS-local"}
exec xcodebuild -project macos/CollabFS.xcodeproj -scheme Collab -configuration Debug \
    -destination 'platform=macOS' -derivedDataPath "$derived" "$@" build
