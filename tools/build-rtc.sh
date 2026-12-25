#!/bin/sh
# Run from the source root. Install a private WebRTC build without sudo.
set -eu
base="$PWD/.rtc"
version=v0.25.0
mkdir -p "$base/source"
archive="$base/libdatachannel-$version.zip"
if ! test -f "$archive"; then
    curl --fail --location --retry 3 "https://github.com/paullouisageneau/libdatachannel/releases/download/$version/libdatachannel-$version.zip" -o "$archive.part"
    mv "$archive.part" "$archive"
fi
if test "$(uname -s)" = Darwin; then
    OPENSSL_ROOT_DIR=${OPENSSL_ROOT_DIR:-$(brew --prefix openssl@3)}
    export OPENSSL_ROOT_DIR
    check_hash() { shasum -a 256 -c -; }
else
    check_hash() { sha256sum -c -; }
fi
echo "237bef682765b9cdc455b705618e2bae9468bb68673ce5c4b1c510dad978beff  $archive" | check_hash
unzip -qo "$archive" -d "$base/source"
cmake -S "$base/source" -B "$base/build" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$base/dist" -DCMAKE_INSTALL_LIBDIR=lib \
    -DNO_MEDIA=ON -DNO_TESTS=ON -DNO_EXAMPLES=ON
cmake --build "$base/build" --parallel "${JOBS:-4}"
cmake --install "$base/build"
