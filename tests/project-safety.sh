#!/bin/sh
set -eu
export PATH="$PWD:$PATH" GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=Test GIT_AUTHOR_EMAIL=a@b GIT_COMMITTER_NAME=Test GIT_COMMITTER_EMAIL=a@b
tmp=$(mktemp -d)
ap= bp=
cleanup() {
    for pid in "$ap" "$bp"; do
        if test -n "$pid"; then kill "$pid" 2>/dev/null || true; wait "$pid" || true; fi
    done
    rm -rf "$tmp"
}
trap cleanup EXIT
ready() {
    for i in $(seq 1 120); do
        if git collab status > /dev/null 2>&1; then return; fi
        sleep .05
    done
    exit 1
}
cd "$tmp"
git collab init a
cd a
git-collab --foreground > ../a.log 2>&1 & ap=$!
ready
printf hello | git collab splice /note 0 0
test "$(cat note)" = hello
if git rev-parse --verify HEAD >/dev/null 2>&1; then exit 1; fi
git add note
git commit -qm first
git collab barrier
git collab stop
wait "$ap"
ap=
git clone -q --no-local . ../b
cd ../b
git config collab.peer "$tmp/a"
git-collab --foreground > ../b.log 2>&1 & bp=$!
ready
cd ../a
git-collab --foreground > ../a.log 2>&1 & ap=$!
ready
# The old empty bootstrap and new HEAD bootstrap are deliberately incompatible.
printf A > note
git collab barrier
sleep 1
test "$(cat ../b/note)" = hello
cd ../b
git collab stop
wait "$bp"
bp=
# The original peer was created on an unborn branch. A new clone of its
# first commit can join explicitly without replaying that commit as an edit.
git clone -q --no-local ../a ../late
cd ../late
git-collab daemon --join empty --peer ../a > ../late.log 2>&1 & bp=$!
ready
for i in $(seq 1 120); do
    if git collab status | grep -q joining=0; then break; fi
    sleep .05
done
test "$(cat note)" = A
test "$(git show :note)" = hello
git collab stop
wait "$bp"
bp=
cd ../a
git collab stop
wait "$ap"
ap=
cd ../b
# Lock-held Git changes must not be published. Reject a stale tree token
# after release, then reject tracked symlinks without touching the target.
git-collab --foreground > ../b.log 2>&1 & bp=$!
ready
tree=$(git collab view)
touch .git/index.lock
printf changed > note
if git collab barrier 2>/dev/null; then exit 1; fi
rm .git/index.lock
git collab barrier
if printf stale | git collab splice /note 0 0 "$tree" 2>/dev/null; then exit 1; fi
test "$(cat note)" = changed
git collab stop
wait "$bp"
bp=
printf sentinel > ../outside
mv note saved
ln -s ../outside note
if git-collab daemon > ../fail.log 2>&1; then exit 1; fi
test "$(cat ../outside)" = sentinel
echo 'ok  unborn branch, incompatible bases, index lock, stale edit and symlink rejection'
