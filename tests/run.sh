#!/bin/sh
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
tmp=$(cd "$tmp" && pwd)
export GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null
export GIT_AUTHOR_NAME=test GIT_AUTHOR_EMAIL=test@localhost
export GIT_COMMITTER_NAME=test GIT_COMMITTER_EMAIL=test@localhost

operations=$PWD/tests/operations
mkdir "$tmp/ops"
(cd "$tmp/ops" && "$operations")
./tests/control.sh
./tests/durability "$tmp/recovery"
git -C "$tmp/recovery" fsck --strict --no-dangling

./gitrope init "$tmp/local"
./tests/suite local "$tmp/local"
./gitrope check "$tmp/local"
git -C "$tmp/local" fsck --strict --no-dangling
printf 'ok  rope, codec, file handles, reload and stale writer\n'

left=$tmp/left.git
right=$tmp/right.git
./gitrope init "$left"
./tests/suite base "$left"
# Twelve mutations, one checkpoint and the initial empty root.
test "$(git -C "$left" rev-list --count HEAD)" = 2
test "$(git -C "$left" show HEAD:.gitrope | head -c4)" = GD04
git clone -q --bare --no-local "$left" "$right"
# Three fully independent writers, including nested inserts within one run.
git clone -q --bare "$left" "$tmp/third"
./tests/suite third "$tmp/third"
./tests/suite left "$left"
./tests/suite right "$right"
expected=
for order in abc acb bac bca cab cba; do
    dest=$tmp/$order
    git clone -q --bare "$left" "$dest"
    git -C "$dest" fetch -q "$left" main:refs/peers/a
    git -C "$dest" fetch -q "$right" main:refs/peers/b
    git -C "$dest" fetch -q "$tmp/third" main:refs/peers/c
    git -C "$dest" update-ref refs/heads/main "$(git -C "$dest" merge-base refs/peers/a refs/peers/b)"
    ./tests/suite order-$order "$dest"
    result=$(./gitrope heads "$dest"; ./gitrope tree "$dest")
    if test -z "$expected"; then expected=$result; fi
    test "$result" = "$expected"
done
three=$(./gitrope heads "$dest")
printf '!' | ./gitrope splice "$dest" /renamed 7 0
test "$three" = "$(git -C "$dest" cat-file -p HEAD | sed -n 's/^parent //p')"
test "$(git -C "$dest" show HEAD:renamed)" = 'aBc!dEf!'
printf 'ok  three concurrent heads, all six arrival orders and three-parent write\n'


# Fetch both pre-merge tips before either side integrates the other.
git -C "$left" fetch -q "$right" main:refs/peers/right
git -C "$right" fetch -q "$left" main:refs/peers/left
original=$(git -C "$left" rev-parse HEAD)
./tests/suite warm-left "$left"
./tests/suite warm-right "$right"
test "$original" = "$(git -C "$left" rev-parse HEAD)"
test "$(./gitrope heads "$left")" = "$(./gitrope heads "$right")"
test "$(git -C "$left" config gitrope.replica)" != "$(git -C "$right" config gitrope.replica)"
tree=$(./gitrope tree "$left")
test "$tree" = "$(./gitrope tree "$right")"
for repo in "$left" "$right"; do
    git -C "$repo" fsck --strict --no-dangling
    ./gitrope check "$repo"
    test "$(./gitrope heads "$repo" | wc -l)" -eq 2
    test "$(git -C "$repo" rev-list --all --merges --count)" = 0
    test "$(git -C "$repo" cat-file -t HEAD:.gitrope)" = blob
done
show() { git -C "$left" show "$(./gitrope tree "$left"):$1"; }
exists() { git -C "$left" cat-file -e "$tree:$1" 2>/dev/null; }
if exists a; then
    exists a/b
    ! exists b || exit 1
else
    exists b/a
fi
test "$(show renamed)" = aBcdEf
test "$(show anchor)" = '!z'
! exists other || exit 1
case "$(show overlap)" in 0LEFTRIGHT4|0RIGHTLEFT4) ;; *) exit 1;; esac
case "$(show tail)" in startLEFTRIGHT|startRIGHTLEFT) ;; *) exit 1;; esac
alias_name=$(git -C "$left" ls-tree --name-only "$tree" | grep '^\.gitrope-')
case "$(show same)$(show "$alias_name")" in LEFTRIGHT|RIGHTLEFT) ;; *) exit 1;; esac
tip=$(git -C "$left" rev-parse HEAD)
./gitrope merge "$left" refs/peers/right
test "$(git -C "$left" rev-parse HEAD)" = "$tip"
printf 'ok  bidirectional merge, cycle, name collision, deleted anchor and idempotence\n'

