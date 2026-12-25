> This guide covers the legacy gitrope CLI and its special bare stores. For ordinary repositories, use the [Collab for Git guide](README.md). Rebuild all programs together for local protocol version 6.

# gitrope

Gitrope is a single-user Linux FUSE3 filesystem in C. Each replica has a
bare Git repository, a durable write-ahead log (WAL) and an independent
mount. Directory moves and byte edits merge using stable identities.

**Live replication.** Two local mounts can exchange committed
history and durable pending writes while applications keep files open.
Each edit records which operations it observed. Two writers can exchange
concurrent changes while their Git branches stay put, even if they last
checkpointed at different times. [Antimatter peers](#native-antimatter-peers)
relay edits across chains and cycles and acknowledge a shared frontier.
[Direct WebRTC replication](#direct-webrtc-replication) extends this to
other machines with a setup-only signaling server and no relay fallback.
This is a prototype for small, trusted repositories. Keep a separate
backup of important data.

## Build and mount

On Debian or Ubuntu with a recent libfuse3 and libgit2, install the build
dependencies and run the tests. Developed with libfuse 3.17 and libgit2 1.9.
The protocol test uses the custom I/O API in libfuse 3.14 or later.

```sh
sudo apt-get install build-essential pkg-config git python3 fuse3 libfuse3-dev libgit2-dev zlib1g-dev libssl-dev
make
make test           # no mount or special privileges needed
make mount-test     # requires /dev/fuse and permission to mount
make simulate       # longer run, 5 replicas and 2,000 randomized mutation attempts
```

Pick a new repository and a separate, empty mount directory. Run the mount
as your normal user. It stays in the foreground and serves one request at a time.

```sh
./gitrope init alice.git
mkdir mnt
./gitrope mount alice.git mnt
```

In a second shell in the same directory, write through FUSE, read the Git
blob after the file closes and unmount. Wait for the foreground process to
exit before running the offline check. The last command verifies that
replay produces the recorded tree.

```sh
mkdir mnt/docs
printf 'Hello world\n' > mnt/docs/note
git -C alice.git show HEAD:docs/note
git -C alice.git log --oneline
fusermount3 -u mnt
./gitrope check alice.git
```

## Live replication

Use two full bare repositories with shared history. Start from a fresh
directory with the `gitrope` binary and run these in one shell.

```sh
./gitrope init a.git
git clone --bare --no-local a.git b.git
mkdir a b
./gitrope mount a.git a &
pid_a=$!
./gitrope mount b.git b &
pid_b=$!
```

Wait for both mounts to appear. Check both `status` commands succeed before
writing, so a startup failure cannot leave files in an ordinary directory.

```sh
./gitrope status a.git
./gitrope status b.git
printf hello > a/note
./gitrope pull b.git a.git
cat b/note                    # hello
printf A >> a/note
printf B >> b/note
./gitrope exchange a.git b.git
./gitrope op-heads a.git      # two concurrent operations
./gitrope op-heads b.git      # the same operation IDs
cmp a/note b/note             # both read helloAB or both read helloBA
./gitrope sync a.git b.git    # also exchange Git history
./gitrope watch a.git b.git   # foreground, Ctrl-C stops the driver
```

With `watch` running, rename `a/note` in another terminal and look in `b`.
Stop the driver and both mounts remain writable independently. Restart it
to exchange changes made during the partition. After stopping the driver,
clean up in the shell that started the mounts.

```sh
fusermount3 -u a
fusermount3 -u b
wait "$pid_a"
wait "$pid_b"
./gitrope check a.git
./gitrope check b.git
```

| Live command | Behavior |
| --- | --- |
| `status REPO.git` | Print operation counts, Git head IDs and the number of operation heads. |
| `op-heads REPO.git` | List current operation heads in sorted order, including pending edits. |
| `stream DEST.git SOURCE.git` | Send missing operations in one direction, including edits already archived at the source. |
| `exchange A.git B.git` | Send missing operations both ways without requesting a Git snapshot. |
| `pull DEST.git SOURCE.git` | Import the source's visible history into the destination, in one direction. |
| `sync A.git B.git` | Exchange Git history in both directions, including staged pending commits. |
| `antimatter REPO.git [PEER.git ...]` | Run a peer, relay durable operations and track acknowledgements and disconnections. |
| `watch A.git B.git [MS]` | Try streaming first, then exchange Git objects if necessary. Poll every 100 ms by default and retry after a disconnect or remount. |

Give these commands **repository paths**. Both daemons and the driver must
run under the same user in the same Linux network namespace with access to
both repositories. They use an abstract Unix socket per repository and check
peer credentials. Only use trusted local repositories and processes. The
socket protocol uses the local ABI and is private to this build.

**Upgrading from an earlier build** requires restarting both mounts and
the driver together. The control protocol is now version 6. Back up each
repository with its journal before upgrading. This build reads the old
history and recovers old journals. Older writers cannot read new batches.
Avoid switching back after writing with this build.

A round captures each source independently. Writes racing a capture can
require a later round. Earlier successful imports persist if a round stops
partway through. Retrying is safe. `watch` logs connection failures to stderr.

### What crosses between mounts

Only the mount that owns a repository publishes its refs.
Each mount's event loop serializes filesystem requests with control requests.
A separate thread handles the socket and invalidates changed names and all
inode attributes and data after import. File I/O is direct and entry and
attribute timeouts are zero. Inode numbers stay assigned for the lifetime of
the mount. An open descriptor keeps referring to its original file across a
remote move, unlink or replacement. Reopen a directory to start a fresh scan.

### Two independent writers

Start with two synchronized mounts and stop any running driver. Directories
make the difference between operations and commits easy to see because a
directory creation normally leaves the journal open.

```sh
mkdir a/left
mkdir b/right
./gitrope exchange a.git b.git
test -d a/right && test -d b/left
./gitrope op-heads a.git    # two operation IDs
./gitrope status b.git      # both edits are pending
mkdir a/joined
./gitrope stream b.git a.git
./gitrope op-heads b.git    # one new ID that observes both older ones
```

The first two operations are concurrent. Each names the same earlier
frontier as its parents. The next edit on A observes both and records both
IDs. A checkpoint can archive any of these edits without changing their
IDs, their parents or the operation frontier.

Each mount advertises a version vector with the latest operation ID and
fingerprint for each writer. Lamport clocks can skip numbers. An operation
includes the fingerprint of its writer's preceding operation, so a receiver
can verify a shared prefix by checking its last common record. A conflicting
history for the same writer stops the exchange. Always fork with a bare
clone to get a separate replica ID.

The sender follows each writer's missing operations in order and merges
these sequences by Lamport clock and replica ID. It reads the original
encoded records from the WAL or their indexed Git blob offsets. The
receiver verifies the packet checksum, parent IDs, author chain and clocks.
It appends and syncs each missing operation before acknowledging the packet.
An interrupted transfer may leave a durable prefix. Repeating the request
skips exact duplicates. A packet with a missing parent must be retried
after the prerequisite arrives.

`exchange` and `stream` leave ordinary pending work open. A receiver that
previously sealed a batch for an explicit Git export publishes that batch
before extending its history. A file close or fsync can also publish a
checkpoint. The same operations can appear in different Git commits,
in different orders and with overlapping contents. Compare `op-heads`
for the live causal frontier. Compare `heads` after an archive sync and
unmount to check Git ancestry.

`watch` exchanges operations both ways. Once the operation sets match and
both journals are empty it also synchronizes differing Git heads. Use
`sync` explicitly when Git history must travel now. For legacy histories
with different pre-upgrade operation sets or an oversized record, `watch`
can use the Git transfer path. A writer identity conflict always fails.

### Git exchange for pull, sync and watch fallback

The driver copies missing immutable Git objects directly between object
databases, dependencies first.

On the first Git export, the source mount builds a Git commit from its current
in-memory CRDT state and the durable batch. It caches the commit ID and
operation index in memory. The source keeps its refs and WAL unchanged.
The control socket returns the staged commit ID alongside the published
heads. The driver transfers missing objects starting at that commit. Its
parents include all the source heads. This avoids replaying the source's
history and sending a second copy of the journal through the socket.

A successful export seals the batch. Another pull reuses the cached commit.
Receiving that same commit back leaves the writer's journal open. A flush,
a new mutation or an import of new work publishes the cached commit before
proceeding. If publication fails, the sealed batch remains available for
retry. A crash drops the cache and recovery rebuilds the commit from the
durable journal and its original parents.

The commit uses the sorted parents, exact framed operations and the first
operation's timestamp in UTC (clamped to zero for pre-epoch times). An
explicit mtime operation can therefore affect the commit date. Ordering
uses operation IDs and ancestry. The receiver can publish this version
while the source's own Git HEAD still lags. A later checkpoint or duplicate
delivery preserves the operation IDs and commit ID.

## Durability and recovery

A successful mutating request has a complete, checksummed record in
`REPO.git/gitrope.wal` synced with `fdatasync`, or is already in a Git
checkpoint. The mount sees each operation immediately. **Git HEAD can lag
the mount** while operations are pending. The journal is local to one bare
repository. Git clones and fetches only transfer published commits.

| Event | Effect |
| --- | --- |
| Successful mutation | Append and sync one operation, then apply it in memory before replying |
| FUSE file or directory `fsync`, including data-only requests | Publish the entire pending batch and return any error |
| FUSE `flush`, normally on close | Publish the shared batch, even if the descriptor was opened for reading |
| 64 pending operations or at least 1 MiB of journal bytes | Checkpoint before admitting the next local mutation |
| Direct operation transfer | Append and sync each missing frame. A previously sealed batch publishes first. |
| First Git export of a pending batch | Prepare and cache the commit, seal the batch and keep the current refs |
| Clean shutdown, offline CLI exit or an incoming merge | Checkpoint pending operations before closing or changing the frontier |

One operation may exceed the byte target. A repeated flush with no pending
operations creates no commit. No idle timer runs, so directory-only changes
may stay in the journal until the next barrier. For a guaranteed publication
point use `fsync` and check its return value. The batch is a unit of Git
publication. Each successful request is individually durable. A sequence
of syscalls is not an all-or-nothing application transaction.

A mount holds an exclusive advisory lock on the repository directory until
shutdown. Offline writers hold it during pending batches. A second mount or
an offline command against a mounted repository gets `EBUSY`. Do not reset
or change refs with other Git tools while mounted. A failed Git checkpoint
keeps its journal for retry. A fatal journal error requires reopening.

After a crash, detach any stale mount and open the repository normally.
`./gitrope check REPO.git` also performs recovery, so it can advance
`main`. Recovery uses the saved parent set and the following rules.

- An incomplete trailing frame is ignored. Complete frames are replayed and
  published together, preserving their original IDs and timestamps.
- If Git already published those exact bytes before the crash, recovery
  clears the redundant journal without creating another commit.
- Invalid checksums, conflicting operation identities and an unexpected
  parent set stop recovery. Preserve the repository **including the WAL**
  for diagnosis. Never delete a nonempty journal to get past an error.

A request interrupted before the application received a reply may still
have taken effect. A disk failure, an externally modified repository or a
stale Git lock can prevent automatic recovery. The tests cover process
termination and injected I/O errors. They do not simulate physical power
loss or a storage device that ignores synchronization requests.

## Offline exchange with Git

Starting from the unmounted `alice.git` example, clone the shared history so both
replicas have the same file ID. Independent creation of two files with the
same name gives them distinct identities.

```sh
git clone --bare --no-local alice.git bob.git

# Insert at byte 5 on Alice. Replace five bytes starting at byte 6 on Bob.
printf ','     | ./gitrope splice alice.git /docs/note 5 0
printf 'earth' | ./gitrope splice bob.git   /docs/note 6 5

# Exchange the original tips, then merge independently.
git -C alice.git fetch ../bob.git main:refs/peers/bob/main
git -C bob.git fetch ../alice.git main:refs/peers/alice/main
./gitrope merge alice.git refs/peers/bob/main
./gitrope merge bob.git refs/peers/alice/main

# Both replicas have the same two concurrent versions.
./gitrope heads alice.git
test "$(./gitrope heads alice.git)" = "$(./gitrope heads bob.git)"
a=$(./gitrope tree alice.git)
b=$(./gitrope tree bob.git)
test "$a" = "$b"
git -C alice.git show "$a:docs/note"   # Hello, earth
git -C bob.git show "$b:docs/note"     # Hello, earth

# The first subsequent write parents both versions.
printf '!' | ./gitrope splice alice.git /docs/note 12 0
git -C alice.git show HEAD:docs/note   # Hello, earth!
git -C alice.git log -1 --format=%P    # two parent IDs
```

**While several heads exist, Git HEAD shows only one version.** Mount the
repository to work on the merged state. For a one-off inspection, `gitrope tree`
writes a Git tree of the visible files and prints its object ID. This tree
excludes internal metadata and can be regenerated after Git garbage collection.
`gitrope heads` lists all current commit IDs in deterministic order.

The example exchanges the original single heads. To import a peer that
already has several heads, fetch all its branches into a dedicated namespace
and pass the desired Git revisions to `gitrope merge`. For a Gitrope-only
peer with no unrelated branches, a local example is

```sh
git -C bob.git fetch --prune ../alice.git '+refs/heads/*:refs/peers/alice/*'
git -C bob.git for-each-ref --format='%(objectname)' refs/peers/alice/ |
    xargs ./gitrope merge bob.git
```

Each revision is integrated independently. A duplicate or ancestor is a
no-op. Earlier successful imports persist if a later one fails. Use a full
bare clone to fork a replica. Copying a writable repository directory also
copies its replica ID and risks conflicting operations. Avoid plain Git merges,
resets and manual edits to the reserved refs.

`gitrope splice REPO /PATH OFFSET DELETE_COUNT` reads binary insertion data
from stdin. Offsets are zero-based bytes in an existing file. Supply
`</dev/null` for a pure deletion. For a pure insertion use a delete count of
zero. Deletion stops at EOF. Extending past EOF fills the gap with zeros.

## Representation and merge rules

* **Operation DAG.** A new operation records the sorted maximal set of
  operation IDs visible to its author. Its clock is one plus the largest
  parent clock, starting at one. Parents must exist and have lower clocks.
  An arriving operation removes its parents from the local frontier and
  adds its own ID. A checkpoint only changes where the index finds the
  operation's bytes. Duplicate detection covers the complete encoded
  record, including ancestry.
* **Storage.** A new checkpoint contains ordinary files and a hidden
  `.gitrope` blob. A `GD04` envelope holds the 20-byte visible tree ID and
  the exact journal. The `GW02` header includes the ordered Git base digest
  for crash recovery and a CRC32. Each frame contains a big-endian length,
  its complement, a CRC32 and a `GR02` operation. Its fixed fields are
  followed by a 20-byte previous-writer fingerprint, a 32-bit parent count,
  sorted 16-byte parent IDs and the operation-specific variable data.
  A single journal can contain concurrent operations from several writers.
* **Older data.** The reader accepts legacy log trees, `GD02`, `GD03` and
  `GW01`. Older operations lack explicit causal parents. Gitrope retains
  the latest legacy ID per author as a conservative starting frontier.
  Direct exchange requires matching legacy operation sets. Use Git sync
  first when upgrading replicas that diverged on an older build.
* **Frontier.** The active heads are the known commits without a known
  descendant. The local `main` ref and `refs/heads/gitrope/<oid>` pins keep
  them reachable across restarts, bare clones and Git garbage collection.
  Receiving a head removes any ancestors from the frontier. Concurrent heads
  coexist without a synthetic merge commit. A local checkpoint parents all current
  heads in object-ID order and advances `main`.
* **Ordering.** Each operation ID pairs a 64-bit Lamport clock with a
  64-bit random replica ID persisted in the repository's local Git config on
  first write. The clock advances past the largest observed clock. Git
  ancestry orders snapshots. Shared operation IDs identify overlapping
  batches. Operation IDs provide the deterministic
  order for conflicts. Equal IDs with differing operation blobs are rejected.
  Creation IDs identify nodes permanently. Inode numbers are local to a mount.
* **Directories.** [Kleppmann et al., Figure 4](https://martin.kleppmann.com/papers/move-op.pdf)
  describes the reversible move log. Creation attaches a fresh node, removal
  moves it into trash, and a cycle-forming move is logged but skipped. A late
  move undoes the newer suffix and re-evaluates those decisions. A sorted
  incoming batch keeps that suffix suspended so each affected move is redone
  at most once. Undo also restores any overwritten destination and parent
  timestamps. File handles, rope data and explicit metadata survive rollback
  of structural changes.
* **Filenames** can collide after concurrent moves or creates. The smallest
  creation ID keeps the name. Other siblings appear as
  `.gitrope-<32 hex digits>` and can be renamed to resolve the collision.
  If the winner disappears another sibling can inherit the name. Names
  `.git`, `.gitrope` and the `.gitrope-` prefix are reserved. A replacing
  rename records the observed destination ID in the same event, so only
  an accepted move trashes that specific destination.
* **Contents** use a byte-sequence RGA stored as a rope. Every inserted run
  has an operation ID. A byte is identified by its run ID and original
  offset. Splices name their predecessor and the ranges of observed bytes
  to tombstone. Concurrent siblings are ordered by descending ID. The
  weighted treap indexes visible bytes and splits spans at edit boundaries.
  A separate per-run list resolves anchors even after splitting and deletion.
  Renaming a file leaves its rope attached. Editing a trashed file does
  not restore its directory entry.
  Late inserts locate their predecessor, then skip higher-ranked siblings
  and their descendants in RGA preorder. The rope never needs to replay
  existing edits to integrate a new run.
* **Publication.** Cooperating writers lock the repository directory and check
  the entire frontier before changing it. Git objects are written with
  libgit2 fsync enabled. New refs become durable before redundant pins are
  removed. A stale writer needs to reopen. Opening a single-head repository
  also checks its materialized tree against replay. With multiple heads the
  merged result is derived from the operations, with no stored merged snapshot.

## Native Antimatter peers

Gitrope implements the [Antimatter](https://braid.org/antimatter) acknowledgement
and partition protocol in C around the move and rope CRDTs. Each mounted
repository can run one foreground peer. It talks to the local writer through
the control socket. It exchanges operations with its neighbors over ordered
Unix streams. There is no Node.js or npm dependency. The binary protocol is
specific to Gitrope. It cannot talk directly to the JavaScript library.

For example, start with three mounted replicas from the same bare clone.
Run each line in a separate terminal. Each argument after the local
repository names a neighbor to dial. Only one end needs to dial a link.
The resulting chain carries edits in both directions through B.

```sh
./gitrope antimatter c.git
./gitrope antimatter b.git c.git
./gitrope antimatter a.git b.git
```

Edit a file through A's mount and compare `./gitrope op-heads a.git` with
`./gitrope op-heads c.git`. Stop B's peer with Ctrl-C, leave the mounts
running, edit A and C independently, then restart B's peer. The dialers
retry automatically. If a mount stops, restart its peer after remounting.

The foreground log reports the current operation heads and link counts.

| Field | Meaning |
| --- | --- |
| `links` | Direct connections that have completed the greeting |
| `fissures` | Broken connections known from only one endpoint |
| `paired` | Broken connections for which both endpoints have reported the break |
| `component=waiting` | The current snapshot has no completed acknowledgement wave |
| `component=acked` | The connected component acknowledged the printed operation frontier for this connection snapshot |

A disconnected peer can acknowledge its own component with zero links.
Check the link and fissure counts too. An ACK says nothing about an absent
peer, a clone that never joined, or publication of Git commits. Use `sync`
to exchange archived Git ancestry and refs separately. If pre-upgrade
histories differ, reconcile with `sync` before starting the agents.

### How the protocol works

1. HELLO checks the legacy baseline and establishes a fresh connection ID.
   WELCOME exchanges the connection ledger. HAVE advertises a digest of
   the durable per-writer vector. GET carries the receiver's vector. UPDATE
   and MORE return missing GR02 operations and writer proofs in pages.
   The writer validates and syncs each operation before the peer advertises
   the new vector. The peer polls for local changes every 100 ms.
2. ACKME identifies a wave and a digest of both the operation vector and
   the ledger. A peer accepts a wave only for its exact snapshot. It records
   the first sender as parent and forwards to every other link. Crossing
   requests account for edges in a cycle. Each tree child must send a LOCAL
   reply. Once every branch has replied, the origin sends GLOBAL back down
   the tree. A changed vector or ledger cancels outstanding waves. A fresh
   wave runs after changes settle. Continuous writes can delay acknowledgement.
3. Each endpoint independently records its half of a broken link. FISSURE
   propagates these records. The two halves can meet through any path.
   A checksummed, atomically replaced `gitrope.am` file stores the local peer
   identity and connection ledger inside the bare repository. On restart
   the peer marks its previously live links broken. ACKs are transient and
   must be earned again. Preserve this file across restarts. Fork replicas
   with a bare Git clone so local identities stay independent.

**Pruning remains deferred.** The implementation conservatively retains
all versions across partitions. It keeps paired records to prevent delayed
welcomes from reopening old fissures. It does not yet compute prunable
spans, coalesce rope anchors, remove move history or rewrite Git objects.
A completed wave by itself is insufficient to authorize deletion.

The local transport uses a same-UID socket at `REPO.git/gitrope.am.sock`. It
opens no TCP listener. Use only trusted peers. The GAP1 frame contains
a type, length and CRC32, with big-endian integers and fixed-width proofs.
Checksums detect damage and provide no peer authentication. Each agent
supports 32 direct connections, 128 simultaneous waves and a 4 MiB
ledger (131,072 lifetime connections). Every topology change exchanges
the full ledger. This conservative prototype targets small groups.

## Direct WebRTC replication

The optional `gitrope-rtc` connector uses the [libdatachannel C API](https://github.com/paullouisageneau/libdatachannel/blob/master/DOC.md).
The library handles UDP hole punching, DTLS encryption and a reliable,
ordered WebRTC data channel. The repository and Antimatter processes still
run locally. Each connector bridges one authorized peer to the local
`gitrope.am.sock`. Multiple connectors can use the same agent.

### Build

Install the ordinary Gitrope build dependencies above. On Debian or Ubuntu
add these for the connector. The first make target downloads the pinned
libdatachannel v0.25.0 source release, checks its SHA-256 digest and builds
it under `.rtc/` using CMake and a C++ compiler. Gitrope's code stays in C.

```sh
sudo apt-get install cmake g++ libssl-dev curl unzip python3-venv
make rtc-deps
make rtc
```

Keep the private build at its original path or relink the connector after
moving it. With a compatible library already installed, skip `rtc-deps`
and use `make rtc RTC_PREFIX=/usr/local` with the appropriate prefix.
The default `make` builds the local filesystem and local replication alone.

### Start the introduction service

Only the signaling host and the WebRTC test suite need Python 3.11+ and
the `websockets` package. Run the following on the signaling host. Supply
a TLS certificate and private key for its DNS name.

```sh
python3 -m venv .venv
.venv/bin/pip install 'websockets>=14,<17'
.venv/bin/python tools/rendezvous.py --host 0.0.0.0 --port 8765 \
    --cert fullchain.pem --key privkey.pem
```

For a local test run `.venv/bin/python tools/rendezvous.py` with no flags
and connect to `ws://127.0.0.1:8765`. Public listeners require TLS. You
can also terminate TLS at a reverse proxy with WebSocket support and run
the service on loopback. Protect a public deployment with connection and
rate limits. The service keeps up to 1,024 waiting pairs in memory and
needs no Git repositories or database.

### Authorize a pair and connect

Start from two independent bare clones with a common legacy baseline.
Mount each using its local `gitrope mount` command. On Alice's machine run
the following, giving the **bare repository** path throughout.

```sh
./gitrope-rtc id alice.git
./gitrope antimatter alice.git
```

On Bob's machine run the same commands with `bob.git`. The first command
creates a local Ed25519 key if needed and prints the public key. Exchange
and verify the two 64-character public keys over a trusted channel.
Keep the private `gitrope.rtc.key` file secret, mode 0600, and back it up
with that replica. Use a Git clone for a new device so it gets its own key.

In another terminal on each machine substitute the **other** peer's public
key, your signaling host and your STUN service. STUN tells a peer its
observed public UDP address. It can run on the same host as signaling.

```sh
# On Alice
./gitrope-rtc connect alice.git "$BOB_PUBLIC_KEY" wss://signal.example.org:8765 stun:stun.example.org:3478

# On Bob
./gitrope-rtc connect bob.git "$ALICE_PUBLIC_KEY" wss://signal.example.org:8765 stun:stun.example.org:3478
```

Omit the STUN argument for directly reachable hosts on a LAN. Each
connector authorizes exactly the supplied public key for this run.
Anyone you authorize can read replicated history and write operations.
Use only trusted peers. Stop the connector with Ctrl-C to end the link.
This does not revoke copies already received or prevent forwarding by
another trusted peer.

The connector logs `authenticated direct channel open` once it has a direct
connection and has reached the local agent. Check the Antimatter logs
for `links=1`, matching heads and `component=acked`. Once connected,
the signaling server can stop. A later reconnect needs it again.
If a direct connection is impossible, the connectors keep retrying.
There is no TURN relay fallback. Git commits and refs still use the
separate archive commands.

### What travels where

- The service matches an opaque hash of the ordered public keys, exchanges
  fresh challenges and passes one signed offer and one signed answer.
  Both peers verify the sender, intended recipient, challenges and entire
  SDP including the DTLS certificate fingerprint. The service can see
  connection metadata, IP addresses and setup messages. It can interrupt
  setup. It receives no Gitrope frames.
- The direct channel carries the existing GAP1 byte stream in binary
  messages of up to 16 KiB. The connector stops reading the local socket
  when 256 KiB is buffered for transmission and resumes as the queue drains.
  The mount writer and Antimatter still own durability and ACK decisions.
  A lost channel closes the local socket, creating the usual fissure.
- After installing the server dependencies, run
  `PATH="$PWD/.venv/bin:$PATH" make test-rtc`. This checks key permissions,
  signed descriptions, a direct connection, transfer of 2.4 MB after
  stopping signaling, reconnect, and cold replay. It uses real WebRTC
  locally without a public STUN server or kernel mount.

## What a write means

FUSE exposes overwrites, truncation and file operations. A write replaces the
observed bytes in its range. Concurrent replacements of the **same** bytes
retain both new runs. Two whole-file rewrites can therefore concatenate
versions. An editor which saves by renaming a temporary file over the old
one changes the file ID. Use `splice` when the application knows the actual
insertion and deletion ranges. Concurrent binary edits can yield invalid
application data even though every replica converges.

For an editor extension, send a stable file ID, the base frontier and exact
range edits to the mount's writer. Translate editor offsets to byte positions
against that base and derive stable anchors there. A stale byte offset applied
to the latest buffer can hit the wrong text. The existing offline `splice`
command always uses the current view. A mounted editor API is future work.

## Scope and costs

- Use one writer per repository. Unmount before `merge`, `splice`, `heads`,
  `tree` or `check`. Avoid external ref updates and garbage collection
  while mounted. A staged commit can be unreachable from refs until the
  local checkpoint. WebRTC uses explicit peer keys. Automatic peer
  discovery and history pruning remain outside the current scope.
- The per-writer vector is limited to 1 MiB. Operation packets target
  1 MiB and allow an indivisible record up to the 128 MiB packet limit.
  The receiver runs a durable append for each new frame. Incoming work can
  exceed the local batching thresholds while the mount stays open. A WAL
  near the 4 GiB recovery limit needs checkpointing. Memory and storage
  requirements make small repositories the intended use case.
- The first Git export of each batch runs on the source's serialized writer.
  It scans the inode table, builds directory trees and writes dirty blobs.
  A large snapshot can pause local I/O. Frequent exports can shorten batches.
  Duplicate exports and subsequent publication reuse the snapshot.
- Live import scans the inode table and conservatively invalidates every
  inode. A large integration can pause local I/O. The driver can buffer a
  whole Git object in memory.
- Supports regular files, directories, reads, writes, append, rename,
  truncation, unlink, chmod and second-resolution mtime. Ownership maps
  to the mounting user. Atime and ctime mirror mtime. The root has fixed
  permissions. No symlinks, hard links, xattrs, multi-user ownership or
  writable memory mapping. Open file handles survive rename and unlink.
- Each insertion including zero padding is limited to 64 MiB. Holes consume
  memory. The entire history and tombstones are retained. Deleting a file
  does not erase historical bytes. Git garbage collection can pack objects
  but cannot prune events reachable from the log.
- Unchanged file blobs are cached during a mount.
  Dirty files stream into Git in 64 KiB chunks.
  Offline commands start cold. A running store integrates only missing
  events. Directory lookup, some span scans and ordered array insertions
  have linear worst-case costs. This design prioritizes inspectable state and
  straightforward replay over throughput.

## Reproducing convergence tests

`make test` runs a multi-process Antimatter test with a stalled leaf,
a killed bridge, offline edits, paged transfers and a cyclic reconnect.
It also includes a short simulation. For larger runs, build the C
backend and use the Python 3 scheduler. It needs no Python packages,
network or kernel mount privileges.

```sh
make tests/sim
python3 tests/simulate.py --replicas 10 --steps 2400 --seed 202604 --save run.json
python3 tests/simulate.py --replay run.json
make simulate SIM_ARGS="--seed 13 --replicas 2 --steps 1000 --runs 3"
```

Each run uses 2–10 independent temporary bare repositories. The backend
fixes the replica IDs and timestamps for the test process. The seed
controls action arguments, partitions, message delays and delivery order.
The generator alternates 64-step partitioned and connected intervals. It
queues immutable Git tips and exercises duplicate and out-of-order delivery,
journal streaming, conflicting directory moves, filename collisions and
edits through unlinked file identities. A forked writer receives SIGKILL
after an acknowledged edit. The test discards its old in-memory copy and
opens the actual on-disk repository. The step count is the number of random
mutation attempts. The fixed opening scenario and synchronization actions
are additional. Some filesystem operations are rejected or have no effect.

After healing, the simulator first reconciles using operations alone. It
compares the unique operation count, writer vectors, operation heads,
visible tree IDs, parent cycles, projected names, metadata, rope bytes and
each surviving byte's insertion ID and offset. Then it exchanges Git
history in different orders, verifies the Git heads too and repeats the
checks after reopening every replica.
It exercises the store and CRDT directly. `make mount-test` covers kernel
FUSE requests and live socket delivery separately.

On failure the scheduler prints the seed and saves `full.json` under a
new `sim-failure-*` directory. It retries the schedule, removes chunks that
preserve the same failure signature and saves `minimal.json` as it goes.
Replay either file with `--replay`. The reducer seeks a sequence where no
single action can be removed while preserving the failure. It does not
guarantee the shortest possible example. Use `--no-reduce` to capture only
the full trace. Each attempt uses fresh repositories, so reducing a large
failure can take time. These tests sample schedules and process failures.
They cannot establish convergence for every history or simulate power loss.

## Code and tests

| File | Responsibility |
| --- | --- |
| [src/tree.c](src/tree.c) | Move replay, trash and collision projection |
| [src/rope.c](src/rope.c) | Weighted span tree, stable anchors and tombstones |
| [src/codec.c](src/codec.c) | Versioned, big-endian operation encoding |
| [src/journal.c](src/journal.c) | Durable append, framing, checksums and journal retirement |
| [src/store.c](src/store.c) | DAG traversal, delta ingestion and local publication |
| [src/frontier.c](src/frontier.c) | Head dominance, persistence and stale writer detection |
| [src/snapshot.c](src/snapshot.c) | Materializing the visible Git tree |
| [src/vfs.c](src/vfs.c) | Filesystem semantics and conversion to operations |
| [src/inode.c](src/inode.c) | Low-level FUSE3 requests, stable handles and directory cursors |
| [src/control.c](src/control.c) | Serialized event loop, local socket and kernel notifications |
| [src/driver.c](src/driver.c) | Local exchange, fallback, watch and status |
| [src/rtc.c](src/rtc.c) | Direct WebRTC setup, chunking, flow control and reconnect |
| [src/identity.c](src/identity.c) | Per-repository keys and signed WebRTC descriptions |
| [tools/rendezvous.py](tools/rendezvous.py) | WebSocket introductions |
| [tests/rtc.py](tests/rtc.py) | Direct transfer with signaling offline and reconnection |
| [tests/identity.c](tests/identity.c) | Signature and replay checks |
| [src/am.c](src/am.c) | Three-wave acknowledgements, fissure union and durable peer identity |
| [src/peer.c](src/peer.c) | Peer connections, reconnect, framing and operation transfer |
| [tests/acks.c](tests/acks.c) | Wave ordering, duplicate replies and delayed welcomes |
| [tests/antimatter.py](tests/antimatter.py) | Multi-hop delivery, pauses, partitions and recovery |
| [src/dag.c](src/dag.c) | Operation parents, writer histories, frontier and payload locations |
| [src/stream.c](src/stream.c) | Missing record selection, paging and durable operation ingestion |
| [tests/operations.c](tests/operations.c) | Missing parents, writer forks, join, paging and replay |
| [src/transfer.c](src/transfer.c) | Copying missing immutable Git objects |
| [tests/sim.c](tests/sim.c) | Replica operations, crash injection and convergence checks |
| [tests/simulate.py](tests/simulate.py) | Seeded partitions, replay and failure reduction |
| [tests/control.sh](tests/control.sh) | Live control loop without mount privileges, crash recovery and duplicate delivery |
| [tests/live.sh](tests/live.sh) | Two kernel mounts, open writers, remote moves, reconnect and conflicts |
| [tests/durability.c](tests/durability.c) | Crashes, I/O errors, batching and checks for history walks and duplicate snapshots |
| [tests/suite.c](tests/suite.c) | Randomized rope tests, binary FUSE requests and local file behavior |
| [tests/run.sh](tests/run.sh) | Replica convergence, late delivery, Git integrity and rejection checks |
| [tests/mount.sh](tests/mount.sh) | Kernel mount, binary writes, daemon termination and remount |
