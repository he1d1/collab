#!/bin/sh
set -eu
. ./tests/mount-platform.sh
tmp=$(mount_tmpdir)
tmp=$(cd "$tmp" && pwd)
a=$tmp/a.git
b=$tmp/b.git
ma=$tmp/alice
mb=$tmp/bob
mkdir "$ma" "$mb"
ap=
bp=
watch=
writer=
peer_a=
peer_b=
stop_process() {
    if test -n "$1"; then
        kill "$1" 2>/dev/null || true
        wait "$1" 2>/dev/null || true
    fi
}
cleanup() {
    exec 8<&- 9>&-
    stop_process "$peer_a"
    stop_process "$peer_b"
    stop_process "$watch"
    stop_process "$writer"
    for m in "$ma" "$mb"; do
        if mountpoint -q "$m"; then fusermount3 -u "$m" || return; fi
    done
    stop_process "$ap"
    stop_process "$bp"
    if ! mountpoint -q "$ma" && ! mountpoint -q "$mb"; then rm -rf "$tmp"; fi
}
trap cleanup EXIT
eventually() {
    for i in $(seq 1 150); do
        if "$@"; then return; fi
        sleep .05
    done
    echo "timed out waiting for $*" >&2
    exit 1
}
ready() {
    mountpoint -q "$1" && ./gitrope status "$2" >/dev/null 2>&1
}
start_b() {
    ./gitrope mount "$b" "$mb" & bp=$!
    eventually ready "$mb" "$b"
}

./gitrope init "$a"
git clone -q --bare --no-local "$a" "$b"
./gitrope mount "$a" "$ma" & ap=$!
eventually ready "$ma" "$a"
start_b
# Keep a real kernel write handle open across the pull. Reading from A
# would flush the shared journal on close, so only stat the file there.
mkfifo "$tmp/pipe"
cat < "$tmp/pipe" > "$ma/note" & writer=$!
exec 9>"$tmp/pipe"
printf hello >&9
eventually test -s "$ma/note"
# Shell redirection can flush the CREATE while duplicating stdout.
before=$(git -C "$a" rev-parse HEAD)
test "$(git -C "$a" show HEAD:note 2>/dev/null || true)" != hello
test ! -e "$mb/note"
./gitrope pull "$b" "$a"
test "$(cat "$mb/note")" = hello
test -s "$a/gitrope.wal"
test "$before" = "$(git -C "$a" rev-parse HEAD)"
staged=$(git -C "$b" rev-parse HEAD)
# Repeat the transfer in both directions while the file is still open.
test "$(git -C "$a" show "$staged:note")" = hello
./gitrope sync "$a" "$b"
test "$before" = "$(git -C "$a" rev-parse HEAD)"
test -s "$a/gitrope.wal"
printf '!' >&9
stat_size() { if test "$(uname -s)" = Darwin; then stat -f %z "$1"; else stat -c %s "$1"; fi; }
six() { test "$(stat_size "$ma/note")" = 6; }
eventually six
test "$staged" = "$(git -C "$a" rev-parse HEAD)"
exec 9>&-
wait "$writer"
writer=
./gitrope sync "$a" "$b"
test "$(cat "$mb/note")" = 'hello!'
echo 'ok  open writer exported, then continued on top of the same commit'

# Independently extend each operation frontier without touching Git refs.
before=$(git -C "$a" rev-parse HEAD)
mkdir "$ma/left"
mkdir "$mb/right"
./gitrope exchange "$a" "$b"
test -d "$ma/right"
test -d "$mb/left"
test "$(./gitrope op-heads "$a" | wc -l)" -eq 2
test "$(./gitrope op-heads "$a")" = "$(./gitrope op-heads "$b")"
mkdir "$ma/joined"
./gitrope stream "$b" "$a"
test -d "$mb/joined"
test "$(./gitrope op-heads "$a" | wc -l)" -eq 1
test "$(./gitrope op-heads "$a")" = "$(./gitrope op-heads "$b")"
test "$before" = "$(git -C "$a" rev-parse HEAD)"
test "$before" = "$(git -C "$b" rev-parse HEAD)"
# Publish only on A, then stream an operation over divergent Git heads.
cat "$ma/note" >/dev/null
test "$before" != "$(git -C "$a" rev-parse HEAD)"
mkdir "$ma/after"
./gitrope stream "$b" "$a"
test -d "$mb/after"
test "$before" = "$(git -C "$b" rev-parse HEAD)"
./gitrope sync "$a" "$b"
./gitrope sync "$a" "$b"
echo 'ok  concurrent operations, join and streaming across unequal Git heads'

