# macOS checkout measurements

## M18 · Periodic checkout audits

With FSEvents active, routine audits walk the Git index and the shared
projection in batches. The writer returns to its event loop between batches
to service pending work. A changed index checksum restarts the walk.
Startup, recovery, barriers and ambiguous watcher events retain a complete
scan. The missed-event test suppresses hints and checks a same-length edit
near the end of the tree plus a newly staged file.

Run `make bench BENCH_ARGS="--native --files 10000 --samples 60 --pause-ms 200"`.
The workload and timing boundaries are the same as for M17 below.

| Run | Saves | Median ms | p95 ms | Max ms |
| --- | ---: | ---: | ---: | ---: |
| [M17 paced](benchmarks/m17-paced.json) | 40 | 43.87 | 1142.54 | 1788.96 |
| [M18, 128 paths](benchmarks/m18-128.json) | 40 | 22.05 | 170.55 | 199.42 |
| [M18, 48 paths](benchmarks/m18-48.json) | 60 | 21.48 | 179.45 | 290.43 |
| [M18, 128 paths, final](benchmarks/m18-paced.json) | 60 | 20.58 | 165.09 | 327.02 |

The 128-path setting had a slightly lower median and p95 at 60 saves
and required fewer passes per audit. Its worst sample was slower. These
small runs had different background loads and cache states. They measure
local checkout delivery over Unix sockets. Longer or forced scans and
large individual files can still block the writer. Sub-100 ms delivery
is not guaranteed.

## M17 · 10,000 tracked files on arm64 macOS

Run `make bench BENCH_ARGS="--native --files 10000 --samples 40 --pause-ms 200"`.
Each save replaces a file by renaming a sibling over it. After one warmup,
the benchmark rotates paths, alternates writers and waits for the exact
bytes in the other checkout before continuing. Times include the local
save and exclude the deliberate pause. The two daemons communicate locally
over Unix sockets. WebRTC and editor rendering are outside this measurement.

| Run | Saves | Median ms | p95 ms | Max ms |
| --- | ---: | ---: | ---: | ---: |
| [M16 baseline](benchmarks/m17-before.json) | 30 | 1195.49 | 3328.25 | 4350.54 |
| [First optimization](benchmarks/m17-initial.json) | 30 | 32.25 | 1065.02 | 3264.11 |
| [Intermediate build](benchmarks/m17-intermediate.json) | 30 | 287.63 | 4593.45 | 7994.86 |
| [M17 burst](benchmarks/m17-native.json) | 30 | 20.86 | 29.37 | 46.88 |
| [M17 with 200 ms pauses](benchmarks/m17-paced.json) | 40 | 43.87 | 1142.54 | 1788.96 |

Only the last run included pauses. It overlapped regression tests. Cache
state, host load and build options varied. The burst used MACFUSE=0 and
the paced build included mount support. No volume was mounted. These short
runs show substantial variability. A burst can finish between full audits.
Profile audit time and queueing before treating sub-100 ms delivery as a
sustained target. The single-edit path reduces projection work and avoids
building inode invalidation lists for unmounted checkouts.

## Earlier port · 1,000 tracked files

On macOS 27.0 build 26A5368g (arm64), the [two-checkout benchmark](tests/performance.py)
ran with 1,000 tracked files, one warmup and 30 measured edits per build.
The first port scanned all files on each reconciliation. The second used
FSEvents hints, a periodic audit and the existing single-file update path.

| macOS build | Local median | Peer median | Peer p95 | Startup | Manual compaction |
| --- | ---: | ---: | ---: | ---: | ---: |
| [Full scans](benchmarks/macos-checkout.json) | 163.28 ms | 286.75 ms | 419.77 ms | 943 ms | 385 ms |
| [FSEvents](benchmarks/macos-fsevents.json) | 29.55 ms | 31.27 ms | 32.59 ms | 542 ms | 348 ms |

These are individual runs. The timer starts before launching the CLI splice
and ends at the second checkout over a local Unix socket. It does not measure
WebRTC, mounted I/O or an editor's native save latency. No process high-water
mark is reported on macOS. A missing watcher, overflow or uncertain name
triggers the full comparison. Reproduce the current build with
`make bench BENCH_ARGS="--files 1000 --samples 30"`.

The historical M13–M15 measurements below are from Linux.

# M15 initial sync

The receiving daemon's peak resident memory fell by
**90.1%** for the
million-operation join. Both daemons use the GS01 format. The
[raw measurements](benchmarks/m15.json) include the earlier M14
baseline, a separate run with a compacted source and two cross-version runs.

| Measurement | M14 | M15 |
| --- | ---: | ---: |
| Receiving daemon peak | 229.8 MiB | 22.7 MiB |
| Source daemon peak, including startup | 228.3 MiB | 93.1 MiB |
| Receiver after return edit | 6.1 MiB | 7.1 MiB |
| Source after return edit | 9.7 MiB | 10.0 MiB |
| Join to matching views | 7.48 s | 6.80 s |

