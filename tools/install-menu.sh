#!/bin/sh
# Install a verified, already built local bundle. Leave existing software alone.
set -eu
src=${1:?Supply the path printed by tools/build-menu.py}
dest="$HOME/Applications/Collab Menu.app"
cmd="$HOME/.local/bin/git-collab"
codesign --verify --deep --strict "$src"
test -x "$src/Contents/MacOS/git-collab"
for path in "$dest" "$cmd"; do
    if test -e "$path" || test -L "$path"; then
        echo "Refusing to replace $path" >&2
        exit 1
    fi
done
mkdir -p "$HOME/Applications" "$HOME/.local/bin"
ditto "$src" "$dest"
codesign --verify --deep --strict "$dest"
ln -s "$dest/Contents/MacOS/git-collab" "$cmd"
echo "Installed $dest and $cmd"
open "$dest"
