#import "../macos/CollabFS.h"
#include <assert.h>

// FSKit normally creates these two output buffers inside the mount process.
// NSMutableData provides mutableBytes and length for readFromFile.
@interface Packer : NSObject
@property NSUInteger count;
@property FSDirectoryCookie last;
@end
@implementation Packer
- (BOOL)packEntryWithName:(FSFileName *)name
                 itemType:(FSItemType)type
                   itemID:(FSItemID)ino
               nextCookie:(FSDirectoryCookie)cookie
               attributes:(FSItemAttributes *)attrs {
    if (_count == 3)
        return NO;
    assert(cookie > _last && ino > 0 && name.data.length);
    _last = cookie;
    _count++;
    return YES;
}
@end

static void check(NSError *err) {
    if (err) {
        NSLog(@"FSKit callback failed %@", err);
        exit(1);
    }
}
static FSFileName *name(const char *s) {
    return [FSFileName nameWithCString:s];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        assert(argc == 2);
        NSURL *url = [NSURL fileURLWithPath:@(argv[1]) isDirectory:YES];
        FSResource *res = [[FSPathURLResource alloc] initWithURL:url writable:YES];
        CollabFileSystem *fs = [CollabFileSystem new];
        [fs probeResource:res
             replyHandler:^(FSProbeResult *r, NSError *err) {
               check(err);
               assert(r);
             }];
        __block id<FSVolumeOperations, FSVolumeReadWriteOperations> v;
        [fs loadResource:res
                 options:(id)kCFNull
            replyHandler:^(FSVolume *vol, NSError *err) {
              check(err);
              v = (id)vol;
            }];
        assert(v && v.volumeStatistics.blockSize);
        __block FSItem *root, *file, *folder;
        [v activateWithOptions:(id)kCFNull
                  replyHandler:^(FSItem *item, NSError *err) {
                    check(err);
                    root = item;
                  }];
        assert(root);
        [v mountWithOptions:(id)kCFNull
               replyHandler:^(NSError *err) {
                 check(err);
               }];
        [v lookupItemNamed:name(".git")
               inDirectory:root
              replyHandler:^(FSItem *item, FSFileName *n, NSError *err) {
                assert(!item && err.code == ENOENT);
              }];
        __block FSItem *peer;
        [v lookupItemNamed:name("0")
               inDirectory:root
              replyHandler:^(FSItem *item, FSFileName *n, NSError *err) {
                check(err);
                peer = item;
              }];
        NSMutableData *incoming = [NSMutableData dataWithLength:4];
        [v readFromFile:peer
                  offset:0
                  length:4
              intoBuffer:(id)incoming
            replyHandler:^(size_t n, NSError *err) {
              check(err);
              assert(n == 4 && !memcmp(incoming.bytes, "peer", 4));
            }];
        Packer *p = [Packer new];
        __block FSDirectoryVerifier rev = 0;
        NSUInteger total = 0;
        do {
            p.count = 0;
            [v enumerateDirectory:root
                   startingAtCookie:p.last
                           verifier:rev
                providingAttributes:nil
                        usingPacker:(id)p
                       replyHandler:^(FSDirectoryVerifier r, NSError *err) {
                         check(err);
                         rev = r;
                       }];
            assert(rev);
            total += p.count;
        } while (p.count == 3);
        assert(total == 72);
        FSItemSetAttributesRequest *a = [FSItemSetAttributesRequest new];
        a.mode = 0755;
        [v createItemNamed:name("folder")
                      type:FSItemTypeDirectory
               inDirectory:root
                attributes:a
              replyHandler:^(FSItem *item, FSFileName *n, NSError *err) {
                check(err);
                folder = item;
              }];
        a = [FSItemSetAttributesRequest new];
        a.mode = 0644;
        [v createItemNamed:name("temp")
                      type:FSItemTypeFile
               inDirectory:root
                attributes:a
              replyHandler:^(FSItem *item, FSFileName *n, NSError *err) {
                check(err);
                file = item;
              }];
        assert(file && folder);
        NSData *data = [NSData dataWithBytes:"Mac\0FS!" length:7];
        [v writeContents:data
                  toFile:file
                atOffset:0
            replyHandler:^(size_t n, NSError *err) {
              check(err);
              assert(n == 7);
            }];
        a = [FSItemSetAttributesRequest new];
        a.size = 6;
        [v setAttributes:a
                  onItem:file
            replyHandler:^(FSItemAttributes *out, NSError *err) {
              check(err);
              assert(out.size == 6);
            }];
        [v renameItem:file
             inDirectory:root
                   named:name("temp")
               toNewName:name("result")
             inDirectory:folder
                overItem:nil
            replyHandler:^(FSFileName *n, NSError *err) {
              check(err);
            }];
        [v lookupItemNamed:name("result")
               inDirectory:folder
              replyHandler:^(FSItem *item, FSFileName *n, NSError *err) {
                check(err);
                assert(item == file);
              }];
        [v removeItem:file
                    named:name("temp")
            fromDirectory:root
             replyHandler:^(NSError *err) {
               assert(err.code == ESTALE);
             }];
        NSMutableData *buf = [NSMutableData dataWithLength:12];
        [v readFromFile:file
                  offset:0
                  length:12
              intoBuffer:(id)buf
            replyHandler:^(size_t n, NSError *err) {
              check(err);
              assert(n == 6 && !memcmp(buf.bytes, data.bytes, 6));
            }];
        [v removeItem:peer
                    named:name("0")
            fromDirectory:root
             replyHandler:^(NSError *err) {
               check(err);
             }];
        [v readFromFile:peer
                  offset:0
                  length:4
              intoBuffer:(id)buf
            replyHandler:^(size_t n, NSError *err) {
              check(err);
              assert(n == 4 && !memcmp(buf.bytes, "peer", 4));
            }];
        [v synchronizeWithFlags:0
                   replyHandler:^(NSError *err) {
                     check(err);
                   }];
        [v unmountWithReplyHandler:^{
        }];
        [v deactivateWithOptions:0
                    replyHandler:^(NSError *err) {
                      check(err);
                    }];
        [fs unloadResource:res
                   options:(id)kCFNull
              replyHandler:^(NSError *err) {
                check(err);
              }];
        puts("ok  FSKit probe, activate, peer read, paged enumeration, create, binary write, "
             "truncate, rename, stale remove, open unlink, read, sync, unload");
    }
}
