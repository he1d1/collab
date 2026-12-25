#!/bin/sh
# Optional mount over a running native repository daemon.
set -eu
. ./tests/mount-platform.sh
bin=$PWD/git-collab
dir=$(mount_tmpdir)
mkdir "$dir/view"
daemon=
cleanup() {
    if mountpoint -q "$dir/view"; then fusermount3 -u "$dir/view" || return; fi
    if test -n "$daemon"; then
        kill "$daemon" 2>/dev/null || true
        wait "$daemon" || true
    fi
    if ! mountpoint -q "$dir/view"; then rm -rf "$dir"; fi
}
trap cleanup EXIT
git init -q -b main "$dir/repo"
cd "$dir/repo"
printf original > note
git add note
git -c user.name=a -c user.email=a@b commit -qm seed
before=$(git rev-parse HEAD)
"$bin" daemon & daemon=$!
wait_for() {
    for i in $(seq 1 150); do
        if "$@"; then return; fi
        sleep .05
    done
    echo "timeout waiting for $*" >&2
    exit 1
}
ready() { "$bin" status >/dev/null 2>&1; }
wait_for ready
"$bin" mount "$dir/view"
test "$(cat "$dir/view/note")" = original
printf edited > "$dir/view/note"
mkdir "$dir/view/new"
printf added > "$dir/view/new/file"
"$bin" barrier
test "$(cat note)" = edited
test "$(cat new/file)" = added
git add note
printf terminal > note
"$bin" barrier
test "$(cat "$dir/view/note")" = terminal
test "$(git show :note)" = edited
test "$(git rev-parse HEAD)" = "$before"
test "$("$bin" travel HEAD --cat /note)" = original
"$bin" restore HEAD
test "$(cat "$dir/view/note")" = original
test ! -e "$dir/view/new"
test ! -e new/file
"$bin" restore --undo
test "$(cat "$dir/view/note")" = terminal
test "$(cat "$dir/view/new/file")" = added
test "$(git show :note)" = edited
echo 'ok  mounted snapshot, shared restore and undo'
printf TX > "$dir/input"
"$bin" batch /note 0 0 "$dir/input" /new/file 0 0 "$dir/input"
test "$(cat "$dir/view/note")" = TXterminal
test "$(cat "$dir/view/new/file")" = TXadded
"$bin" compact
op=$("$bin" log --limit 1 | cut -d' ' -f1)
"$bin" undo "$op"
test "$(cat "$dir/view/note")" = terminal
test "$(cat "$dir/view/new/file")" = added
mv "$dir/view/new/file" "$dir/view/renamed"
op=$("$bin" log --limit 1 | cut -d' ' -f1)
printf '!' | "$bin" splice /renamed 5 0
"$bin" undo "$op"
test "$(cat "$dir/view/new/file")" = added!
echo 'ok  compact, atomic batch and undo rename with a subsequent edit' 
fusermount3 -u "$dir/view"
detached() { "$bin" status | grep -q mounted=0; }
wait_for detached
printf '!' | "$bin" splice /note 8 0
test "$(cat note)" = terminal!
"$bin" mount "$dir/view"
test "$(cat "$dir/view/note")" = terminal!
"$bin" stop
wait "$daemon"
daemon=
test "$(git rev-parse HEAD)" = "$before"
test "$(git show :note)" = edited
echo 'ok  optional FUSE attach, staging, terminal write, detach, reattach and shutdown'
