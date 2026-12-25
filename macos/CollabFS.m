#import "CollabFS.h"
#include "../src/fsrpc.h"
#include "../src/fspipe.h"
#include <sys/stat.h>

#include <unistd.h>

static NSError *failure(int code) {
    return code ? [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil] : nil;
}

// Never retry a mutation after losing a reply. It may already be durable.
static int request(NSURL *url, FsCall c, const void *payload, void *out, size_t cap,
                   size_t *actual, uint64_t *revision) {
    if (!url)
        return ENOTCONN;
    int dir = open(url.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0)
        return errno;
    uint64_t ticket;
    arc4random_buf(&ticket, sizeof(ticket));
    char in[24], outName[24];
    fs_pipe_names(ticket, in, outName);
    int err = 0, sendFD = -1, recvFD = -1, listener = -1;
    BOOL madeIn = !mkfifoat(dir, in, 0600);
    BOOL madeOut = madeIn && !mkfifoat(dir, outName, 0600);
    if (!madeOut || (sendFD = fs_pipe_open(dir, in, O_RDWR)) < 0 ||
        (recvFD = fs_pipe_open(dir, outName, O_RDWR)) < 0 ||
        (listener = fs_pipe_open(dir, "rpc", O_RDWR)) < 0)
        err = errno;
    if (!err)
        err = fs_pipe_io(listener, &ticket, sizeof(ticket), YES, 15000);
    c.version = FS_VERSION;
    FsResult result = {0};
    if (!err)
        err = fs_pipe_io(sendFD, &c, sizeof(c), YES, 15000);
    if (!err && payload)
        err = fs_pipe_io(sendFD, (void *)payload, c.length, YES, 15000);
    if (!err)
        err = fs_pipe_io(recvFD, &result, sizeof(result), NO, 15000);
    if (!err)
        err = result.error;
    if (!err && (result.bytes > cap || (!actual && result.bytes != cap)))
        err = EPROTO;
    if (!err)
        err = fs_pipe_io(recvFD, out, result.bytes, NO, 15000);
    if (listener >= 0)
        close(listener);
    if (sendFD >= 0)
        close(sendFD);
    if (recvFD >= 0)
        close(recvFD);
    if (madeIn)
        unlinkat(dir, in, 0);
    if (madeOut)
        unlinkat(dir, outName, 0);
    close(dir);
    if (!err && actual)
        *actual = result.bytes;
    if (!err && revision)
        *revision = result.revision;
    return err;
}

@interface CollabItem : FSItem
@property uint64_t slot;
@property FsEntry snapshot;
@property NSUInteger opens;
@property BOOL missed;
@end
@implementation CollabItem
@end

static uint64_t slot(FSItem *item) {
    return ((CollabItem *)item).slot;
}
static BOOL copyName(char *out, FSFileName *name) {
    NSData *d = name.data;
    if (!d.length || d.length > 255 || memchr(d.bytes, 0, d.length) ||
        memchr(d.bytes, '/', d.length))
        return NO;
    memcpy(out, d.bytes, d.length);
    out[d.length] = 0;
    return YES;
}

static FSItemAttributes *attributes(FsEntry e) {
    FSItemAttributes *a = [FSItemAttributes new];
    a.type = S_ISDIR(e.mode) ? FSItemTypeDirectory : FSItemTypeFile;
    a.fileID = e.ino + 1;
    a.parentID = e.ino == 1 ? 1 : e.parent ? e.parent + 1 : 0;
    a.uid = geteuid();
    a.gid = getegid();
    a.mode = e.mode & 0777;
    a.flags = 0;
    a.linkCount = e.links;
    a.size = e.size;
    a.allocSize = (e.size + 511) & ~511ULL;
    a.modifyTime = a.accessTime = a.changeTime = a.birthTime = (struct timespec){e.mtime, 0};
    a.inhibitKernelOffloadedIO = YES;
    return a;
}

@interface CollabVolume : FSVolume <FSVolumeOperations, FSVolumeReadWriteOperations>
@property(nonatomic, strong) NSURL *endpoint;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, CollabItem *> *items;
@end

