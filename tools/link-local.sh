#!/bin/sh
# Link the checkout build so the CLI can still find its matching connector.
set -eu
bin=${1:-"$HOME/.local/bin"}
src=$(pwd -P)/git-collab
test -x "$src"
mkdir -p "$bin"
dest=$bin/git-collab
if [ -L "$dest" ] && [ "$(readlink "$dest")" = "$src" ]; then
    echo "Already linked $dest"
elif [ -e "$dest" ] || [ -L "$dest" ]; then
    echo "Refusing to replace $dest" >&2
    exit 1
else
    ln -s "$src" "$dest"
    echo "Linked $dest"
fi
case :$PATH: in
    *:"$bin":*) ;;
    *) echo "Add $bin to PATH to use git collab in other checkouts." ;;
esac
