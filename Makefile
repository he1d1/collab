CC ?= cc
CFLAGS ?= -O2 -g
CPPFLAGS += -D_FILE_OFFSET_BITS=64 -D_GNU_SOURCE -Isrc
ifeq ($(shell uname -s),Darwin)
BREW_PREFIX ?= $(shell brew --prefix)
OPENSSL_PREFIX ?= $(BREW_PREFIX)/opt/openssl@3
CPPFLAGS += -I$(BREW_PREFIX)/opt/libgit2/include -I$(OPENSSL_PREFIX)/include -include src/darwin.h
LDFLAGS += -L$(BREW_PREFIX)/opt/libgit2/lib -L$(OPENSSL_PREFIX)/lib
LDLIBS += -lgit2 -lz -lcrypto
LDLIBS += -framework CoreServices -framework CoreFoundation
PLATFORM = src/darwin.o src/macwatch.o src/fsrpc.o
MACFUSE ?= $(if $(wildcard /usr/local/include/fuse3/fuse_lowlevel.h),1,0)
ifeq ($(MACFUSE),1)
CPPFLAGS += -DHAVE_FUSE3 -DFUSE_DARWIN_ENABLE_EXTENSIONS=0 -I/usr/local/include/fuse3
LDLIBS += -L/usr/local/lib -lfuse3
PLATFORM += src/inode.o src/macmount.o
MOUNT_TEST = tests/mac-callbacks.o
endif
else
CPPFLAGS += -DHAVE_FUSE3 $(shell pkg-config --cflags fuse3 libgit2 zlib libcrypto)
LDLIBS += $(shell pkg-config --libs fuse3 libgit2 zlib libcrypto)
PLATFORM = src/inode.o
endif
CFLAGS += -std=gnu11 -Wall -Wextra -Wformat=2 -MMD -MP
LDLIBS += -pthread
CORE = src/codec.o src/tree.o src/rope.o src/store.o src/journal.o src/snapshot.o src/frontier.o src/vfs.o $(PLATFORM) src/control.o src/transfer.o src/stream.o src/dag.o src/index.o src/project.o src/worktree.o src/archive.o src/restore.o src/transaction.o src/cache.o src/undo.o src/retention.o src/bootstrap.o src/image.o src/maintenance.o