@implementation CollabVolume
- (NSInteger)maximumLinkCount {
    return 1;
}
- (NSInteger)maximumNameLength {
    return 255;
}
- (uint64_t)maximumFileSize {
    return 64ULL << 20;
}
- (BOOL)restrictsOwnershipChanges {
    return YES;
}
- (BOOL)truncatesLongNames {
    return NO;
}
- (FSVolumeSupportedCapabilities *)supportedVolumeCapabilities {
    FSVolumeSupportedCapabilities *caps = [FSVolumeSupportedCapabilities new];
    caps.caseFormat = FSVolumeCaseFormatSensitive;
    caps.supports64BitObjectIDs = YES;
    return caps;
}
- (FSStatFSResult *)volumeStatistics {
    FSStatFSResult *s = [[FSStatFSResult alloc] initWithFileSystemTypeName:@"gitcollab"];
    FsSpace space = {0};
    request(_endpoint, (FsCall){.op = FS_SPACE}, NULL, &space, sizeof(space), NULL, NULL);
    s.blockSize = space.block ?: 4096;
    s.ioSize = 65536;
    s.totalBlocks = space.total;
    s.freeBlocks = space.freeBlocks;
    s.availableBlocks = space.available;
    s.usedBlocks = space.total - space.freeBlocks;
    s.totalFiles = space.files;
    s.freeFiles = space.freeFiles;
    return s;
}
- (CollabItem *)item:(uint64_t)ino {
    CollabItem *item = _items[@(ino)];
    if (!item) {
        item = [CollabItem new];
        item.slot = ino;
        _items[@(ino)] = item;
    }
    return item;
}
- (void)reclaimItem:(FSItem *)item replyHandler:(void (^)(NSError *))reply {
    @synchronized(_items) {
        void (^drop)(void) = ^{
          NSNumber *key = @(slot(item));
          if (self.items[key] == item)
              [self.items removeObjectForKey:key];
        };
        if (@available(macOS 27, *))
            [item tryReclaimWithBlock:drop];
        else
            drop();
    }
    reply(nil);
}
- (int)command:(enum FsOperation)op {
    return request(_endpoint, (FsCall){.op = op}, NULL, NULL, 0, NULL, NULL);
}
- (void)activateWithOptions:(FSTaskOptions *)options
               replyHandler:(void (^)(FSItem *, NSError *))reply {
    FsEntry root;
    int err = request(_endpoint, (FsCall){.op = FS_STAT, .ino = 1}, NULL, &root, sizeof(root),
                      NULL, NULL);
    @synchronized(_items) {
        reply(err ? nil : [self item:1], failure(err));
    }
}
- (void)deactivateWithOptions:(FSDeactivateOptions)options
                 replyHandler:(void (^)(NSError *))reply {
    @synchronized(_items) {
        [_items removeAllObjects];
    }
    reply(nil);
}
- (void)mountWithOptions:(FSTaskOptions *)options replyHandler:(void (^)(NSError *))reply {
    reply(failure([self command:FS_MOUNT]));
}
- (void)unmountWithReplyHandler:(void (^)(void))reply {
    [self command:FS_UNMOUNT];
    reply();
}
- (void)synchronizeWithFlags:(FSSyncFlags)flags replyHandler:(void (^)(NSError *))reply {
    reply(failure([self command:FS_SYNC]));
}
- (void)resolve:(FsCall)c
           name:(FSFileName *)name
     attributes:(FSItemSetAttributesRequest *)attrs
          reply:(void (^)(FSItem *, FSFileName *, NSError *))reply {
    FsEntry e;
    int err = copyName(c.name, name) ? request(_endpoint, c, NULL, &e, sizeof(e), NULL, NULL)
                                     : EINVAL;
    if (!err && [attrs isValid:FSItemAttributeMode])
        attrs.consumedAttributes = FSItemAttributeMode;
    @synchronized(_items) {
        if (err == ENOENT && c.op == FS_LOOKUP)
            _items[@(c.parent)].missed = YES;
        CollabItem *item = err ? nil : [self item:e.ino];
        if (item)
            item.snapshot = e;
        reply(item, err ? nil : name, failure(err));
    }
}
- (void)lookupItemNamed:(FSFileName *)name
            inDirectory:(FSItem *)dir
           replyHandler:(void (^)(FSItem *, FSFileName *, NSError *))reply {
    [self resolve:(FsCall){.op = FS_LOOKUP, .parent = slot(dir)}
              name:name
        attributes:nil
             reply:reply];
}
- (void)createItemNamed:(FSFileName *)name
                   type:(FSItemType)type
            inDirectory:(FSItem *)dir
             attributes:(FSItemSetAttributesRequest *)attrs
           replyHandler:(void (^)(FSItem *, FSFileName *, NSError *))reply {
    if (type != FSItemTypeFile && type != FSItemTypeDirectory) {
        reply(nil, nil, failure(ENOTSUP));
        return;
    }
    BOOL folder = type == FSItemTypeDirectory;
    unsigned mode = [attrs isValid:FSItemAttributeMode] ? attrs.mode : folder ? 0755 : 0644;
    FsCall c = {.op = FS_CREATE,
                .parent = slot(dir),
                .mode = (folder ? S_IFDIR : S_IFREG) | (mode & 0777)};
    [self resolve:c name:name attributes:attrs reply:reply];
}
- (void)removeItem:(FSItem *)item
             named:(FSFileName *)name
     fromDirectory:(FSItem *)dir
      replyHandler:(void (^)(NSError *))reply {
    FsCall c = {.op = FS_REMOVE, .ino = slot(item), .parent = slot(dir)};
    reply(failure(copyName(c.name, name) ? request(_endpoint, c, NULL, NULL, 0, NULL, NULL)
                                         : EINVAL));
}
- (void)renameItem:(FSItem *)item
       inDirectory:(FSItem *)dir
             named:(FSFileName *)name
         toNewName:(FSFileName *)dest
       inDirectory:(FSItem *)target
          overItem:(FSItem *)old
      replyHandler:(void (^)(FSFileName *, NSError *))reply {
    FsCall c = {.op = FS_RENAME,
                .ino = slot(item),
                .parent = slot(dir),
                .target = slot(target),
                .replaced = slot(old)};
    int err = copyName(c.name, name) && copyName(c.dest, dest)
                  ? request(_endpoint, c, NULL, NULL, 0, NULL, NULL)
                  : EINVAL;
    reply(err ? nil : dest, failure(err));
}
- (void)getAttributes:(FSItemGetAttributesRequest *)attrs
               ofItem:(FSItem *)item
         replyHandler:(void (^)(FSItemAttributes *, NSError *))reply {
    FsEntry e;
    int err = request(_endpoint, (FsCall){.op = FS_STAT, .ino = slot(item)}, NULL, &e,
                      sizeof(e), NULL, NULL);
    reply(err ? nil : attributes(e), failure(err));
}
- (void)setAttributes:(FSItemSetAttributesRequest *)a
               onItem:(FSItem *)item
         replyHandler:(void (^)(FSItemAttributes *, NSError *))reply {
    FsCall c = {.op = FS_SET, .ino = slot(item)};
    FSItemAttribute used = 0;
    if ([a isValid:FSItemAttributeMode]) {
        used |= FSItemAttributeMode;
        c.mask |= FS_MODE;
        c.mode = a.mode;
    }
    if ([a isValid:FSItemAttributeSize]) {
        used |= FSItemAttributeSize;
        c.mask |= FS_SIZE;
        c.length = a.size;
    }
    if ([a isValid:FSItemAttributeModifyTime]) {
        used |= FSItemAttributeModifyTime;
        c.mask |= FS_MTIME;
        c.mtime = a.modifyTime.tv_sec;
    }
    FsEntry e;
    int err = used ? request(_endpoint, c, NULL, &e, sizeof(e), NULL, NULL) : ENOTSUP;
    if (!err) {
        a.consumedAttributes = used;
        ((CollabItem *)item).snapshot = e;
    }
    reply(err ? nil : attributes(e), failure(err));
}
- (void)enumerateDirectory:(FSItem *)dir
          startingAtCookie:(FSDirectoryCookie)cookie
                  verifier:(FSDirectoryVerifier)verifier
       providingAttributes:(FSItemGetAttributesRequest *)attrs
               usingPacker:(FSDirectoryEntryPacker *)packer
              replyHandler:(void (^)(FSDirectoryVerifier, NSError *))reply {
    uint64_t rev = 0;
    FsCall c = {.op = FS_LIST, .ino = slot(dir), .offset = cookie > 2 ? cookie - 2 : 0};
    if (!attrs && cookie < 2) {
        FsEntry e;
        int err = request(_endpoint, (FsCall){.op = FS_STAT, .ino = c.ino}, NULL, &e, sizeof(e),
                          NULL, &rev);
        if (err) {
            reply(0, failure(err));
            return;
        }
        for (; cookie < 2; cookie++) {
            if (![packer packEntryWithName:[FSFileName nameWithCString:cookie ? ".." : "."]
                                  itemType:FSItemTypeDirectory
                                    itemID:cookie ? e.parent + 1 : e.ino + 1
                                nextCookie:cookie + 1
                                attributes:nil]) {
                reply(rev, nil);
                return;
            }
        }
    }
    for (;;) {
        FsEntry page[FS_PAGE];
        size_t bytes = 0;
        int err = request(_endpoint, c, NULL, page, sizeof(page), &bytes, &rev);
        if (err || bytes % sizeof(*page)) {
            reply(0, failure(err ?: EPROTO));
            return;
        }
        for (size_t i = 0; i < bytes / sizeof(*page); i++) {
            FsEntry e = page[i];
            if (e.cookie <= c.offset || !memchr(e.name, 0, sizeof(e.name))) {
                reply(0, failure(EPROTO));
                return;
            }
            if (![packer
                    packEntryWithName:[FSFileName nameWithCString:e.name]
                             itemType:S_ISDIR(e.mode) ? FSItemTypeDirectory : FSItemTypeFile
                               itemID:e.ino + 1
                           nextCookie:e.cookie + 2
                           attributes:attrs ? attributes(e) : nil]) {
                reply(rev, nil);
                return;
            }
            c.offset = e.cookie;
        }
        if (bytes < sizeof(page))
            break;
    }
    reply(rev, nil);
}
- (void)readFromFile:(FSItem *)item
              offset:(off_t)off
              length:(size_t)len
          intoBuffer:(FSMutableFileDataBuffer *)buf
        replyHandler:(void (^)(size_t, NSError *))reply {
    if (off < 0 || len > buf.length) {
        reply(0, failure(EINVAL));
        return;
    }
    size_t done = 0;
    while (done < len) {
        FsCall c = {.op = FS_READ,
                    .ino = slot(item),
                    .offset = off + done,
                    .length = MIN(len - done, FS_CHUNK)};
        size_t n = 0;
        int err =
            request(_endpoint, c, NULL, (char *)buf.mutableBytes + done, c.length, &n, NULL);
        if (err) {
            reply(done, failure(err));
            return;
        }
        done += n;
        if (n < c.length)
            break;
    }
    reply(done, nil);
}
- (void)writeContents:(NSData *)data
               toFile:(FSItem *)item
             atOffset:(off_t)off
         replyHandler:(void (^)(size_t, NSError *))reply {
    if (off < 0 || (uint64_t)off > self.maximumFileSize ||
        data.length > self.maximumFileSize - off) {
        reply(0, failure(off < 0 ? EINVAL : EFBIG));
        return;
    }
    size_t done = 0;
    while (done < data.length) {
        FsCall c = {.op = FS_WRITE,
                    .ino = slot(item),
                    .offset = off + done,
                    .length = MIN(data.length - done, FS_CHUNK)};
        int err = request(_endpoint, c, (const char *)data.bytes + done, NULL, 0, NULL, NULL);
        if (err) {
            reply(done, failure(err));
            return;
        }
        done += c.length;
        CollabItem *file = (CollabItem *)item;
        FsEntry known = file.snapshot;
        known.size = MAX(known.size, c.offset + c.length);
        file.snapshot = known;
    }
    reply(done, nil);
}
- (void)createLinkToItem:(FSItem *)item
                   named:(FSFileName *)name
             inDirectory:(FSItem *)dir
            replyHandler:(void (^)(FSFileName *, NSError *))reply {
    reply(nil, failure(ENOTSUP));
}
- (void)readSymbolicLink:(FSItem *)item replyHandler:(void (^)(FSFileName *, NSError *))reply {
    reply(nil, failure(EINVAL));
}
- (void)createSymbolicLinkNamed:(FSFileName *)name
                    inDirectory:(FSItem *)dir
                     attributes:(FSItemSetAttributesRequest *)attrs
                   linkContents:(FSFileName *)contents
                   replyHandler:(void (^)(FSItem *, FSFileName *, NSError *))reply {
    reply(nil, nil, failure(ENOTSUP));
}
@end

