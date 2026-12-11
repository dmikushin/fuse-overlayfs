// Differential test of `impl fmt::Display for Operation` (fuser 0.17.0 ll/request.rs
// 1941-2124) for every variant.
//
// The expected strings are the output of ~/scratch/fuse-overlayfs/fuser-port/tools/
// fmt_ops_oracle.rs: a Rust program that reproduces each arm of that impl verbatim over
// stub types declared exactly as fuser declares them, compiled with rustc. So these
// expectations come from the Rust compiler, not from my reading of the Rust: an arm whose
// format string, argument order or Debug shape differs fails here.

#include "fuse/ll/request.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace {

using namespace ovl::fuse::ll; // NOLINT: the test mirrors fuser's ll::op names

template <class T> Operation make(T value) {
    return Operation{OperationPayload{std::in_place_type<T>, std::move(value)}};
}

void expect(const char *name, const Operation &op, const std::string &expected) {
    EXPECT_EQ(op.format(), expected) << name;
}

} // namespace

TEST(LlRequestDisplay, test_all_variants) {
    const fuse_in_header header42 = [] {
        fuse_in_header h{};
        h.nodeid = 42;
        return h;
    }();

    // Lookup / Forget / GetAttr
    expect("Lookup", make(Lookup{"foo.txt"}), "LOOKUP name \"foo.txt\"");
    {
        fuse_forget_in a{};
        a.nlookup = 3;
        expect("Forget", make(Forget{a}), "FORGET nlookup 3");
    }
    {
        fuse_getattr_in a{};
        expect("GetAttr", make(GetAttr{a}), "GETATTR");
    }
    expect("ReadLink", make(ReadLink{}), "READLINK");
    expect("SymLink", make(SymLink{"tgt", "lnk"}), "SYMLINK target \"tgt\", link_name \"lnk\"");

    // MkNod / MkDir / Unlink / RmDir
    {
        fuse_mknod_in a{};
        a.mode = 0x1a4;
        a.rdev = 0;
        expect("MkNod", make(MkNod{a, "foo.txt"}), "MKNOD name \"foo.txt\", mode 0o644, rdev 0");
    }
    {
        fuse_mkdir_in a{};
        a.mode = 0x1ed;
        expect("MkDir", make(MkDir{a, "d"}), "MKDIR name \"d\", mode 0o755");
    }
    expect("Unlink", make(Unlink{"f"}), "UNLINK name \"f\"");
    expect("RmDir", make(RmDir{"d"}), "RMDIR name \"d\"");

    // Rename / Link
    {
        fuse_rename_in a{};
        a.newdir = 7;
        expect("Rename", make(Rename{header42, a, "a", "b"}),
               "RENAME src FilenameInDir { dir: INodeNo(42), name: \"a\" }, dest FilenameInDir "
               "{ dir: INodeNo(7), name: \"b\" }");
    }
    {
        fuse_link_in a{};
        a.oldnodeid = 5;
        expect("Link", make(Link{header42, a, "lnk"}),
               "LINK ino INodeNo(5), dest FilenameInDir { dir: INodeNo(42), name: \"lnk\" }");
    }

    // Open / Read / Write
    {
        fuse_open_in a{};
        a.flags = 0x8002;
        expect("Open", make(Open{a}), "OPEN flags 0x8002");
    }
    {
        fuse_read_in a{};
        a.fh = 3;
        a.offset = 5;
        a.size = 4096;
        expect("ReadOk", make(Read{a}), "READ fh FileHandle(3), offset Ok(5), size 4096");
    }
    {
        // offset above i64::MAX is out of range: validate_off_t rejects it.
        fuse_read_in a{};
        a.fh = 3;
        a.offset = 0x8000000000000000ULL;
        a.size = 4096;
        expect("ReadErr", make(Read{a}), "READ fh FileHandle(3), offset Err(Errno(22)), size 4096");
    }
    {
        fuse_write_in a{};
        a.fh = 3;
        a.offset = 0;
        a.size = 16;
        a.write_flags = 1;
        expect("Write", make(Write{a, std::string_view("0123456789abcdef")}),
               "WRITE fh FileHandle(3), offset Ok(0), size 16, write flags 0x1");
    }
    expect("StatFs", make(StatFs{}), "STATFS");

    // Release: flags of OpenFlags is i32, printed as LowerHex of the bit pattern
    {
        fuse_release_in a{};
        a.fh = 3;
        a.flags = 0;
        a.release_flags = 2; // FUSE_RELEASE_FLOCK_UNLOCK
        a.lock_owner = 7;
        expect("ReleaseSome", make(Release{a}),
               "RELEASE fh FileHandle(3), flags 0x0, flush false, lock owner Some(LockOwner(7))");
    }
    {
        fuse_release_in a{};
        a.fh = 3;
        a.flags = -1;
        a.release_flags = 1; // FUSE_RELEASE_FLUSH
        expect("ReleaseNone", make(Release{a}),
               "RELEASE fh FileHandle(3), flags 0xffffffff, flush true, lock owner None");
    }
    {
        fuse_fsync_in a{};
        a.fh = 3;
        a.fsync_flags = 1;
        expect("FSync", make(FSync{a}), "FSYNC fh FileHandle(3), fsync fdatasync true");
    }

    // XAttrs
    {
        fuse_setxattr_in a{};
        a.size = 4;
        a.flags = 0;
        expect("SetXAttr", make(SetXAttr{a, "user.x", "abcd"}),
               "SETXATTR name \"user.x\", size 4, flags 0x0");
    }
    {
        fuse_getxattr_in a{};
        a.size = 0;
        expect("GetXAttrGetSize", make(GetXAttr{a, "user.x"}),
               "GETXATTR name \"user.x\", size GetSize(GetXAttrSize)");
    }
    {
        fuse_getxattr_in a{};
        a.size = 4096;
        expect("GetXAttrSize", make(GetXAttr{a, "user.x"}),
               "GETXATTR name \"user.x\", size Size(4096)");
    }
    {
        fuse_getxattr_in a{};
        a.size = 0;
        expect("ListXAttr", make(ListXAttr{a}), "LISTXATTR size 0");
    }
    expect("RemoveXAttr", make(RemoveXAttr{"user.x"}), "REMOVEXATTR name \"user.x\"");

    // Flush / Init
    {
        fuse_flush_in a{};
        a.fh = 3;
        a.lock_owner = 7;
        expect("Flush", make(Flush{a}), "FLUSH fh FileHandle(3), lock owner LockOwner(7)");
    }
    {
        fuse_init_in a{};
        a.major = 7;
        a.minor = 8;
        a.max_readahead = 4096;
        a.flags = 1u << 30; // FUSE_INIT_EXT: capabilities include flags2 << 32
        expect("Init", make(Init{header42, a}),
               "INIT kernel ABI 7.8, capabilities 0x40000000, max readahead 4096");
    }

    // Directories
    {
        fuse_open_in a{};
        a.flags = 1;
        expect("OpenDir", make(OpenDir{a}), "OPENDIR flags 0x1");
    }
    {
        fuse_read_in a{};
        a.fh = 3;
        a.offset = 0;
        a.size = 4096;
        expect("ReadDir", make(ReadDir{a}), "READDIR fh FileHandle(3), offset 0, size 4096");
    }
    {
        fuse_release_in a{};
        a.fh = 3;
        a.flags = 0;
        a.release_flags = 3; // FUSE_RELEASE_FLUSH | FUSE_RELEASE_FLOCK_UNLOCK
        a.lock_owner = 9;
        expect("ReleaseDir", make(ReleaseDir{a}),
               "RELEASEDIR fh FileHandle(3), flags 0x0, flush true, lock owner Some(LockOwner(9))");
    }
    {
        fuse_fsync_in a{};
        a.fh = 3;
        a.fsync_flags = 0;
        // The colon after "fdatasync" is in fuser's string and only in FSyncDir's.
        expect("FSyncDir", make(FSyncDir{a}), "FSYNCDIR fh FileHandle(3), fsync fdatasync: false");
    }

    // Locks
    {
        fuse_lk_in a{};
        a.fh = 3;
        a.owner = 7;
        expect("GetLk", make(GetLk{a}), "GETLK fh FileHandle(3), lock owner LockOwner(7)");
    }
    {
        fuse_lk_in a{};
        a.fh = 3;
        a.owner = 7;
        expect("SetLk", make(SetLk{a}), "SETLK fh FileHandle(3), lock owner LockOwner(7)");
    }
    {
        fuse_lk_in a{};
        a.fh = 3;
        a.owner = 7;
        SetLk s{a};
        s.wait = true;
        expect("SetLkW", make(s), "SETLKW fh FileHandle(3), lock owner LockOwner(7)");
    }

    // Access / Create
    {
        fuse_access_in a{};
        a.mask = 5;
        expect("Access", make(Access{a}), "ACCESS mask 0o005");
    }
    {
        fuse_access_in a{};
        a.mask = 0;
        expect("AccessZero", make(Access{a}), "ACCESS mask 0o000");
    }
    {
        fuse_create_in a{};
        a.mode = 0x1a4;
        a.flags = 0x241;
        expect("Create", make(Create{a, "new"}), "CREATE name \"new\", mode 0o644, flags 0x241");
    }

    // Interrupt / BMap / Destroy
    {
        fuse_interrupt_in a{};
        a.unique = 0xdeadbeef;
        expect("Interrupt", make(Interrupt{a}), "INTERRUPT unique RequestId(3735928559)");
    }
    {
        fuse_bmap_in a{};
        a.blocksize = 512;
        a.block = 17;
        expect("BMap", make(BMap{a}), "BMAP blocksize 512, ids 17");
    }
    expect("Destroy", make(Destroy{}), "DESTROY");

    // IoCtl / Poll / NotifyReply
    {
        fuse_ioctl_in a{};
        a.fh = 3;
        a.cmd = 0x80046612;
        a.in_size = 8;
        a.flags = 2;
        expect("IoCtl", make(IoCtl{a, std::string_view("01234567")}),
               "IOCTL fh FileHandle(3), cmd 2147771922, data size 8, flags 0x2");
    }
    {
        fuse_poll_in a{};
        a.fh = 3;
        expect("Poll", make(Poll{a}), "POLL fh FileHandle(3)");
    }
    expect("NotifyReply", make(NotifyReply{std::string_view("x")}), "NOTIFYREPLY");

    // BatchForget: the nodes slice is the raw fuse_forget_one array
    {
        fuse_batch_forget_in a{};
        a.count = 2;
        fuse_forget_one nodes[2];
        std::memset(nodes, 0, sizeof(nodes));
        nodes[0].nodeid = 1;
        nodes[0].nlookup = 2;
        nodes[1].nodeid = 3;
        nodes[1].nlookup = 4;
        const std::string_view bytes(reinterpret_cast<const char *>(nodes), sizeof(nodes));
        expect("BatchForget", make(BatchForget{a, bytes}),
               "BATCHFORGET nodes [fuse_forget_one { nodeid: 1, nlookup: 2 }, fuse_forget_one { "
               "nodeid: 3, nlookup: 4 }]");
        fuse_batch_forget_in empty_arg{};
        empty_arg.count = 0;
        expect("BatchForgetEmpty", make(BatchForget{empty_arg, std::string_view()}),
               "BATCHFORGET nodes []");
    }

    // FAllocate / ReadDirPlus
    {
        fuse_fallocate_in a{};
        expect("FAllocate", make(FAllocate{a}), "FALLOCATE");
    }
    {
        fuse_read_in a{};
        a.fh = 3;
        a.offset = 128;
        a.size = 4096;
        expect("ReadDirPlus", make(ReadDirPlus{a}),
               "READDIRPLUS fh FileHandle(3), offset 128, size 4096");
    }

    // Rename2
    {
        fuse_rename2_in a{};
        a.newdir = 7;
        expect("Rename2", make(Rename2{a, "a", "b", INodeNo(42)}),
               "RENAME2 from FilenameInDir { dir: INodeNo(42), name: \"a\" }, to FilenameInDir { "
               "dir: INodeNo(7), name: \"b\" }");
    }

    // Lseek
    {
        fuse_lseek_in a{};
        a.fh = 3;
        a.offset = 4096;
        a.whence = 3;
        expect("Lseek", make(Lseek{a}), "LSEEK fh FileHandle(3), offset 4096, whence 3");
    }

    // CopyFileRange: Offset and inode both print through their Result
    {
        fuse_copy_file_range_in a{};
        a.fh_in = 1;
        a.off_in = 0;
        a.nodeid_out = 7;
        a.fh_out = 2;
        a.off_out = 9;
        a.len = 512;
        expect("CopyFileRange", make(CopyFileRange{header42, a}),
               "COPY_FILE_RANGE src Ok(CopyFileRangeFile { inode: INodeNo(42), file_handle: "
               "FileHandle(1), offset: 0 }), dest Ok(CopyFileRangeFile { inode: INodeNo(7), "
               "file_handle: FileHandle(2), offset: 9 }), len 512");
    }
    {
        fuse_copy_file_range_in a{};
        a.fh_in = 1;
        a.off_in = 0;
        a.nodeid_out = 7;
        a.fh_out = 2;
        a.off_out = -1; // as u64 it is above i64::MAX: dest() rejects it
        a.len = 512;
        expect("CopyFileRangeErr", make(CopyFileRange{header42, a}),
               "COPY_FILE_RANGE src Ok(CopyFileRangeFile { inode: INodeNo(42), file_handle: "
               "FileHandle(1), offset: 0 }), dest Err(Errno(22)), len 512");
    }

    {
        fuse_init_in a{};
        expect("CuseInit", make(CuseInit{a}), "CUSE_INIT");
    }
}