.PHONY: all clean test mount-test simulate
all: git-collab gitrope
ifeq ($(shell uname -s),Darwin)
# Force rebuilds even on make versions with one-second file timestamps.
MAC_CONFIG = .macfuse-mode-$(MACFUSE)
ifeq ($(wildcard $(MAC_CONFIG)),)
.PHONY: force-mac-config
$(patsubst %.c,%.o,$(wildcard src/*.c tests/*.c)) tests/dur-store.o tests/dur-journal.o tests/fault-index.o tests/sim-store.o tests/sim-vfs.o tests/sim-transaction.o tests/crash-worktree.o: force-mac-config
endif
$(MAC_CONFIG):
	$(RM) .macfuse-mode-0 .macfuse-mode-1
	touch $@
$(patsubst %.c,%.o,$(wildcard src/*.c tests/*.c)): $(MAC_CONFIG)
endif
gitrope: git-collab
	ln -sf git-collab gitrope
COLLAB_MAIN = src/background.o src/runtime.o src/session.o src/identity.o src/cli.o src/history.o src/main.o src/driver.o src/am.o src/peer.o
git-collab: $(COLLAB_MAIN) $(CORE)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
tests/suite: tests/suite.o $(MOUNT_TEST) $(CORE)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
ifeq ($(shell uname -s),Darwin)
# ld64 lacks GNU --wrap. Redirect just the callers in test-only objects.
tests/durability: tests/durability.o tests/dur-store.o tests/dur-journal.o $(filter-out src/store.o src/journal.o,$(CORE))
tests/sim: tests/sim.o tests/sim-store.o tests/sim-transaction.o tests/sim-vfs.o $(filter-out src/store.o src/transaction.o src/vfs.o,$(CORE))
tests/index: tests/index.o tests/fault-index.o $(filter-out src/index.o,$(CORE))
tests/durability tests/sim tests/index:
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
tests/dur-store.o: src/store.c $(MAC_CONFIG)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Djournal_retire=__wrap_journal_retire -Dview_tree=__wrap_view_tree -Dgit_revwalk_new=__wrap_git_revwalk_new -c $< -o $@
tests/dur-journal.o: src/journal.c $(MAC_CONFIG)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Dfdatasync=__wrap_fdatasync -c $< -o $@
tests/sim-%.o: src/%.c $(MAC_CONFIG)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Dtime=__wrap_time -Dgit_signature_now=__wrap_git_signature_now -c $< -o $@
tests/fault-index.o: src/index.c $(MAC_CONFIG)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTEST_RESERVE -c $< -o $@
else
tests/durability: tests/durability.o $(CORE)
	$(CC) $(LDFLAGS) -Wl,--wrap=journal_retire,--wrap=fdatasync,--wrap=git_revwalk_new,--wrap=view_tree $^ $(LDLIBS) -o $@
tests/sim: tests/sim.o $(CORE)
	$(CC) $(LDFLAGS) -Wl,--wrap=time,--wrap=git_signature_now $^ $(LDLIBS) -o $@
tests/index: tests/index.o $(CORE)
	$(CC) $(LDFLAGS) -Wl,--wrap=fallocate64 $^ $(LDLIBS) -o $@
endif
tests/operations: tests/operations.o $(CORE)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
tests/acks: tests/acks.o src/am.o
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
simulate: tests/sim
	python3 tests/simulate.py $(SIM_ARGS)
test: gitrope tests/index tests/scale tests/checkpoint tests/suite tests/durability tests/operations tests/acks tests/sim
	./tests/run.sh
	./tests/acks
	python3 tests/antimatter.py
	python3 tests/project.py
	python3 tests/history.py
	python3 tests/transactions.py
	@set -e; d=$$(mktemp -d); trap 'rm -rf "$$d"' EXIT; ./tests/checkpoint "$$d/a" "$$d/b"
	@set -e; d=$$(mktemp -d); trap 'rm -rf "$$d"' EXIT; ./tests/index "$$d/index.git"
	python3 tests/scale.py --operations 33000 --check-cache
	python3 tests/partition.py
ifeq ($(shell uname -s),Darwin)
	python3 tests/mac-checkout.py
endif
	sh tests/project-safety.sh
	python3 tests/simulate.py --steps 120 --replicas 3
mount-test: gitrope
	./tests/mount.sh
	./tests/live.sh
	./tests/daemon-mount.sh
clean:
	$(RM) src/*.o src/*.d tests/*.o tests/*.d tests/suite tests/durability tests/operations tests/acks tests/sim tests/scale tests/index tests/checkpoint tests/identity tests/fskit tests/rtc-link tests/turn tests/crash-daemon gitrope gitrope-rtc git-collab git-collab-rtc
-include src/*.d tests/*.d

# Optional direct WebRTC transport. Leave FUSE and local sync dependency-free
# with respect to WebRTC. RTC_PREFIX can also point to a system installation.
RTC_PREFIX ?= $(CURDIR)/.rtc/dist
.PHONY: rtc rtc-deps test-rtc
rtc-deps:
	sh tools/build-rtc.sh
rtc: gitrope gitrope-rtc
src/rtc.o: CPPFLAGS += -I$(RTC_PREFIX)/include -DRTC_ENABLE_MEDIA=0
gitrope-rtc: git-collab-rtc
	ln -sf git-collab-rtc gitrope-rtc
git-collab-rtc: src/rtc.o src/runtime.o src/identity.o $(filter src/darwin.o,$(PLATFORM))
	$(CC) $(LDFLAGS) $^ -L$(RTC_PREFIX)/lib -Wl,-rpath,$(RTC_PREFIX)/lib -ldatachannel -lcrypto -o $@
tests/identity: tests/identity.o src/identity.o
	$(CC) $(LDFLAGS) $^ -lcrypto -o $@
test-rtc: rtc tests/suite tests/identity
	python3 tests/rtc.py
	python3 tests/project.py --rtc
	python3 tests/invites.py

tests/scale: tests/scale.o $(CORE)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
tests/checkpoint: tests/checkpoint.o $(CORE)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

.PHONY: bench scale stress
bench: git-collab
	python3 tests/performance.py $(BENCH_ARGS)
scale: git-collab tests/scale
	python3 tests/scale.py $(SCALE_ARGS)
stress: git-collab tests/sim
	python3 tests/simulate.py --steps 2000 --runs 3 --replicas 4
	python3 tests/partition.py --steps 480 --offline 120

ifeq ($(shell uname -s),Darwin)
.PHONY: fskit test-fskit
fskit: git-collab
	sh tools/build-fskit.sh

tests/fskit: tests/fskit.m macos/CollabFS.m macos/CollabFS.h src/fsrpc.h src/fspipe.h
	$(CC) -fobjc-arc -fmodules -fmodules-cache-path=.fskit -mmacosx-version-min=26 -framework Foundation -framework FSKit macos/CollabFS.m tests/fskit.m -o $@

test-fskit: git-collab tests/fskit
	python3 tests/fskit.py
endif

.PHONY: test-link
tests/rtc-link.o: CPPFLAGS += -I$(RTC_PREFIX)/include -DRTC_ENABLE_MEDIA=0
tests/rtc-link: tests/rtc-link.o src/runtime.o src/identity.o $(filter src/darwin.o,$(PLATFORM))
	$(CC) $(LDFLAGS) $^ -L$(RTC_PREFIX)/lib -Wl,-rpath,$(RTC_PREFIX)/lib -ldatachannel -lcrypto -o $@
test-link: rtc tests/rtc-link
	python3 tests/link.py

.PHONY: demo test-workflow test-m17
demo:
	sh tools/setup-demo.sh
test-workflow: git-collab
	python3 tests/workflow.py
	python3 tests/typing.py
test-m17: test-workflow test-link

BINDIR ?= $(HOME)/.local/bin
.PHONY: link-local
link-local: git-collab
	sh tools/link-local.sh "$(BINDIR)"

JUICE_SRC = .rtc/source/deps/libjuice
tests/turn: tests/turn.c .rtc/build/deps/libjuice/libjuice.a
	$(CC) $(CFLAGS) -DJUICE_STATIC -DUSE_NETTLE=0 -I$(JUICE_SRC)/include \
	    -I$(JUICE_SRC)/include/juice -I$(JUICE_SRC)/src $< .rtc/build/deps/libjuice/libjuice.a -pthread -o $@

tests/crash-worktree.o: src/worktree.c $(MAC_CONFIG)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DTEST_PROJECTION -c $< -o $@
tests/crash-daemon: $(COLLAB_MAIN) tests/crash-worktree.o $(filter-out src/worktree.o,$(CORE))
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

.PHONY: test-m18 test-recovery test-turn
test-recovery: git-collab tests/crash-daemon
	python3 tests/recovery.py
	python3 tests/concurrent_edits.py
test-turn: rtc tests/turn
	python3 tests/turn.py
test-m18: test-recovery test-turn test-m17
	python3 tests/invites.py --reconnect

.PHONY: menu test-m19
menu:
	python3 tools/build-menu.py
test-m19: rtc
	python3 tests/background.py