// A peer can change bytes without a local write or even a size change.
API_AVAILABLE(macos(27.0))
@interface LiveCollabVolume : CollabVolume <FSVolumeDataCacheHandler>
@property(strong) dispatch_source_t watcher;
@property uint64_t revision;
@property BOOL directoryRefreshUnsupported;
@end

@implementation LiveCollabVolume
// Data invalidation alone leaves the old EOF in the kernel. Retire changed
// items after close so the next lookup obtains fresh attributes. Never hold
// the item lock across a kernel call that can trigger reclaim.
- (void)refresh {
    FsEntry root;
    uint64_t revision;
    if (request(self.endpoint, (FsCall){.op = FS_STAT, .ino = 1}, NULL, &root,
                sizeof(root), NULL, &revision) || revision == _revision)
        return;
    NSArray *items;
    @synchronized(self.items) {
        items = self.items.allValues;
    }
    BOOL retry = NO;
    for (CollabItem *item in items) {
        if (!self.watcher)
            return;
        FsEntry old = item.snapshot, now;
        if (item.missed && !self.directoryRefreshUnsupported) {
            item.missed = NO;
            NSError *error = [self setCacheStateForItem:item cacheMode:FSDataCacheModeNone
                                coherencyType:FSKernelCacheCoherencyTypeNoCache
                              coherencyAction:FSKernelCacheCoherencyActionPushInvalidate];
            if (error) {
                // Early macOS 27 builds reject directory cache operations.
                // Avoid repeating a failed kernel request on every revision.
                self.directoryRefreshUnsupported = YES;
                NSLog(@"CollabFS directory refresh unavailable (%ld). Remount if a new name stays hidden.",
                      (long)error.code);
            }
        }
        if (!old.ino || old.ino == 1)
            continue;
        int err = request(self.endpoint, (FsCall){.op = FS_STAT, .ino = old.ino},
                          NULL, &now, sizeof(now), NULL, NULL);
        if (err && err != ESTALE)
            return;
        if (!err && old.size == now.size && old.parent == now.parent &&
            old.mode == now.mode && !strncmp(old.name, now.name, sizeof(old.name)))
            continue;
        @synchronized(self.items) {
            if (self.items[@(old.ino)] != item)
                continue;
            if (item.opens) {
                retry = YES;
                continue;
            }
        }
        if ([self setCacheStateForItem:item cacheMode:FSDataCacheModeNone
                         coherencyType:FSKernelCacheCoherencyTypeNoCache
                       coherencyAction:FSKernelCacheCoherencyActionRevoke])
            retry = YES;
    }
    if (!retry)
        _revision = revision;
}
- (void)mountWithOptions:(FSTaskOptions *)options replyHandler:(void (^)(NSError *))reply {
    int err = [self command:FS_MOUNT];
    if (!err) {
        _revision = 0;
        self.directoryRefreshUnsupported = NO;
        dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
            dispatch_queue_create("CollabFS.refresh", DISPATCH_QUEUE_SERIAL));
        __weak LiveCollabVolume *volume = self;
        dispatch_source_set_event_handler(timer, ^{ [volume refresh]; });
        dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
        self.watcher = timer;
        dispatch_resume(timer);
    }
    reply(failure(err));
}
- (void)unmountWithReplyHandler:(void (^)(void))reply {
    dispatch_source_t timer = self.watcher;
    self.watcher = nil;
    if (timer)
        dispatch_source_cancel(timer);
    [super unmountWithReplyHandler:reply];
}
- (void)openItem:(FSItem *)item modes:(FSVolumeOpenModes)modes
       cacheMode:(FSDataCacheMode)mode context:(FSContext *)context
    replyHandler:(void (^)(FSOpenItemResult *, NSError *))reply {
    @synchronized(self.items) {
        ((CollabItem *)item).opens++;
    }
    reply([[FSOpenItemResult alloc] initWithGrantedCoherency:FSKernelCacheCoherencyTypeNoCache], nil);
}
- (void)closeItem:(FSItem *)item context:(FSContext *)context
     replyHandler:(void (^)(void))reply {
    @synchronized(self.items) {
        CollabItem *file = (CollabItem *)item;
        if (file.opens)
            file.opens--;
    }
    reply();
}
- (void)upgradeItem:(FSItem *)item cacheMode:(FSDataCacheMode)mode
            context:(FSContext *)context
       replyHandler:(void (^)(FSUpgradeItemResult *, NSError *))reply {
    reply([[FSUpgradeItemResult alloc] initWithGrantedCoherency:FSKernelCacheCoherencyTypeNoCache], nil);
}
@end

