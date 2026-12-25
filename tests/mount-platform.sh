# Shared checks for disposable mountpoints. Never remove a mounted view.
if test "$(uname -s)" = Darwin; then
    mountpoint() {
        mount | grep -Fq " on $2 ("
    }
    fusermount3() {
        /sbin/umount "$2"
    }
    # Avoid /var aliases when comparing with mount(8).
    mount_tmpdir() { mktemp -d /private/tmp/collab-view.XXXXXXXX; }
else
    mount_tmpdir() { mktemp -d; }
    command -v mountpoint >/dev/null
    command -v fusermount3 >/dev/null
fi