# GC and bare clone must preserve every concurrent tip, even without peer refs.
git -C "$left" update-ref -d refs/peers/right
git -C "$left" gc --quiet
git clone -q --bare --no-local "$left" "$tmp/copy.git"
test "$(./gitrope heads "$tmp/copy.git")" = "$(./gitrope heads "$left")"
test "$(./gitrope tree "$tmp/copy.git")" = "$tree"
parents=$(./gitrope heads "$left")
printf '<>' | ./gitrope splice "$left" /renamed 3 0
test "$(git -C "$left" cat-file -p HEAD | sed -n 's/^parent //p')" = "$parents"
test "$(./gitrope heads "$left")" = "$(git -C "$left" rev-parse HEAD)"
test "$(git -C "$left" cat-file -s HEAD:.gitrope)" -eq 238 # previous fingerprint, count and two operation parents
test "$(show renamed)" = 'aBc<>dEf'
./gitrope splice "$left" /renamed 3 2 </dev/null
test "$(show renamed)" = 'aBcdEf'
# A second round with overlapping histories must not duplicate shared edits.
git -C "$right" fetch -q "$left" main:refs/peers/left
./gitrope merge "$right" refs/peers/left
test "$(./gitrope tree "$right")" = "$(./gitrope tree "$left")"
git -C "$right" gc --quiet
./gitrope check "$right"
# A valid Git commit containing files that disagree with its log must be rejected.
bad_tree=$(git -C "$left" ls-tree HEAD | grep -v 'renamed$' | git -C "$left" mktree)
bad_commit=$(git -C "$left" commit-tree "$bad_tree" -p HEAD -m foreign)
if ./gitrope merge "$left" "$bad_commit" 2>/dev/null; then exit 1; fi
test "$(./gitrope tree "$left")" = "$(./gitrope tree "$right")"
printf 'ok  splice, repeated sync, repacked objects and foreign commit rejection\n'

# The middle move is delivered last to early. Its lower timestamp means
# the cycle-forming move must now be reconsidered and accepted.
early=$tmp/early.git
late=$tmp/late.git
middle=$tmp/middle.git
./gitrope init "$early"
./tests/suite base "$early"
git clone -q --bare "$early" "$late"
./tests/suite early "$early"
git clone -q --bare "$early" "$middle"
./tests/suite middle "$middle"
./tests/suite late "$late"
git -C "$early" fetch -q "$late" main:refs/peers/late
./gitrope merge "$early" refs/peers/late
git -C "$early" cat-file -e "$(./gitrope tree "$early"):b/a"
git -C "$early" fetch -q "$middle" main:refs/peers/middle
./tests/suite reconsider "$early"
git -C "$early" cat-file -e "$(./gitrope tree "$early"):a/b"
git -C "$late" fetch -q "$middle" main:refs/peers/middle
./gitrope merge "$late" refs/peers/middle
test "$(./gitrope tree "$early")" = "$(./gitrope tree "$late")"
printf 'ok  out-of-order move re-enables a previously rejected operation\n'

# Two writable copies using the same replica ID must fail on incompatible
# operations at the same Lamport clock, leaving the previous view intact.
git clone -q --bare "$right" "$tmp/duplicate"
git -C "$tmp/duplicate" config gitrope.replica "$(git -C "$right" config gitrope.replica)"
printf 'l' | ./gitrope splice "$right" /renamed 0 1
printf 'r' | ./gitrope splice "$tmp/duplicate" /renamed 0 1
git -C "$right" fetch -q "$tmp/duplicate" main:refs/peers/duplicate
before=$(./gitrope heads "$right")
if ./gitrope merge "$right" refs/peers/duplicate 2>/dev/null; then exit 1; fi
test "$before" = "$(./gitrope heads "$right")"
test "$(git -C "$right" show HEAD:renamed)" = 'lBcdEf'
printf 'ok  conflicting replica identity rejected without changing the frontier\n'
