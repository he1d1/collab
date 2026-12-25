#!/bin/sh
# Published with a versioned source URL and checksum by package-source.sh.
(
set -eu
url='@ARCHIVE_URL@'
sha='@SHA256@'
fail() { echo "Collab: $*" >&2; exit 1; }
[ "$(uname -sm)" = "Darwin arm64" ] || fail "This installer requires Apple Silicon. See README for Linux."
xcode-select -p >/dev/null 2>&1 || fail "Install Apple Command Line Tools first (xcode-select --install)."
command -v brew >/dev/null || fail "Install Homebrew first (https://brew.sh)."
for dep in libgit2 openssl@3 python@3.12; do
    [ -d "$(brew --prefix)/opt/$dep" ] || fail "Run brew install libgit2 openssl@3 python@3.12 first."
done
prefix="$HOME/.local"
root="$prefix/lib/collab-for-git"
bin="$prefix/bin/git-collab"
mkdir -p "$prefix/bin" "$root"
if [ -L "$bin" ]; then
    case "$(readlink "$bin")" in
        "$root"/source.*/git-collab) ;;
        *) fail "Existing installation at $bin left unchanged." ;;
    esac
elif [ -e "$bin" ]; then
    fail "Existing installation at $bin left unchanged."
fi
dir=$(mktemp -d "$root/source.XXXXXXXX")
trap 'rm -rf "$dir"' EXIT
trap 'exit 1' HUP INT TERM
cd "$dir"
curl --proto '=https' --proto-redir '=https' -fsSL --retry 3 "$url" -o source.tar.gz
printf '%s  source.tar.gz\n' "$sha" | shasum -a 256 -c -
tar -xzf source.tar.gz --strip-components 1
rm source.tar.gz
echo 'Building the CLI and WebRTC locally. This can take a few minutes.'
python="$(brew --prefix)/opt/python@3.12/bin/python3.12"
"$python" -m venv .venv
export PATH="$dir/.venv/bin:$PATH"
python -m pip install 'cmake>=3.18,<4'
make rtc-deps
make -j4 MACFUSE=0 rtc
./git-collab help >/dev/null
./git-collab-rtc 2>&1 | grep -qi usage || fail "WebRTC connector failed to start."
ln -s "$dir/git-collab" new-link
trap - EXIT HUP INT TERM
mv -fh new-link "$bin"
echo "Installed $bin"
case ":$PATH:" in
    *":$prefix/bin:"*) ;;
    *) echo 'Add ~/.local/bin to PATH with  export PATH="$HOME/.local/bin:$PATH"' ;;
esac
echo 'Run git collab start inside a checkout.'
)
