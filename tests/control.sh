#!/bin/sh
# Run the production control loop without a kernel mount.
set -eu
tmp=$(mktemp -d)
a=$tmp/a.git
b=$tmp/b.git
c=$tmp/c.git
left=
right=
watch=
stop() {
    if test -n "$1"; then
        kill -KILL "$1" 2>/dev/null || true
        wait "$1" 2>/dev/null || true
    fi
}
cleanup() {
    stop "$watch"
    stop "$left"
    stop "$right"
    rm -rf "$tmp"
}
trap cleanup EXIT
ready() {
    for i in $(seq 1 100); do
        if ./gitrope status "$1" >/dev/null 2>&1; then return; fi
        kill -0 "$2"
        sleep .03
    done
    exit 1
}

./gitrope init "$a"
./tests/suite base "$a"
git clone --bare --no-local -q "$a" "$b"
git clone --bare --no-local -q "$a" "$c"
before=$(git -C "$a" rev-parse HEAD)
./tests/suite serveA "$a" & left=$!
./tests/suite serve "$b" & right=$!
ready "$a" "$left"
ready "$b" "$right"
if ./gitrope check "$b" >/dev/null 2>&1; then exit 1; fi
# No staged objects or ref updates are needed to make the operation durable.
a_objects=$(git -C "$a" count-objects -v)
b_objects=$(git -C "$b" count-objects -v)
./gitrope stream "$b" "$a"
./gitrope stream "$b" "$a"
cmp "$a/gitrope.wal" "$b/gitrope.wal"
test -s "$b/gitrope.wal"
test "$a_objects" = "$(git -C "$a" count-objects -v)"
test "$b_objects" = "$(git -C "$b" count-objects -v)"
test "$before" = "$(git -C "$b" rev-parse HEAD)"
stop "$right"
right=
./gitrope check "$b"
recovered=$(git -C "$b" rev-parse HEAD)
test "$(git -C "$b" show HEAD:note)" = Abcdef
./tests/suite serve "$b" & right=$!
ready "$b" "$right"
echo 'ok  operation-only delivery, duplicate and receiver crash without staging objects'
./gitrope pull "$b" "$a"
staged=$(git -C "$b" rev-parse HEAD)
test "$recovered" = "$staged"
test "$(git -C "$b" show HEAD:note)" = Abcdef
# The source created the actual commit without publishing any refs.
test "$(git -C "$a" show "$staged:note")" = Abcdef
test "$(git -C "$a" for-each-ref --format='%(objectname)' refs/heads/)" = "$before"
test "$before" = "$(git -C "$a" rev-parse HEAD)"
./gitrope status "$a" | grep 'pending=1 heads=1'
./gitrope pull "$b" "$a"
test "$staged" = "$(git -C "$b" rev-parse HEAD)"
# Echoing the staged tip back cannot flush the original writer.
./gitrope sync "$a" "$b"
./gitrope status "$a" | grep 'pending=1 heads=1'
test "$before" = "$(git -C "$a" rev-parse HEAD)"
test -s "$a/gitrope.wal"
stop "$left"
left=
./gitrope check "$a"
test "$staged" = "$(git -C "$a" rev-parse HEAD)"
stop "$right"
right=
printf 'ok  pulled a durable open batch twice, crashed sender, recovered identical Git tip\n'

./tests/suite serveB "$a" & left=$!
./tests/suite serveC "$b" & right=$!
ready "$a" "$left"
ready "$b" "$right"
base=$(git -C "$a" rev-parse HEAD)
a_objects=$(git -C "$a" count-objects -v)
b_objects=$(git -C "$b" count-objects -v)
./gitrope exchange "$a" "$b"
./gitrope status "$a" | grep 'pending=2 heads=1 op_heads=2'
./gitrope status "$b" | grep 'pending=2 heads=1 op_heads=2'
tips=$(./gitrope op-heads "$a")
test "$tips" = "$(./gitrope op-heads "$b")"
./gitrope exchange "$b" "$a"
test "$a_objects" = "$(git -C "$a" count-objects -v)"
test "$b_objects" = "$(git -C "$b" count-objects -v)"
test "$base" = "$(git -C "$a" rev-parse HEAD)"
test "$base" = "$(git -C "$b" rev-parse HEAD)"
# Kill both daemons with concurrent operations still in their journals.
stop "$left"
left=
stop "$right"
right=
./tests/suite serve "$a" & left=$!
./tests/suite serve "$b" & right=$!
ready "$a" "$left"
ready "$b" "$right"
test "$tips" = "$(./gitrope op-heads "$a")"
test "$tips" = "$(./gitrope op-heads "$b")"
test "$(git -C "$a" show HEAD:note)" = "$(git -C "$b" show HEAD:note)"
echo 'ok  concurrent operation exchange without Git writes and recovery of both causal tips'
./gitrope sync "$a" "$b"
./gitrope status "$a" | grep 'pending=0 heads=2'
first=$(./gitrope status "$a")
test "$first" = "$(./gitrope status "$b")"
./gitrope sync "$b" "$a"
test "$first" = "$(./gitrope status "$a")"
stop "$left"
left=
stop "$right"
right=
test "$(./gitrope tree "$a")" = "$(./gitrope tree "$b")"
git -C "$a" fsck --strict --no-dangling
git -C "$b" fsck --strict --no-dangling
printf 'ok  concurrent pending edits, duplicate sync, two durable heads and matching trees\n'

# The third replica only has the common base. Exercise copying packed
# objects and all heads, including the non-main pin, through the driver.
git -C "$a" repack -adq
./tests/suite serve "$a" & left=$!
./tests/suite serve "$c" & right=$!
ready "$a" "$left"
ready "$c" "$right"
./gitrope pull "$c" "$a"
test "$first" = "$(./gitrope status "$c")"
stop "$left"
left=
./tests/suite serveA "$a" & left=$!
ready "$a" "$left"
./gitrope pull "$c" "$a"
test "$(git -C "$c" show -s --format=%P HEAD)" = "$(echo "$first" | sed 1d | paste -sd ' ' -)"
stop "$left"
left=
stop "$right"
right=
test "$(./gitrope heads "$a")" = "$(./gitrope heads "$c")"
git -C "$c" fsck --strict --no-dangling
echo 'ok  packed history, concurrent head transfer and a pending multi-parent checkpoint'

# Divergent writers under watch should communicate before either flushes.
base=$(git -C "$a" rev-parse HEAD)
./tests/suite serveB "$a" & left=$!
./tests/suite serveC "$c" & right=$!
ready "$a" "$left"
ready "$c" "$right"
./gitrope watch "$a" "$c" 25 & watch=$!
for i in $(seq 1 120); do
    if ./gitrope status "$a" | grep -q 'pending=2 heads=1 op_heads=2' &&
       ./gitrope status "$c" | grep -q 'pending=2 heads=1 op_heads=2'; then break; fi
    sleep .03
done
./gitrope status "$a" | grep 'pending=2 heads=1 op_heads=2'
test "$(./gitrope op-heads "$a")" = "$(./gitrope op-heads "$c")"
test "$base" = "$(git -C "$a" rev-parse HEAD)"
test "$base" = "$(git -C "$c" rev-parse HEAD)"
kill "$watch"
wait "$watch"
watch=
echo 'ok  watch exchanges both pending writers without advancing either Git branch'