# A direct operation and a second one via watch, with both HEADs unchanged.
before=$(git -C "$a" rev-parse HEAD)
before_b=$(git -C "$b" rev-parse HEAD)
mkdir "$ma/first"
./gitrope stream "$b" "$a"
test -d "$mb/first"
./gitrope watch "$a" "$b" 50 & watch=$!
mkdir "$ma/second"
eventually test -d "$mb/second"
cmp "$a/gitrope.wal" "$b/gitrope.wal"
test -s "$b/gitrope.wal"
test "$before" = "$(git -C "$a" rev-parse HEAD)"
test "$before_b" = "$(git -C "$b" rev-parse HEAD)"
echo 'ok  two operation transfers without publishing a Git checkpoint'

# Keep a local descriptor across a remote rename, overwrite and unlink.
exec 8<"$ma/note"
mv "$mb/note" "$mb/renamed"
eventually test -f "$ma/renamed"
test ! -e "$ma/note"
printf H | dd of="$mb/renamed" bs=1 conv=notrunc 2>/dev/null
capitalized() { test "$(cat "$ma/renamed")" = 'Hello!'; }
eventually capitalized
rm "$mb/renamed"
eventually test ! -e "$ma/renamed"
printf new > "$mb/renamed"
new_file() { test -f "$ma/renamed" && test "$(cat "$ma/renamed")" = new; }
eventually new_file
test "$(cat <&8)" = 'Hello!'
exec 8<&-
echo 'ok  remote rename, same-size overwrite, unlink and name reuse with old descriptor'

# Disconnect a running watch, edit on the other side, then resume.
fusermount3 -u "$mb"
wait "$bp"
bp=
mkdir "$ma/reconnected"
sleep .2
start_b
eventually test -d "$mb/reconnected"
stop_process "$watch"
watch=
mkdir "$ma/x" "$ma/y"
./gitrope sync "$a" "$b"
test -d "$mb/x"
test -d "$mb/y"
# Concurrent moves would form a cycle. Both replicas should reject the
# same move while retaining both appends on the shared rope.
printf A >> "$ma/renamed"
printf B >> "$mb/renamed"
mv "$ma/x" "$ma/y/x"
mv "$mb/y" "$mb/x/y"
./gitrope sync "$a" "$b"
value=$(cat "$ma/renamed")
case "$value" in newAB|newBA) ;; *) exit 1 ;; esac
test "$value" = "$(cat "$mb/renamed")"
if test -d "$ma/x/y"; then
    test -d "$mb/x/y" && test ! -e "$ma/y" && test ! -e "$mb/y" || exit 1
else
    test -d "$ma/y/x" && test -d "$mb/y/x" && test ! -e "$ma/x" && test ! -e "$mb/x" || exit 1
fi
first=$(./gitrope status "$a")
echo "$first" | grep 'pending=0 heads=2'
test "$first" = "$(./gitrope status "$b")"
./gitrope sync "$b" "$a"
test "$first" = "$(./gitrope status "$a")"
test "$first" = "$(./gitrope status "$b")"
# Keep the sender open while a native Antimatter agent on each side
# exchanges the operation and acknowledges the resulting frontier.
./gitrope antimatter "$a" "$b" > "$tmp/a.log" & peer_a=$!
./gitrope antimatter "$b" > "$tmp/b.log" & peer_b=$!
mkfifo "$tmp/second"
cat < "$tmp/second" > "$ma/remote" & writer=$!
exec 9>"$tmp/second"
printf native >&9
visible() { test -f "$mb/remote" && test "$(cat "$mb/remote")" = native; }
eventually visible
tip=$(./gitrope op-heads "$a")
acked() { tail -1 "$1" | grep -q "links=1 fissures=0 .*component=acked .*heads=$tip$"; }
eventually acked "$tmp/a.log"
eventually acked "$tmp/b.log"
test -s "$a/gitrope.wal"
exec 9>&-
wait "$writer"
writer=
stop_process "$peer_a"
stop_process "$peer_b"
peer_a=
peer_b=
echo 'ok  Antimatter acknowledged a live FUSE write before close'
fusermount3 -u "$ma"
wait "$ap"
ap=
fusermount3 -u "$mb"
wait "$bp"
bp=
test "$(./gitrope tree "$a")" = "$(./gitrope tree "$b")"
git -C "$a" fsck --strict --no-dangling
git -C "$b" fsck --strict --no-dangling
echo 'ok  watch reconnect, partitioned edits, cycle, duplicate delivery and cold replay'