The source had already reached 93.1 MiB **before**
the receiver started. Reopening after undo requires reconstructing the
rope. The join did not increase that peak. In a separate M15 run, the
source compacted after undo and restarted with a current cache. Its
peak went from 9.1 MiB before the join to
43.3 MiB by the return edit. The receiver peaked at
22.8 MiB in that run.

## What the benchmark covers

The same [fixture](tests/scale.c) as M14 creates a one-byte file and
repeatedly replaces the byte. The source compacts, undoes the final
edit, and reopens. A separate daemon joins over a local socket and
installs 1,000,001 records, including the undo. The M15 checkpoint was
10,132,701 bytes on the wire. The test compares views,
sends an edit back, stops the daemons, reads the receiver's saved state
and checks Git object integrity.

The table reports each daemon's Linux VmHWM through the return edit and
VmRSS just after it. It excludes the C fixture, the networking processes
and filesystem cache outside the processes. Each row compares one run
per version. Machine load varied. The timings do not establish WAN
performance or a general speedup.

The sender measures the image before compression because Git blob
digests include the raw size. It streams the operation records and
state into zlib and releases its output mapping after handoff. The
receiver verifies the whole stream in 64 KiB chunks before parsing it
on a second pass. That costs an extra inflate. Memory still depends on
the compressed packet, the largest operation, the live tree and the
local cache write. Large binaries and less compressible histories can
have larger peaks. See [the trust model and limits](README.md#joining-from-a-checkpoint).

## Reproduce

```sh
make scale
make scale SCALE_ARGS="--compact-source"
make scale SCALE_ARGS="--operations 33000 --source-binary /absolute/path/to/m14/git-collab"
make scale SCALE_ARGS="--operations 33000 --receiver-binary /absolute/path/to/m14/git-collab"
```

For the cross-version runs, keep the current CLI and use the indicated
older daemon on one end. Both directions installed a checkpoint,
exchanged the return edit and passed the cold read and Git check.

# M14 memory measurements

For one million operations on a one-byte file, the receiving daemon
used **6.1 MiB** after the return edit. The
[raw results](benchmarks/m14.json) include two M14 runs. The table uses
the last run and an M13 build measured with the same Python harness.

| Process and measurement | M13 | M14 |
| --- | ---: | ---: |
| Fixture peak through generation, compaction, undo and reopen | 646.3 MiB | 96.1 MiB |
| Source before the join, after reopening with undo | 318.5 MiB | 9.0 MiB |
| Source peak including join | 527.1 MiB | 228.3 MiB |
| Receiving daemon peak including join | 627.8 MiB | 229.8 MiB |
| Source after the return edit | 318.6 MiB | 9.7 MiB |
| Receiving daemon after the return edit | 150.3 MiB | 6.1 MiB |

The fixture creates a file, edits it 999,999 times, compacts, undoes
the last edit, then reopens. The source and receiving daemon are separate
processes started afterward. They exchange a checkpoint containing
1,000,001 records and synchronize a return edit. Each process has its own
peak. The harness reads Linux VmRSS at each indicated point and VmHWM
for daemon peaks, excluding the separate networking agent. The C fixture
uses getrusage. These measurements do not include the kernel's entire
filesystem cache or establish a host capacity limit.

The peak during join includes the uncompressed GS01 image. The wire
payload was 10,132,699 bytes. Full history verification,
undo, and recovery without caches can still require substantial working
memory. The comparisons are single runs with varying system load.

| Elapsed time | M13 | M14 |
| --- | ---: | ---: |
| Generate and index | 6.99 s | 6.55 s |
| Compact and verify | 7.22 s | 6.58 s |
| Selective undo | 1.55 s | 1.24 s |
| Reopen after undo | 2.35 s | 2.19 s |
| Join through matching views | 7.37 s | 7.48 s |

## Where the memory went

Each record still takes 152 bytes on this build. Above the small-history
threshold, independent readers and writers use a temporary disk-backed
mapping, about 145 MiB per million operations each. Linux can reclaim
pages as scans advance. See [scratch space and fallback behavior](README.md#memory-and-local-scratch-space).

A short insertion with one span now uses a 40-byte run, a 40-byte span,
and a 4-byte position in the sorted ID array, before spare capacity.
Compaction packs surviving entries, releases large arenas and checks
record IDs and fingerprints during replay. It retains an independent
tree check before publication. Large local caches compress records in
blocks of 16,384 and verify each block on read.

## M14 checkout results

| Tracked files | Peer median | Peer p95 | Writer peak |
| ---: | ---: | ---: | ---: |
| 1 | 16.34 ms | 19.38 ms | 5.4 MiB |
| 1,000 | 16.47 ms | 62.95 ms | 12.4 MiB |
| 10,000 | 21.65 ms | 29.48 ms | 90.0 MiB |

At 10,000 files, manual compaction took 2.12 s here and 1.55 s in the
earlier M13 run. The 1,000-file peer p95 also rose from 34.54 ms to
62.95 ms. These 30-sample runs show variability and warrant follow-up
before drawing conclusions about tail latency.

## M14 correctness checks

The test suite exercises out-of-order insertion and forced scratch
allocation failure. It covers a rope ordering bug found during this work.
When a deleted run had a visible descendant, retiring the run could make
the next insertion skip that descendant. The new test inserts X between
a and b, inserts Y after X, deletes and retires X, then inserts Z after a.
The result must be `aZYb`. The suite also compares randomized edits with
a byte array through repeated retirement.

The methodology and reproduction commands are below. Run
`python3 tests/scale.py --operations 33000 --check-cache` after building
`make tests/scale git-collab` for a shorter test that also forces cache
recovery after truncation, a bit flip and trailing garbage.

# M13 measurements

On this Linux host, an edit reached the second checkout in a median of
**23 ms with 10,000 tracked files**, down from 1.23 seconds in M12.
Manual compaction took longer on that workload. The
[raw results](benchmarks/m13.json) include maxima and both daemon memory peaks.

## Two local checkouts

| Tracked files | M12 peer median | M13 peer median | M12 peer p95 | M13 peer p95 | M13 local median |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 106.62 ms | 17.15 ms | 108.59 ms | 28.81 ms | 13.78 ms |
| 1,000 | 161.97 ms | 17.73 ms | 185.09 ms | 34.54 ms | 14.91 ms |
| 10,000 | 1,231.85 ms | 22.98 ms | 1,439.10 ms | 32.16 ms | 19.34 ms |

[The checkout benchmark](tests/performance.py) creates two clones with
identical 256-byte files, grouped in directories of 100. Two daemons
communicate locally. After one warmup it replaces one byte of the same
file 30 times, waiting for each edit before starting the next. Local
timing includes CLI launch, the durable splice and CLI exit. Peer timing
starts at the same instant and ends when the receiving checkout reads
back the byte, checked at 1 ms intervals after the CLI exits. The script
compares views and then times a synchronous manual compaction.

M13 wakes the replication process when durable edits arrive and uses
inotify plus periodic scans for native files. With one ordinary edit and
no other pending filesystem events, the daemon can update a single file
and its index entries. Structural edits, overflow and recovery can cost
more. The slowest 10,000-file sample took 104.52 ms.

At 10,000 files, first daemon startup including import fell from 18.11 s
to 4.31 s. Manual compaction rose from 1.23 s to 1.55 s. Peak resident
memory rose from 82.6 to 100.4 MiB for the writer and from 68.3 to
77.7 MiB for the reader. These are process high-water marks over the
whole run. Background compaction can use additional memory and discard
work when new writes arrive. Publication and cleanup still run on the
writer. The manual timings do not measure automatic compaction pauses.

## One million operations

| Phase | M12 | M13 |
| --- | ---: | ---: |
| Generate and index | 9.75 s | 7.49 s |
| Compact and verify | 10.72 s | 7.30 s |
| Undo final edit | 3.13 s | 1.29 s |
| Reopen after undo | 3.32 s | 2.47 s |
| Peak resident memory of fixture process | 791 MiB | 646 MiB |

[The fixture](tests/scale.c) creates one file in an empty bare project,
then writes one byte repeatedly using one writer. It encodes and indexes
records in process and groups them into Git blobs. Generation omits
per-edit transport, process launch and journal sync. The remaining phases
use the real archive and undo paths, checking the restored byte before
and after reopening. Peak memory excludes the later peer transfer.

[The join test](tests/scale.py) then starts a fresh peer. M13 transferred
a **10,132,701-byte** compressed GS01 checkpoint including the undo
record, for 1,000,001 operations. From receiver launch to matching views
took **6.88 s**. The test also checks a return edit, a read with both
daemons stopped and Git object integrity. Checkpoint installation skips
reapplying each edit but still transfers, decompresses and indexes the
retained history. A one-byte file with repetitive edits compresses well.
See [the checkpoint trust model and limits](README.md#joining-from-a-checkpoint).

These are single runs per workload on the same host. Host load and
filesystem caching can vary. They do not establish WAN latency, editor
or FUSE keystroke latency, or performance on large binary files.

## Recovery and convergence

- Four replicas ran 2,000 randomized steps per seed for seeds 1729–1731.
  All three runs converged after 5,521 events and 67 simulated crashes in total.
- [The partition test](tests/partition.py) isolated three writers for at
  least 120 seconds with 480 randomized rounds including batches, undo,
  compaction and process kills. The reconnected writers agreed on all
  666 distinct operations. Two more peers joined, one by checkpoint and
  one by ordinary replication. All five converged after an atomic native
  save and reproduced the file contents with deliberately damaged caches.
- [Checkpoint tests](tests/checkpoint.c) cover stale worker results,
  invalid snapshots and refusal to replace local edits.

## Reproduce

Use the [normal build dependencies](README.md). The tests create
temporary repositories. Allow extra memory for the million-operation
test, which runs two daemons during transfer.

```sh
make test
for n in 1 1000 10000; do
    make bench BENCH_ARGS="--files $n --samples 30"
done
make scale SCALE_ARGS="--operations 5000"   # shorter check
make scale                                # full history and late join
make stress                               # includes the 120-second split
```

To compare with a saved daemon binary, pass
`--binary /absolute/path/to/git-collab` in `BENCH_ARGS`. The history
fixture links against the core under test. The M12 measurements cover
the fixture phases only.