// The only security-scoped URL is the daemon's private pipe directory.
static NSURL *endpoint(FSResource *resource) {
    if (![resource isKindOfClass:FSPathURLResource.class])
        return nil;
    NSURL *url = ((FSPathURLResource *)resource).url;
    NSString *base = [NSString stringWithFormat:@"/private/tmp/git-collab-%u", geteuid()];
    NSString *name = url.lastPathComponent;
    return url.isFileURL && [url.path.stringByDeletingLastPathComponent isEqual:base] &&
                   [name hasPrefix:@"volume."] && name.length == 13
               ? url
               : nil;
}

@implementation CollabFileSystem {
    NSURL *_url;
    BOOL _scoped;
    FSContainerIdentifier *_identifier;
}
- (int)check:(NSURL *)url {
    struct stat st;
    if (lstat(url.fileSystemRepresentation, &st)) {
        int err = errno;
        NSLog(@"CollabFS resource stat failed (%d)", err);
        return err;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077))
        return EACCES;
    FsEntry root;
    int err = request(url, (FsCall){.op = FS_STAT, .ino = 1}, NULL, &root, sizeof(root), NULL,
                      NULL);
    if (err)
        NSLog(@"CollabFS root RPC failed (%d)", err);
    return err;
}
- (FSContainerIdentifier *)identifier {
    if (!_identifier)
        _identifier = [[FSContainerIdentifier alloc] initWithUUID:NSUUID.UUID];
    return _identifier;
}
- (void)probeResource:(FSResource *)resource
         replyHandler:(void (^)(FSProbeResult *, NSError *))reply {
    NSURL *url = endpoint(resource);
    BOOL scoped = [url startAccessingSecurityScopedResource];
    int err = url ? [self check:url] : EINVAL;
    if (scoped)
        [url stopAccessingSecurityScopedResource];
    reply(err ? nil
              : [FSProbeResult usableProbeResultWithName:@"Collab for Git"
                                             containerID:self.identifier],
          failure(err));
}
- (void)loadResource:(FSResource *)resource
             options:(FSTaskOptions *)options
        replyHandler:(void (^)(FSVolume *, NSError *))reply {
    NSURL *url = endpoint(resource);
    if (_url || !url) {
        reply(nil, failure(_url ? EBUSY : EINVAL));
        return;
    }
    BOOL scoped = [url startAccessingSecurityScopedResource];
    int err = [self check:url];
    if (err) {
        if (scoped)
            [url stopAccessingSecurityScopedResource];
        reply(nil, failure(err));
        return;
    }
    _url = url;
    _scoped = scoped;
    Class volumeClass = CollabVolume.class;
    if (@available(macOS 27, *))
        volumeClass = LiveCollabVolume.class;
    CollabVolume *v =
        [[volumeClass alloc] initWithVolumeID:self.identifier.volumeIdentifier
                                    volumeName:[FSFileName nameWithCString:"Collab for Git"]];
    v.endpoint = url;
    v.items = [NSMutableDictionary dictionary];
    self.containerStatus = FSContainerStatus.ready;
    reply(v, nil);
}
- (void)unloadResource:(FSResource *)resource
               options:(FSTaskOptions *)options
          replyHandler:(void (^)(NSError *))reply {
    if (_scoped)
        [_url stopAccessingSecurityScopedResource];
    _url = nil;
    _scoped = NO;
    _identifier = nil;
    self.containerStatus = [FSContainerStatus notReadyWithStatus:failure(ENOTCONN)];
    reply(nil);
}
@end
