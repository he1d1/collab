#!/bin/sh
set -eu
. ./tests/mount-platform.sh
export GIT_PAGER=cat
if test "$(uname -s)" != Darwin && ! test -c /dev/fuse; then
    echo 'mount test needs /dev/fuse' >&2
    exit 1
fi
tmp=$(mount_tmpdir)
tmp=$(cd "$tmp" && pwd)
mnt=$tmp/mnt
repo=$tmp/demo.git
mkdir "$mnt"
cleanup() {
    if mountpoint -q "$mnt"; then
        fusermount3 -u "$mnt" || return
    elif test -n "${pid:-}"; then
        kill "$pid" 2>/dev/null || true
    fi
    if test -n "${pid:-}"; then wait "$pid" || true; fi
    rm -rf "$tmp"
}
trap cleanup EXIT
./gitrope init "$repo"
start_mount() {
    ./gitrope mount "$repo" "$mnt" &
    pid=$!
    for n in $(seq 1 100); do
        if mountpoint -q "$mnt"; then break; fi
        kill -0 "$pid"
        sleep .05
    done
    mountpoint -q "$mnt"
}

stop_mount() {
    fusermount3 -u "$mnt"
    wait "$pid"
    pid=
}

start_mount
mkdir "$mnt/dir"
printf abc > "$mnt/dir/note"
mv "$mnt/dir" "$mnt/docs"
printf def >> "$mnt/docs/note"
test "$(cat "$mnt/docs/note")" = abcdef
test "$(git -C "$repo" show HEAD:docs/note)" = abcdef
test "$(ls -A "$mnt")" = docs
truncate -s 2 "$mnt/docs/note"
test "$(cat "$mnt/docs/note")" = ab
# Exercise the Git object stream across multiple chunks with a binary file.
dd if=/dev/zero of="$mnt/docs/big" bs=65536 count=3 2>/dev/null
printf 'xyz' | dd of="$mnt/docs/big" bs=1 seek=65535 conv=notrunc 2>/dev/null
git -C "$repo" show HEAD:docs/big > "$tmp/blob"
cmp "$tmp/blob" "$mnt/docs/big"
test "$(wc -c < "$tmp/blob")" -eq 196608
rm "$mnt/docs/big"
stop_mount
git clone -q --bare --no-local "$repo" "$tmp/peer.git"
printf A | ./gitrope splice "$repo" /docs/note 0 1
printf B | ./gitrope splice "$tmp/peer.git" /docs/note 1 1
git -C "$repo" fetch -q "$tmp/peer.git" main:refs/peers/other
./gitrope merge "$repo" refs/peers/other
parents=$(./gitrope heads "$repo")
test "$(printf '%s\n' "$parents" | wc -l)" -eq 2
start_mount
test "$(cat "$mnt/docs/note")" = AB
printf '!' >> "$mnt/docs/note"
test "$(git -C "$repo" show HEAD:docs/note)" = 'AB!'
test "$(git -C "$repo" cat-file -p HEAD | sed -n 's/^parent //p')" = "$parents"
rm "$mnt/docs/note"
rmdir "$mnt/docs"
stop_mount
./gitrope check "$repo"
git -C "$repo" fsck --strict --no-dangling

# A directory-only change has no regular-file FLUSH. Kill our temporary
# daemon with a journal outstanding, then remount to recover the rename.
start_mount
mkdir "$mnt/before"
mv "$mnt/before" "$mnt/recovered"
test -s "$repo/gitrope.wal"
kill -KILL "$pid"
wait "$pid" 2>/dev/null || true
pid=
fusermount3 -u "$mnt"
start_mount
test -d "$mnt/recovered"
test ! -e "$mnt/before"
test ! -s "$repo/gitrope.wal"
git -C "$repo" cat-file -e HEAD:recovered
stop_mount
git -C "$repo" fsck --strict --no-dangling
