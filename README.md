# Collab for Git®

Live editing for ordinary Git repositories on Linux and macOS. A background daemon handles the
move-tree CRDT, byte rope, durable operation log and replication. Start with your
regular checkout and editor. FUSE and the local edit API are optional. A bare clone can run as an
always-online peer without a checkout or mount.

**You decide what goes into a Git commit.** The live files converge. Each clone has
its own staging area, current branch and HEAD. Peers exchange the commits you make
and keep separate remote-tracking refs. A collaborator can receive your unstaged
edits, even if you never commit them.

Prototype for small, trusted projects. Try disposable clones first and keep a backup.
A peer can change files that your tools execute. Only connect people and machines
you trust with write access and the history of the active branch.

## Install on Apple Silicon

Install Apple Command Line Tools and Homebrew first. The installer downloads
[the source preview](https://github.com/he1d1/collab/releases/tag/v0.19.0-preview.2),
verifies the archive against the SHA-256 in the script, then builds the CLI
and WebRTC locally. No Apple account, sudo or filesystem extension is needed.

```sh
brew install libgit2 openssl@3 python@3.12
curl -fsSL https://github.com/he1d1/collab/releases/download/v0.19.0-preview.2/install.sh | sh
export PATH="$HOME/.local/bin:$PATH"
git collab help
```

You can also download and inspect `install.sh` before running it.
The installer uses a private build directory under `~/.local/lib/collab-for-git`
and links the CLI into `~/.local/bin`. It leaves unrelated installations alone.
Keep that bin directory on PATH. Old build directories remain available for
active sessions. For the optional [menu app](#macos-menu-bar), build from a
checkout. The release contains source only.

## Build

### macOS

The native checkout daemon, CLI and WebRTC connector run on Apple Silicon.
Install the Apple Command Line Tools and Homebrew first. From the source directory,
use the following commands for a new build.

```sh
brew install libgit2 openssl@3 python@3.12
make demo
export PATH="$PWD:$PATH"
git collab help
```

[Setup](tools/setup-demo.sh) creates or reuses a local `.venv`, installs
missing Python dependencies and builds the pinned WebRTC library in `.rtc`
if needed. It chooses Python 3.12 when available. Set `PYTHON` to another
Python 3.11+ executable before first setup. No extension or signing team
is needed. For just the local daemon, run `make MACFUSE=0`.

[The demo](tools/demo.py) creates two temporary clones and a loopback rendezvous
server. It connects via a private WebRTC invite, shuts down signaling, exchanges
edits, checks both indexes and HEADs, restarts the daemons and runs Git fsck.
It does not print the invitation. Run `. .venv/bin/activate` for the Python tests.

With Ghostty in `/Applications`, run `.venv/bin/python tools/ghostty-demo.py`
to type at the end of a shared note in two live windows. Enter adds a newline,
Backspace removes the last character, Ctrl-S stages locally and Ctrl-U clears
the shared note. Ctrl-D ends the session and discards both disposable clones.
Use `--guided` for the slower walkthrough. The live demo sends appends through
the daemon. Normal editors share files when saved.

For a persistent command, `make MACFUSE=0 link-local` creates a symlink to
this build under `~/.local/bin` and refuses to overwrite an existing installation.
Keep the checkout in place and the bin directory on PATH. Use `BINDIR=...`
to select a different destination. Remove the symlink to uninstall.

macFUSE is optional. The build detects its libfuse3 headers under
`/usr/local/include/fuse3`. Use `make MACFUSE=0 rtc` to build without it.
See [native FSKit](#native-fskit-extension-on-macos) and [macFUSE on macOS](#macfuse-on-macos) before attempting a mount.

### Linux

Use Linux with a recent libfuse3 (3.14+ for the tests), libgit2, zlib
and OpenSSL libcrypto. The daemon uses OpenSSL EVP to compute the
existing Git blob digest incrementally during checkpoint transfer.
The default build links libfuse3. Running without a mount needs no access to
`/dev/fuse`. From the source directory on Debian or Ubuntu, run

```sh
sudo apt-get install build-essential pkg-config git python3 fuse3 libfuse3-dev libgit2-dev zlib1g-dev libssl-dev
make -j4
export PATH="$PWD:$PATH"
git collab help
```

Git finds the `git-collab` executable on PATH. Keep this PATH in any additional
shells. With `collab.signaling` configured, `git collab` starts a private session
and prints an invite. Without that setting it starts the local daemon.
Use `git collab daemon [DIR]` to start without issuing an invitation, or
`git collab init DIR` for a new repository.

## Invite a collaborator

Run this in Alice's checkout with the WebRTC connector installed.

```sh
git collab start
```

The command prints a private, single-use link and returns the terminal.
The session keeps running when you close the terminal. Share the entire link
privately. Anyone with it can request write access. Avoid previews, logs and
public issue trackers. The hosted join page reads the fragment in the browser
and can open Collab Menu. Pasting directly into the CLI avoids browser history.

Explicit `start` defaults to `wss://collab.heidi.codes` and uses
`stun:stun.cloudflare.com:3478` for this endpoint unless `collab.stun` is
set. TURN relay credentials remain opt-in via `COLLAB_TURN_FILE`.
For bare `git collab` to issue hosted links, set
`git config --local collab.signaling wss://collab.heidi.codes` once.
Without configuration the shorthand stays local. To test entirely locally,
run `python3 tools/rendezvous.py` with Python 3.11+ and `websockets>=14,<17`,
then set `git config --local collab.signaling ws://127.0.0.1:8765` in Alice's
clone. Loopback links are for the CLI. Remote endpoints require WSS.

Bob needs a clean checkout on the same branch at Alice's **starting commit**.
The CLI checks the branch and commit, rejects staged, unstaged and untracked
changes, and checks again after approval. It never switches branches, clones
a repository or resets files to make a join work. Use a separate clone if
the current one has work in progress.

```sh
git collab join -
```

Paste the link at the prompt. This keeps the credential out of shell history
and command arguments. `git collab join 'LINK'` also works. Both commands return before approval. Bob reviews the
branch and host key and approves first. Alice compares the displayed guest key with Bob's
`git collab id` through a trusted channel and approves. Anyone who obtains
the link can learn the branch name and starting commit and request access.
Approval grants two-way write access, including tracked working changes and
the branch's Git history. Peers see each other's commits. Each person
controls their own index and local HEAD.

In each clone, open Collab Menu or run `git collab status`. Pending requests
include a key and a one-time request ID. Use `git collab approve REQUEST`
or `git collab decline REQUEST` with that ID. Look for matching `session` IDs,
`links=1`, and `sync=acked`. The `peers` field lists connected replica IDs.
An acknowledgement covers the current operation set among connected peers.
`sync=offline` means no peer is connected, including while waiting for a guest.
Use `git collab invite` to retrieve an outstanding link. Use
`git collab pause` and `git collab resume` for the background invite
connection. Local editing continues and in-flight changes may still arrive.
Use `git collab stop` in each clone when done. For diagnostics use
`git collab doctor`, `git collab --foreground start` or
`git collab --foreground join -`. Explicit `git collab daemon` stays in the foreground.

### macOS menu bar

After building RTC, run `make menu` with an Apple Development signing
identity. Pass the printed app path to `sh tools/install-menu.sh`.
The installer uses `~/Applications` and `~/.local/bin` and refuses to
replace existing files. Put `~/.local/bin` first on PATH to use the bundled CLI.
Run `git collab menu` to open the app. Start session chooses a checkout
and copies the invite. Join from clipboard or open a hosted invitation
and choose a clean checkout. Review both approvals, then check for
**Direct · Synced** or **Relay · Synced**. Approval notifications are
optional under More. Quitting the menu leaves sessions running.
The app uses ordinary checkouts and needs no filesystem extension.

### Invite lifetime and recovery

- Each start creates a fresh two-person session. The default invite lasts
  ten minutes. Set `git config --local collab.inviteTTL 120` for two minutes
  (allowed range 1–86400 seconds). Once Alice approves, the ticket is spent.
  Expiry and explicit host refusal stop the connector and leave local editing
  available. Stop the daemon and start again for a fresh link.
- `git collab start --yes` automatically approves the first eligible guest
  with the link. `git collab join - --yes` skips the guest confirmation.
  Reserve these options for trusted automation.
- The URL fragment holds the host's fresh public key, expiry and a random
  guest credential. The connector authenticates the initial WebRTC channel
  with these keys. The guest proves possession of its own persistent key by
  signing the invitation details and fresh connection challenges. Reconnects
  use that key and the session's host key while both processes are alive,
  even after the invitation expires. Restarting either process ends automatic
  reconnect. The existing signaling protocol sees opaque room IDs, connection
  metadata and signed WebRTC descriptions. Branch details, operations and
  files travel on the encrypted data channel.
- A clone runs one daemon at a time. Each private session has its own store,
  Antimatter ledger and replication scope. Configured `collab.peer` targets are
  skipped. Starting another private session on the same branch seeds it from
  the current checkout, including tracked edits. Previous CRDT archives stay
  on disk. The branch selector points to the newest session for `log`,
  `travel`, and recovery with `git collab daemon`. There is no archive picker
  yet. Use separate clones for simultaneous sessions and keep backups.

## Try two local peers

This example starts both daemons in the background in one shell. Local connections
require the same user account. Linux uses an abstract control socket. macOS
uses short Unix socket paths in a private per-user directory under `/private/tmp`. One dialer
suffices for two-way sync.

```sh
demo=$(mktemp -d)
cd "$demo"
git init -q -b main alice
printf 'hello\n' > alice/note
git -C alice add note
git -C alice -c user.name=Alice -c user.email=a@example.net commit -qm seed
git clone -q --no-local alice bob
git collab daemon alice >alice.log 2>&1 & a=$!
git collab daemon bob --peer alice >bob.log 2>&1 & b=$!
until git collab status alice 2>/dev/null && git collab status bob 2>/dev/null
do
    kill -0 "$a" "$b" || break
    sleep .1
done
printf 'hello from Alice\n' > alice/note
git collab barrier alice
```

Once Bob receives the edit, `cat bob/note` shows the new text and
`git -C bob show :note` still prints `hello`. Replication is asynchronous.
Make an intentional commit and inspect Bob's tracking refs after it arrives.

```sh
git -C alice add note
git -C alice -c user.name=Alice -c user.email=a@example.net commit -qm greeting
git -C bob branch -r
git -C bob log --all --graph --oneline --decorate
git collab stop bob
git collab stop alice
wait "$a" "$b"
```

To remember a local target, run `git config --local --add collab.peer /absolute/path/to/alice`
inside Bob's clone. A daemon retries while the target is offline. Use independent
clones. Copying a running replica's Git directory duplicates its private identities.

## Starting and joining a branch

For the manual daemon workflow in clones without an invite session, the first start pins the current branch name and initial commit as the collaboration
scope. An unborn branch uses an empty base. Base files are imported deterministically
so independent clones get identical byte and tree anchors. Local staged and
unstaged differences are then compared with the imported files. The real index
is only read. A new replica at the same starting commit needs no flags.

**If the host has committed since starting**, get `base=` from its
`git collab status` and make a fresh clean clone at the host's current HEAD.
Supply that original base on the clone's **first** start. For example, with
Alice's daemon running, use

```sh
base=$(git collab status alice | sed -n 's/^base=//p')
case "$base" in 0000000000000000000000000000000000000000) base=empty ;; esac
git clone --no-local alice late
git collab daemon late --join "$base" --peer alice
```

The base commit must exist in the clone. Use `--join empty` if collaboration
started before the first commit. When the base differs from HEAD, the daemon
waits for a direct peer with the same HEAD and an acknowledged operation history.
Keep the checkout clean until `git collab status late` reports `joining=0`.
This avoids replaying committed edits twice. Waiting survives restart. If the
host advances during setup, use a fresh clone at the new tip. Different branches
or original bases cannot sync. A pinned base cannot be changed by a later flag.

For a headless replica use `git clone --bare --no-local alice archive.git` and
`git collab daemon archive.git --join "$base" --peer alice`. Bare repositories
skip worktree reconciliation. Their live files can be read and edited through
the daemon. The bare branch itself stays under Git's control.

## What is shared

| Action | Result |
| --- | --- |
| Save a tracked file in the checkout | The daemon watches for changes, compares content and executable mode, and publishes the edit. A native rename can become deletion and creation. |
| Create an untracked file | Local by default. `git add` introduces it to the tracked set. `--untracked` also discovers new non-ignored files. Review secrets before enabling it. |
| Edit through FUSE, the API or a peer | Shared immediately through the engine. Already shared paths remain in scope even if untracked or ignored locally. Ignore rules only govern discovery. |
| Stage, unstage or partially stage | Local. Other peers see the shared working files. They cannot see how you divided changes in the index until you commit. |
| Commit | Send the active branch tip and missing Git objects to directly connected peers. No automatic Git commit, checkout, merge or branch advance on receipt. |
| Amend, reset or rebase | A non-fast-forward update preserves the previous received tip under `refs/collab/history/<peer>/<oid>`. Changes to the shared files can propagate. |
| Stash or pop | The stash ref stays local. The resulting tracked worktree changes are shared. |
| Switch branches | A daemon is pinned to one branch. A detected switch or detached HEAD stops it. Start a new daemon on the target branch. |

Each sender has a ref under `refs/remotes/collab-<peer>/<branch>`. Concurrent
commits survive on distinct refs. Inspect them with ordinary Git and decide when
to merge. Git packs are verified by libgit2 and can omit history reachable from
a known ancestor. The current limit is 128 MiB per transfer. Fetch larger histories
using ordinary Git. Tags, unrelated branches and stash refs are outside this
exchange. Live CRDT operations propagate across multiple hops. Git tips are only
advertised by their originating peer to direct neighbors.

### Guarding Git operations

Use `git collab git` to run a foreground Git command while the daemon is
active. Examples for a disposable checkout include

```sh
git collab git stash push -m "before testing"
git collab git stash pop --index
git collab git merge feature
git collab barrier
```

The wrapper first requests a local barrier, then takes an exclusive advisory
lock on the checkout directory and runs Git with that lock held. Reconciliation
pauses during the command, including temporary detached HEADs. The wrapper
passes Git's exit status through. A permanent branch switch ends the pinned
daemon. Start a new one on the destination branch.

After a conflict, inspect `git status` and use ordinary Git to resolve,
continue or abort the operation. The wrapper needs a successful barrier to
start, so it cannot start while reconciliation is paused for a conflict.
Afterwards use `git collab barrier` to scan the checkout and checkpoint the
local operation log. A barrier does **not** wait for the network.

The guard coordinates the local daemon only. Other editors and machines can
still write. Coordinate with peers before rewriting history or discarding
work. Resulting file changes, including resets, are shared. For unguarded
multi-step commands, stop the daemon and wait for it to exit first. Recognized
Git lock files, in-progress operations and conflicted indexes also pause
reconciliation. Avoid background jobs that inherit the lock.

## Local clients and FUSE3

Run these commands inside a repository with an active daemon. Paths in the edit
API start at the shared root. Splice offsets and lengths count bytes. Stdin can
contain arbitrary binary data. A splice at offset zero removing zero bytes can
create a file in an existing directory. To append to an existing regular
file, use `printf 'more' | git collab splice /note end 0`. The daemon resolves
the end offset while applying the operation. This requires the M17 CLI and
daemon. Numeric byte offsets remain compatible with earlier releases.

```sh
git collab status
git collab op-heads
tree=$(git collab view)
git collab read /note
printf 'Hi ' | git collab splice /note 0 0 "$tree"
git collab barrier
```

The optional final argument checks the whole shared tree ID at application time.
If any file changed, a stale edit fails. Read a new tree and content and recompute
your edit. Omitting the token applies offsets to the current view. `status`
reports branch, base, Git HEAD, mount and join state, and operation counts.
`op-heads` reports causal tips. `view` returns a private Git tree ID.

To attach the daemon's optional FUSE view, use an empty directory outside the
checkout and its Git directory. Run Git commands in the native checkout.

```sh
view=$(mktemp -d)
git collab mount "$view"
ls "$view"
# Linux
fusermount3 -u "$view"
# On macOS use /sbin/umount "$view" instead.
git collab stop
```

One mount per daemon. Detaching leaves sync running. The daemon handles FUSE,
client edits and remote changes through a single writer. The supervised peer
process handles networking. The CLI is the simplest integration point for
editors and tools. [control.h](src/control.h) and [control.c](src/control.c)
define the same-UID control API. Version 6 uses magic `GCL6`,
native C layouts and a socket scoped to the Git directory's device and inode.
Rebuild local clients and daemon together. This ABI is for local use only.

### Native FSKit extension on macOS

The experimental [CollabFS extension](macos/CollabFS.m) provides a second mounted
view using Apple's [FSKit](https://developer.apple.com/documentation/fskit/).
It bypasses macFUSE entirely. The Swift entry point and Objective-C callbacks
pass filesystem requests to the existing C writer. The path resource is a
private directory containing same-user named pipes. It gives the extension no
Git command interface. The daemon owns the checkout and repository.

Build with the macOS 27 SDK. The host app and extension target macOS 26 or
later. The following commands need no signing team.

```sh
make MACFUSE=0 rtc
sh tools/build-fskit.sh --unsigned
make MACFUSE=0 test-fskit
```

The test drives the adapter in-process with FSKit objects and substitutes for
the system directory packer and read buffer. It uses two disposable clones,
real daemons and local peer sync. The test checks both directions, hidden Git
metadata, directory pagination, stale operations, open handles after deletion,
binary data and unchanged staging and HEAD. It does not exercise Finder,
sandboxed pipe access or kernel caching. Run the signed demo below for those.

Use an Apple development team with the
[FSKit Module capability](https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.developer.fskit.fsmodule).
Register the Mac with that team in Xcode. Set `DEVELOPMENT_TEAM` to its ID
if the first local Apple Development certificate belongs to another team.
Provisioning can register development identifiers and create profiles.
Build products default to local Xcode DerivedData because a synced Desktop
can add Finder metadata that breaks signing. Override with `COLLAB_DERIVED_DATA`.

```sh
sh tools/build-fskit.sh --provision
open "${COLLAB_DERIVED_DATA:-$HOME/Library/Developer/Xcode/DerivedData/CollabFS-local}/Build/Products/Debug/Collab for Git.app"
# Enable CollabFS in System Settings under File System Extensions.
.venv/bin/python tools/demo.py --fskit
```

For manual testing, run `git collab fskit "$view"` in a running checkout
with an empty directory outside the repository. Without an argument it
prints the private resource path for diagnostics. Use `/sbin/umount "$view"`
before stopping the daemon. The implementation supports regular files and
directories, with a 64 MiB file limit. Links and extended attributes are
unsupported. Use disposable data. On arm64 macOS 27 beta (26A5368g) a signed
mount passed bidirectional WebRTC, same-size edits, changing file lengths,
binary writes, rename discovery by directory listing, deletion, unmount,
restart and strict Git checks. The extension checks for changes every
100 ms and retires stale items to refresh cached file sizes. An open handle
can delay the refresh. A path looked up before its creation can still appear
missing after a peer creates it. This beta rejected directory cache invalidation.
The demo enumerates the directory before opening the new name. Interrupted
mount recovery and live caching on macOS 26 remain unverified. Prefer the
native checkout for everyday work.

### macFUSE on macOS

**Known issue on build 26A5368g of macOS 27.0.** Both macFUSE 5.5.0
FSKit modules terminate during volume activation with an unrecognized
`activateWithOptions:replyHandler:` selector. This also occurs with the
standard libfuse3 event loop. Native checkout sync and WebRTC work independently.
A failed attach returns an error and leaves the running daemon unmounted.
The callback tests exercise open handles and binary I/O without a live mount.

On a compatible Mac, install [macFUSE](https://macfuse.github.io/) with the
libfuse3 SDK and enable its file system extensions in System Settings. Run
`make MACFUSE=1 rtc`, then `.venv/bin/python tools/demo.py --mount` to exercise
Bob's mounted view. The adapter uses the [FSKit backend](https://github.com/macfuse/macfuse/wiki/FUSE-Backends)
and does not need reduced startup security. FSKit has no pollable FUSE
descriptor. A receiver passes each request to the daemon's single writer.
The CLI waits for the mount to appear in the mount table. Linux continues
to poll its FUSE descriptor and send invalidation notifications.

FSKit lacks the FUSE notification API. macFUSE 5.5 also documents
[limitations on remote size changes, flush and fsync](https://macfuse.github.io/2026/10/17/macfuse-5.5.0.html).
Use `git collab barrier` to check for errors before a Git transition.
Mounted file operations, detach and cache coherence still need a live test
on a compatible macOS build.

## Collaboration history and time travel

Every recorded operation stays in the branch's private history, including
edits that never make it into a Git commit. For example, after a bad automated
edit, find the last good version and inspect it without disturbing anyone.

```sh
git collab log --limit 20
git collab log --author Alice
git collab travel --before 10m --cat /src/main.c
preview=$(git collab travel --before 10m)
diff -ru "$preview/src" src
```

The directory is a private copy under `/tmp`, with read-only files and no
`.git`. It stays on disk until you remove it. The live session continues.
You can also inspect history from a stopped replica in its current branch.
The offline view ends at the last recorded operation, including recovered
journal entries. Offline inspection does not import new edits from disk.

### Reading the log

Each row starts with a 32-digit hexadecimal operation ID, followed by UTC
author time, writer ID, author label, operation and path. Edits show byte
counts inserted and deleted. Restores include the target tree ID. Paths are
shown in deterministic replay order. Concurrent renames can make them differ
from the path someone saw locally. Entries are sorted by descending logical
clock and writer ID. This is a causal ordering, so concurrent edits can appear
in a different order from wall-clock time.

The daemon reads `collab.author` at startup, falling back to Git's `user.name`
and then the writer ID. Set a display name before starting a daemon if you
want to avoid sharing your Git name.

```sh
git config --local collab.author 'Alice'
```

Names are self-reported, limited to 127 bytes and replicated with operations.
They identify the daemon's configured user. Tools using that same daemon
share the label. Filter with `--author` and an exact name or 16-digit writer
ID. Imported base entries have the label `import`. A native checkout can
coalesce multiple saves into one recorded edit. The log records the resulting
filesystem operations, without shell commands or process identities.

### Selecting a snapshot

| Selector | Meaning |
| --- | --- |
| A full operation ID from `log` | The operation and its complete causal ancestry. Later arrivals of concurrent edits cannot change this result. |
| `--before 10m` | Operations authored up to the cutoff, their dependencies and the initial base. Units are `s`, `m`, `h`, `d`. Clock skew and late arrivals can affect time queries. |
| `HEAD`, `HEAD~2`, a commit SHA, branch or tag | The native Git commit's exact tree. Staged or unstaged differences may have existed when it was committed. |
| `snapshot:<tree-id>` | A retained private snapshot on this replica and branch. |
| `--live` | Export the latest recorded view, including concurrent tips. Available with `travel`. |
| `--undo` | The backup from the last local restore that changed the tree. |

With `--cat /PATH`, travel writes one file's raw bytes to stdout. Otherwise
it prints the directory to stdout and two identifiers to stderr. The
`snapshot:` token pins the selected result locally, including a time-based
query. The `live=` value records the current tree for a guarded restore.

### Publishing and undoing a restore

**Restore replaces the entire shared file tree and propagates to connected
peers.** It leaves native HEAD, refs and staging alone. To recover a single
file, inspect it with `travel` and copy it from the preview into the checkout.
For a whole-tree restore, you can keep the exact snapshot you reviewed and
guard against intervening changes.

```sh
# Substitute the two values from the travel output, without the live= prefix.
git collab restore "snapshot:$snapshot_id" --if-tree "$live_id"
git collab log --limit 5
git collab restore --undo
```

You can also use `git collab restore HEAD` or `git collab restore --before 10m`
directly. A running daemon is required. Every restore checks that the live
tree still matches the one seen at the beginning of the command. The optional
`--if-tree` extends that check to an earlier preview. An offline peer may
still send concurrent edits after a restore.

The daemon checks the target and conflicting private files, pins a backup,
then plans all changes on a private copy. A nonempty restore is one shared
transaction with one log entry and one causal ID. It covers paths, empty
CRDT directories, file bytes and executable bits. It cannot recover inode
identity, arbitrary POSIX permissions or mtimes. File/directory type swaps
and synthetic collision aliases are unsupported.

A successful restore prints the restored and previous snapshot tokens.
`restore --undo` checks that the last restore's result is still current,
protecting later edits. Inspect the backup with `git collab travel --undo`
if that check fails. A prepared local receipt records the before and after
trees and a fingerprint of the exact operation. Recovery promotes it only
if the recovered journal or archive contains that operation. An aborted
restore leaves the previous receipt available.

### Batching edits

With the daemon running, supply one or more groups of four arguments.
Each names a path from the shared root, a byte offset, a byte count to
remove and a local regular file containing the replacement bytes.

```sh
printf 'one' > /tmp/collab-first
printf 'two' > /tmp/collab-second
git collab batch --if-tree "$live_id" \
  /first.txt 0 3 /tmp/collab-first \
  /second.txt 0 3 /tmp/collab-second
```

Offsets apply in order. Omit `--if-tree` to guard against changes since
the command began. A stale tree or invalid step aborts the plan. Each
file is limited to 64 MiB and a transaction to 96 MiB including step
headers. Keep input files outside the shared checkout.

Restores, batches and selective undos use a single checksummed journal
frame and replicate as a single record. Recovery discards an incomplete
tail. Each daemon or FUSE request sees the state before or after the
transaction. Separate reads can straddle a commit. Use `travel --live`
for a consistent multi-file snapshot. The daemon updates the ordinary checkout
one path at a time. A projection or checkpoint error may arrive after the
transaction is durable. Check `git collab log` before retrying. Multiple
independent writes by an editor or shell do not form a batch automatically.

### Consistent native checkout reads

For a short read-only command that needs several files from the ordinary
checkout, use the daemon's checkout guard.

```sh
git collab with-checkout -- git diff
git collab with-checkout -- sh -c 'cat first.txt second.txt'
```

The wrapper requests a barrier, takes a shared lock on the checkout
directory and runs the command with the lock held. The daemon preflights
paths before projecting a changed tree, takes an exclusive lock during
reconciliation and records a durable `projection.pending` marker before
installing files. On restart it completes the update using the last common
image and the recovered CRDT. If a file now differs from both images,
it stops for conflict resolution. A guarded command refuses an incomplete
projection.

The lock is advisory. Ordinary programs that ignore it can observe individual
renames and can still write. Keep guarded commands short. They can delay
sync, and daemon calls that need reconciliation can return `EAGAIN` while
the command or an inheriting child holds the lock. For a long build, use
a separate snapshot from `git collab travel --live`.

### Selective undo

```sh
git collab log --limit 10
git collab undo "$operation_id"       # full 32-digit ID from the first column
git collab undo --author Alice        # alternatively, her latest eligible change
```

Undo publishes a GR05 cancellation referencing the selected operation.
The log keeps both records. Replaying a causal cut suppresses cancelled
effects, preserving original byte identities and hidden anchors. If Alice
inserts `123` and Bob inserts `*` inside it, undoing Alice's insertion
leaves Bob's `*`. Undoing a rename retains later edits to the file.

If two disconnected peers undo the same deletion, both cancellations stay
in history and the original text becomes visible once. Other deletions of
the same bytes still apply. An observed repeat is rejected. To reverse
a cancellation, use its own ID. Another active cancellation of the original
operation can still suppress it. Old GR04 compensating edits retain their
original meaning.

Use a 16-digit writer ID with `--author` when names overlap. Author selection
skips the imported base, undo records and previously targeted changes.
Undo may refuse to hide a newly created node that later changes depend on.
HEAD and the staging area stay local.

### Checkpoints, compaction and retention

```sh
git collab checkpoint
git collab compact
GIT_COLLAB_TRACE=1 git collab travel "$operation_id" --cat /first.txt
```

The daemon checkpoints journal entries into the private Git archive.
The maintenance interval is the larger of 128 records and one eighth of
the current record count. Small histories get a compressed local cache
at the next safe Git checkpoint once this interval has elapsed. Large
imports get an initial cache. The eight largest cached prefixes are
retained locally. Startup and historical queries can reuse a compatible
prefix and replay the remaining operations. Historical queries verify
that the entire prefix belongs to the requested history. Trace output
shows the selected prefix. A cancellation in the subsequent history can
require a full replay. Missing or corrupt caches fall back to earlier
caches or the archive.

Once enough new records have accumulated since the last compaction, an
Antimatter acknowledgement can trigger automatic compaction. The daemon
checks the branch scope and writer vector. From 4,096 records onward, a
worker prepares and verifies the new archive and cache. The daemon
discards the result if the base changed or new writes arrived. Publishing
the result, retiring runs and cleaning up loose objects can still pause
writes. Manual `compact` runs synchronously without waiting for a wave.
An offline writer can still return.

1. The daemon can release fully hidden rope runs as soon as the log is
   durable. It writes a new private root containing the current tree and
   segmented GA01 operation lists. It drops per-batch journal envelopes,
   intermediate checkout trees and redundant chain proofs. Writer proofs
   are reconstructed from the preceding operation at the wire boundary.
2. A fresh replay must match every operation ID, fingerprint and the live
   tree before the private ref switches. Native Git commits, refs, index
   and pinned collaboration snapshots stay intact.
3. The active state releases the reversible move log and compacts its
   rope storage. Partially visible runs keep their original coordinates.
   Late concurrent writers can trigger reconstruction of retired anchors
   from the archive.
4. With exclusive access, the daemon runs Git prune in the branch's private
   bare store to reclaim unreachable loose objects. A concurrent history
   reader or missing system Git defers cleanup until a later compaction.
   Packed objects and objects reachable from other refs can remain.

This keeps the history of edits, including superseded and concurrent
operations. Conflict resolution is recomputed when necessary. Storage
still grows with the operation list, index, retained node identities and
pinned snapshots. Full verification and selective undo can take time
proportional to history. Compaction is not secure erasure. Back up the
entire stopped replica and avoid external writes to private stores.

### Memory and local scratch space

At 16,384 records, the daemon tries to move the sorted operation index
into an unlinked, preallocated scratch file in the private repository.
The file supports late insertions and disappears when its last user
closes it. Scans release completed blocks from the process working set.
Linux can still keep those pages in the filesystem cache.

Budget **about 145 MiB of temporary disk per million operations per
open index** on x86-64, rounded up to a multiple of 16,384 records.
During a background compaction the live writer, worker and verifier
can each have an index. History queries can open additional indexes.
If allocation fails, the daemon falls back to the heap. On tmpfs the
scratch file itself uses memory. Keep space available for journal
and Git writes.

Large local caches use GCS4, with independently compressed and verified
record blocks. This release still reads GCS3. M13 can ignore GCS4 and
rebuild from Git. The GA01 archive, GS01 transfer format and operation
formats are unchanged. Cache generation, full replay, undo and joining
a peer can still use significant transient memory.

The rope uses 32-bit positions within each file's run and span arrays.
Up to eight inserted bytes fit inside a run. Compaction packs survivors
in place and can release large arrays to the OS. A file can hold up to
4,294,967,295 runs and the same number of spans, subject to available
memory and the existing file size limits.

### Joining from a checkpoint

Two compatible 64-bit little-endian project daemons with GR05 enabled
can negotiate GS01 via GAP1 level 6. A fresh replica with no local edits
can receive a compressed snapshot once the source has at least 64
operations beyond the Git import. The recipient checks the scope,
advertised writer vector, digest, tree and state structure, rebuilds its
operation index and publishes the result only if its local base still
matches. The snapshot includes the retained operation history for
time travel and undo. Its size grows with that history.

M15 keeps the GS01 format compatible with M14. The sender calculates
the unpacked byte count from the operation index and state serializer,
then streams the records and state into zlib. It releases its compressed
output mapping after handing the packet to the networking process.
The receiver first checks the complete zlib stream, declared length
and Git digest in 64 KiB chunks. A second pass processes one GA01
segment at a time and reads the state directly from the decompressor.

Both peers still buffer a complete **compressed** packet. Normal segments
are at most 1 MiB. An indivisible edit or transaction can require a larger
segment. The live state, cache write, Git objects and networking process
also consume memory. See [initial sync measurements](PERFORMANCE.md)
for the distinction between daemon startup and joining.

**Use this with trusted writers.** The recipient skips historical edit
replay, so these checks cannot prove that the supplied state is exactly
what replay would produce. To require ordinary operation transfer, run
`git config --local collab.bootstrap false` and restart the daemon.
Older peers, ineligible histories and snapshots exceeding the 128 MiB
packet or 512 MiB unpacked limit use operation transfer automatically.

### Record versions and upgrades

The GAP1 greeting negotiates record versions. This build reads GR02
(M8/M9), GR03 (M10/M11), GR04 (transactions) and GR05 (cancellations).
Ordinary edits default to GR03 with author time and display name. GR02
uses writer IDs and the original event timestamp, which can be a user-set
mtime. An incompatible peer pauses at the affected page. Upgrade and
reconnect to resume from the last compatible writer cursor.

**Back up the stopped private store before upgrading.** Older binaries
cannot open a GA01 archive after its first compaction. The record cap
controls peer compatibility only. Choose the setting for the oldest peer
and restart the daemon.

```sh
git config --local collab.recordVersion 3    # ordinary edits
git config --local collab.recordVersion 4    # also batch and restore
git config --local collab.recordVersion 5    # also selective undo (default)
```

The cap does not rewrite existing history. Old short greetings are assumed to support GR03. Use
version 2 for GR02-only peers before writing newer records. Local peer
connections retry a short greeting on an early disconnect. When initiating
WebRTC with an older binary, set `git config --local collab.legacyHandshake true`
and unset it after upgrading. The legacy `gitrope` workflow still writes GR02.

## Direct WebRTC

The optional connector uses libdatachannel's C API. Build it alongside the
main executable. The dependency script verifies the pinned libdatachannel
v0.25.0 source archive and builds it in `.rtc/`. Keep the build in place or
relink after moving it. The commands below are for Linux. On macOS use the
[macOS build instructions](#macos). With a compatible library installed, use
`make rtc RTC_PREFIX=/usr/local` instead.

```sh
sudo apt-get install cmake g++ libssl-dev curl unzip python3-venv
make rtc-deps && make rtc
```

On the introduction server use Python 3.11+ and a TLS certificate for its host.

```sh
python3 -m venv .venv
.venv/bin/pip install 'websockets>=14,<17'
.venv/bin/python tools/rendezvous.py --host 0.0.0.0 --port 8765 \
    --cert fullchain.pem --key privkey.pem
```

For loopback testing, run the script with no arguments and use
`ws://127.0.0.1:8765`. For [invites](#invite-a-collaborator), the CLI manages the connector.

### Manual key exchange

Start a daemon on each machine with the same branch and
original base. Obtain each replica's public key with `git collab id`. Exchange
and verify the 64-character keys through a trusted channel. In a second shell
on **each** side, set the signaling URL and run the connector with the other
side's public key. Replace the example hostnames with your own services.

```sh
git config --local collab.signaling wss://signal.example.org:8765
git config --local collab.stun stun:stun.example.org:3478
git collab connect "$OTHER_PUBLIC_KEY"
```

The STUN setting is optional. You can also pass the signaling URL and optional
STUN URL after the key. The connector signs session descriptions. The signaling
server handles introductions only. An established channel can continue after
that server stops. Keep the connector running while collaborating.

### Optional TURN relay

By default both peers require a direct connection. To allow ICE to use UDP
TURN when a direct route fails, configure **both** peers before launching
`git collab`, `join` or `connect`. Each person supplies a local file outside
the checkout with one line of the form `turn:USER:PASSWORD@HOST:PORT`.
Use a DNS name or IPv4 address, a numeric port and percent-encoded credentials
for characters outside letters, digits and `._~-`. The bundled backend
supports UDP TURN. TCP and TLS TURN URLs are rejected.

```sh
chmod 600 "$HOME/.config/collab/turn"
export COLLAB_TURN_FILE="$HOME/.config/collab/turn"
```

Supply an absolute path to a regular file owned by the current user. The
connector reads it at startup and rejects symlinks and group or other access.
Keep credentials out of invites, Git config and command arguments. Restart
after rotating credentials. A TURN server forwards encrypted packets and
can observe network metadata. It must remain available for a relayed session.

For a diagnostic run set `COLLAB_RELAY_ONLY=1` on both sides. The connector
requires both selected candidates to be relays before admitting the session.
Some ICE implementations discover a peer-reflexive route even with relay
advertising enabled. This check can then fail. It is not an IP privacy
guarantee. Unset the variable to restore ordinary ICE route selection.

## Storage and limitations

- Private logs, Git checkpoints and a projection index live in
  `.git/collab/<store-key>.git/` or the equivalent under a bare Git directory.
  Manual stores use the branch hash. Private stores use a key derived from
  the branch and session. The `<branch-hash>.session` file selects that store.
  The peer ledger and private signing key use the existing `gitrope.am` and
  `gitrope.rtc.key` names. Private sessions keep the ledger inside their store.
  The signing key stays in the native Git directory. Protect them. Ordinary clones
  do not include this data. Back up the stopped replica to retain uncommitted
  collaboration history. Compaction preserves the archive.
- Worktree reconciliation compares disk and CRDT files with their last common
  image. If both changed differently it refuses to overwrite and reports the
  path. Save local work outside the checkout before recovering. Check stderr
  for displaced files retained under `.git/collab/edit-*`. A multi-file
  checkout update interrupted by a crash resumes on startup. Concurrent writes through an already
  open native file descriptor can race replacement. Prefer the guarded API or
  FUSE for coordinated writes.
- The daemon watches tracked and shared paths with inotify on Linux and
  FSEvents on macOS. Periodic macOS audits yield between batches of 128 paths.
  Watch failures, queue overflow and
  `--untracked` can require full scans. A native save becomes one
  replacement of the differing byte range. Intermediate saves may be
  coalesced. A barrier always does a full comparison. On macOS, paths that resolve
  to a different spelling on disk (case or Unicode aliases) are refused.
- Use regular files up to 64 MiB and standard SHA-1 Git repositories. Keep
  the checkout and Git directory on one filesystem supporting atomic exchange and
  exclusive rename (`renameat2` on Linux or `renameatx_np` on macOS). Symlinks,
  hardlinks, submodules, sparse checkout, filters,
  LFS, linked worktrees and file-to-directory conversions are unsupported.
  Empty directories are only meaningful in the live filesystem.
- The original `gitrope` and `gitrope-rtc` executable names remain available
  for the [legacy bare-store workflow](LEGACY.md). Keep legacy stores separate
  from ordinary repositories. There is no automatic conversion of their history.

## Verification

```sh
make test          # CRDT, journal recovery, replication, native Git and simulation
make mount-test    # requires working system mounts, including attach and detach
make simulate      # longer randomized convergence run
make stress        # four-replica simulations and a two-minute network split
make bench         # two local checkouts, 1,000 files, 30 edits
make scale         # million-operation fixture, late join and return edit
# After the optional RTC build and Python environment setup above
PATH="$PWD/.venv/bin:$PATH" make test-rtc
PATH="$PWD/.venv/bin:$PATH" make test-m17
PATH="$PWD/.venv/bin:$PATH" make test-m18 test-m19
make bench BENCH_ARGS="--native --files 10000 --samples 40 --pause-ms 200"
```

`make test-m18` includes M17, [projection crash tests](tests/recovery.py),
[offline C edits](tests/concurrent_edits.py), [TURN](tests/turn.py) and
reconnection after a real transport timeout. The loopback TURN fixture needs
the libjuice sources and static library from `make rtc-deps`. It restricts
incoming relay traffic to other allocations. Run `make test-recovery` for
the offline checks alone. On a Mac with the signed extension enabled,
`.venv/bin/python tests/mounted.py` tests Vim, missing-name caching and
remount. A `KNOWN LIMIT` message means the name was stale until remount.

`make test-m17` combines the [source checkout workflow](tests/workflow.py),
[terminal interaction](tests/typing.py) and [impaired WebRTC link](tests/link.py).
Vim and clang-format checks report a skip if the executables are unavailable.
Use `DEVELOPER_DIR=/Applications/Xcode-beta.app/Contents/Developer` with the
beta Xcode toolchain to let xcrun find clang-format. The network test builds
a separate connector that binds ICE to loopback and advertises the local
test socket before signing. Its Python forwarder delays and drops real UDP
datagrams. It does not modify the production connector or system networking.

For a manual editor check after the RTC build, run
`.venv/bin/python tests/editors.py`. Open Alice's printed file in VS Code
and Bob's in Zed. Follow the prompts to save 17, 42 and 99 in turn. Check
that each clean editor reloads the other clone's change. Close both files
before pressing Enter for strict Git checks and cleanup. This passed on
macOS with signaling stopped. Unsaved editor buffers remain local.

See [performance measurements and test methodology](PERFORMANCE.md) for
workload sizes, memory use, trade-offs and shorter runs.

[Checkpoint tests](tests/checkpoint.c) compare GS01 output with libgit2
and zlib, reject malformed lengths, trailing data and corrupted streams,
and exercise an edit larger than a normal archive segment.

[Index tests](tests/index.c) exercise late insertion, record relocation
and disk allocation failure. [The scale test](tests/scale.py) also checks
cache corruption and recovery in the normal test suite.

See [project.py](tests/project.py) for concurrent commits, retained peer history,
late join, bare replicas and Git transitions, [project-safety.sh](tests/project-safety.sh)
for refusal cases, [history.py](tests/history.py) for causal snapshots and recovery,
[transactions.py](tests/transactions.py) for journal cuts, selective undo,
cache recovery and mixed versions, and [daemon-mount.sh](tests/daemon-mount.sh) for FUSE integration.

Set `GIT_COLLAB_OLD` to the absolute path of a GR03 binary and
`GIT_COLLAB_M11` to a GR04 binary for cross-release tests. By default
the suite uses current daemons with the corresponding record caps.

### Invite integration tests

`make test-rtc` includes [the invitation tests](tests/invites.py). Run
`python3 tests/invites.py --reconnect` to also suspend a peer through the
30-second transport timeout and verify catch-up after the invite expires.
These tests use loopback signaling and real local WebRTC channels. Internet
hole punching depends on the networks and STUN configuration.

## Attribution

Collab for Git is an independent project. The Git Project does not sponsor or endorse it.
Git is a registered trademark of Software Freedom Conservancy, Inc. in the United States.
