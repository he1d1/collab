#!/bin/sh
# The release job fills in the archive URL and SHA-256 before publication.
(
set -eu
url='@ARCHIVE_URL@'
sha='@SHA256@'
fail() { echo "Collab: $*" >&2; exit 1; }
[ "$(uname -sm)" = 'Darwin arm64' ] || fail "Requires an Apple Silicon Mac."
[ "$(sw_vers -productVersion | cut -d. -f1)" -ge @MACOS@ ] || fail "Requires macOS @MACOS@ or later."
prefix="$HOME/.local"
root="$prefix/lib/collab-for-git"
bin="$prefix/bin/git-collab"
mkdir -p "$prefix/bin" "$root"
if [ -L "$bin" ]; then
    case "$(readlink "$bin")" in
        "$root"/build.*/MacOS/git-collab) ;;
        *) fail "Existing $bin belongs to another installation. Leaving it unchanged." ;;
    esac
elif [ -e "$bin" ]; then
    fail "Existing $bin left unchanged."
fi
tmp=$(mktemp -d "$root/build.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
if [ -n "${COLLAB_ARCHIVE:-}" ]; then
    cp "$COLLAB_ARCHIVE" "$tmp/cli.tar.gz"
fi
cd "$tmp"
if [ ! -f cli.tar.gz ]; then
    curl --proto '=https' --proto-redir '=https' -fsSL --retry 3 "$url" -o cli.tar.gz
fi
printf '%s  cli.tar.gz\n' "$sha" | shasum -a 256 -c -
tar -xzf cli.tar.gz
rm cli.tar.gz
for file in MacOS/git-collab MacOS/git-collab-rtc Frameworks/*.dylib; do
    codesign --verify --strict "$file"
done
./MacOS/git-collab help >/dev/null
ln -s "$tmp/MacOS/git-collab" new-link
trap - EXIT HUP INT TERM
mv -fh new-link "$bin"
echo "Installed $bin"
case ":$PATH:" in
    *":$prefix/bin:"*) ;;
    *) echo 'Add ~/.local/bin to your PATH with  export PATH="$HOME/.local/bin:$PATH"' ;;
esac
echo "Run git collab start in your checkout."
)
