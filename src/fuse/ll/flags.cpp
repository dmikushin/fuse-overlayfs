// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser: the constants of ll/flags/*.rs, access_flags.rs, rename_flags.rs. bitflags! declares each
// constant with its value in Rust; here each is declared in the header (static const) and defined
// once, here, so that it is one complete object with a unique address that a reference can bind
// to.
//
// The values are the draft-POSIX/linux numbers fuser reads from libc (FUSE_* from <linux/fuse.h>,
// F_*/R_* from <unistd.h>, RENAME_* from <stdio.h>); they are written out because <linux/fuse.h>
// must not be included (PLAN2 section 2: its macros collide with the names of ll/fuse_abi.hpp).

#include "fuse/ll/flags.hpp"
#include "fuse/ll/poll_events.hpp"

#include <stdio.h>
#include <unistd.h>

namespace ovl::fuse::ll {

// fuser: FopenFlags
const FopenFlags FopenFlags::FOPEN_DIRECT_IO = FopenFlags(1 << 0);
const FopenFlags FopenFlags::FOPEN_KEEP_CACHE = FopenFlags(1 << 1);
const FopenFlags FopenFlags::FOPEN_NONSEEKABLE = FopenFlags(1 << 2);
const FopenFlags FopenFlags::FOPEN_CACHE_DIR = FopenFlags(1 << 3);
const FopenFlags FopenFlags::FOPEN_STREAM = FopenFlags(1 << 4);
const FopenFlags FopenFlags::FOPEN_NOFLUSH = FopenFlags(1 << 5);
const FopenFlags FopenFlags::FOPEN_PARALLEL_DIRECT_WRITES = FopenFlags(1 << 6);
const FopenFlags FopenFlags::FOPEN_PASSTHROUGH = FopenFlags(1 << 7);

// fuser: WriteFlags
const WriteFlags WriteFlags::FUSE_WRITE_CACHE = WriteFlags(1 << 0);
const WriteFlags WriteFlags::FUSE_WRITE_LOCKOWNER = WriteFlags(1 << 1);
const WriteFlags WriteFlags::FUSE_WRITE_KILL_SUIDGID = WriteFlags(1 << 2);

// fuser: IoctlFlags
const IoctlFlags IoctlFlags::FUSE_IOCTL_COMPAT_ = IoctlFlags(1 << 0);
const IoctlFlags IoctlFlags::FUSE_IOCTL_UNRESTRICTED_ = IoctlFlags(1 << 1);
const IoctlFlags IoctlFlags::FUSE_IOCTL_RETRY_ = IoctlFlags(1 << 2);
const IoctlFlags IoctlFlags::FUSE_IOCTL_32BIT_ = IoctlFlags(1 << 3);
const IoctlFlags IoctlFlags::FUSE_IOCTL_DIR_ = IoctlFlags(1 << 4);
const IoctlFlags IoctlFlags::FUSE_IOCTL_COMPAT_X32_ = IoctlFlags(1 << 5);

// fuser: RenameFlags (libc::RENAME_NOREPLACE etc.)
const RenameFlags RenameFlags::RENAME_NOREPLACE_ = RenameFlags(RENAME_NOREPLACE);
const RenameFlags RenameFlags::RENAME_EXCHANGE_ = RenameFlags(RENAME_EXCHANGE);
const RenameFlags RenameFlags::RENAME_WHITEOUT_ = RenameFlags(RENAME_WHITEOUT);

// fuser: AccessFlags (libc::F_OK, X_OK, W_OK, R_OK)
const AccessFlags AccessFlags::F_OK_ = AccessFlags(F_OK);
const AccessFlags AccessFlags::X_OK_ = AccessFlags(X_OK);
const AccessFlags AccessFlags::W_OK_ = AccessFlags(W_OK);
const AccessFlags AccessFlags::R_OK_ = AccessFlags(R_OK);

// fuser: InitFlags
const InitFlags InitFlags::FUSE_ASYNC_READ_ = InitFlags(1u << 0);
const InitFlags InitFlags::FUSE_POSIX_LOCKS_ = InitFlags(1u << 1);
const InitFlags InitFlags::FUSE_FILE_OPS_ = InitFlags(1u << 2);
const InitFlags InitFlags::FUSE_ATOMIC_O_TRUNC_ = InitFlags(1u << 3);
const InitFlags InitFlags::FUSE_EXPORT_SUPPORT_ = InitFlags(1u << 4);
const InitFlags InitFlags::FUSE_BIG_WRITES_ = InitFlags(1u << 5);
const InitFlags InitFlags::FUSE_DONT_MASK_ = InitFlags(1u << 6);
const InitFlags InitFlags::FUSE_SPLICE_WRITE_ = InitFlags(1u << 7);
const InitFlags InitFlags::FUSE_SPLICE_MOVE_ = InitFlags(1u << 8);
const InitFlags InitFlags::FUSE_SPLICE_READ_ = InitFlags(1u << 9);
const InitFlags InitFlags::FUSE_FLOCK_LOCKS_ = InitFlags(1u << 10);
const InitFlags InitFlags::FUSE_HAS_IOCTL_DIR_ = InitFlags(1u << 11);
const InitFlags InitFlags::FUSE_AUTO_INVAL_DATA_ = InitFlags(1u << 12);
const InitFlags InitFlags::FUSE_DO_READDIRPLUS_ = InitFlags(1u << 13);
const InitFlags InitFlags::FUSE_READDIRPLUS_AUTO_ = InitFlags(1u << 14);
const InitFlags InitFlags::FUSE_ASYNC_DIO_ = InitFlags(1u << 15);
const InitFlags InitFlags::FUSE_WRITEBACK_CACHE_ = InitFlags(1u << 16);
const InitFlags InitFlags::FUSE_NO_OPEN_SUPPORT_ = InitFlags(1u << 17);
const InitFlags InitFlags::FUSE_PARALLEL_DIROPS_ = InitFlags(1u << 18);
const InitFlags InitFlags::FUSE_HANDLE_KILLPRIV_ = InitFlags(1u << 19);
const InitFlags InitFlags::FUSE_POSIX_ACL_ = InitFlags(1u << 20);
const InitFlags InitFlags::FUSE_ABORT_ERROR_ = InitFlags(1u << 21);
const InitFlags InitFlags::FUSE_MAX_PAGES_ = InitFlags(1u << 22);
const InitFlags InitFlags::FUSE_CACHE_SYMLINKS_ = InitFlags(1u << 23);
const InitFlags InitFlags::FUSE_NO_OPENDIR_SUPPORT_ = InitFlags(1u << 24);
const InitFlags InitFlags::FUSE_EXPLICIT_INVAL_DATA_ = InitFlags(1u << 25);
const InitFlags InitFlags::FUSE_MAP_ALIGNMENT_ = InitFlags(1u << 26);
const InitFlags InitFlags::FUSE_SUBMOUNTS_ = InitFlags(1u << 27);
const InitFlags InitFlags::FUSE_HANDLE_KILLPRIV_V2_ = InitFlags(1u << 28);
const InitFlags InitFlags::FUSE_SETXATTR_EXT_ = InitFlags(1u << 29);
const InitFlags InitFlags::FUSE_INIT_EXT_ = InitFlags(1u << 30);
const InitFlags InitFlags::FUSE_INIT_RESERVED_ = InitFlags(1u << 31);
const InitFlags InitFlags::FUSE_SECURITY_CTX_ = InitFlags(uint64_t{1} << 32);
const InitFlags InitFlags::FUSE_HAS_INODE_DAX_ = InitFlags(uint64_t{1} << 33);
const InitFlags InitFlags::FUSE_CREATE_SUPP_GROUP_ = InitFlags(uint64_t{1} << 34);
const InitFlags InitFlags::FUSE_HAS_EXPIRE_ONLY_ = InitFlags(uint64_t{1} << 35);
const InitFlags InitFlags::FUSE_DIRECT_IO_ALLOW_MMAP_ = InitFlags(uint64_t{1} << 36);
const InitFlags InitFlags::FUSE_PASSTHROUGH_ = InitFlags(uint64_t{1} << 37);
const InitFlags InitFlags::FUSE_NO_EXPORT_SUPPORT_ = InitFlags(uint64_t{1} << 38);
const InitFlags InitFlags::FUSE_HAS_RESEND_ = InitFlags(uint64_t{1} << 39);
const InitFlags InitFlags::FUSE_ALLOW_IDMAP_ = InitFlags(uint64_t{1} << 40);
const InitFlags InitFlags::FUSE_OVER_IO_URING_ = InitFlags(uint64_t{1} << 41);
const InitFlags InitFlags::FUSE_REQUEST_TIMEOUT_ = InitFlags(uint64_t{1} << 42);

// fuser: FsyncFlags
const FsyncFlags FsyncFlags::FUSE_FSYNC_FDATASYNC_ = FsyncFlags(1 << 0);

// fuser: GetattrFlags
const GetattrFlags GetattrFlags::FUSE_GETATTR_FH_ = GetattrFlags(1 << 0);

// fuser: PollFlags
const PollFlags PollFlags::FUSE_POLL_SCHEDULE_NOTIFY_ = PollFlags(1 << 0);

// fuser: ReadFlags
const ReadFlags ReadFlags::FUSE_READ_LOCKOWNER_ = ReadFlags(1 << 1);

// fuser: ReleaseFlags
const ReleaseFlags ReleaseFlags::FUSE_RELEASE_FLUSH_ = ReleaseFlags(1 << 0);
const ReleaseFlags ReleaseFlags::FUSE_RELEASE_FLOCK_UNLOCK_ = ReleaseFlags(1 << 1);

// fuser: FattrFlags
const FattrFlags FattrFlags::FATTR_MODE = FattrFlags(1 << 0);
const FattrFlags FattrFlags::FATTR_UID = FattrFlags(1 << 1);
const FattrFlags FattrFlags::FATTR_GID = FattrFlags(1 << 2);
const FattrFlags FattrFlags::FATTR_SIZE = FattrFlags(1 << 3);
const FattrFlags FattrFlags::FATTR_ATIME = FattrFlags(1 << 4);
const FattrFlags FattrFlags::FATTR_MTIME = FattrFlags(1 << 5);
const FattrFlags FattrFlags::FATTR_FH = FattrFlags(1 << 6);
const FattrFlags FattrFlags::FATTR_ATIME_NOW = FattrFlags(1 << 7);
const FattrFlags FattrFlags::FATTR_MTIME_NOW = FattrFlags(1 << 8);
const FattrFlags FattrFlags::FATTR_LOCKOWNER = FattrFlags(1 << 9);
const FattrFlags FattrFlags::FATTR_CTIME = FattrFlags(1 << 10);

// fuser: CuseInitFlags
const CuseInitFlags CuseInitFlags::CUSE_UNRESTRICTED_IOCTL = CuseInitFlags(1 << 0);

// fuser: PollEvents (libc::POLL*). The values are the Linux poll(2) event bits
// (uapi asm-generic/poll.h, identical on every Linux architecture). They are written out because
// <poll.h> defines POLLIN, POLLRDNORM, ... as macros, which would rename the class members
// themselves; ll/poll_events.cpp checks the numbers against <poll.h> once.
const PollEvents PollEvents::POLLIN = PollEvents(0x001);
const PollEvents PollEvents::POLLPRI = PollEvents(0x002);
const PollEvents PollEvents::POLLOUT = PollEvents(0x004);
const PollEvents PollEvents::POLLERR = PollEvents(0x008);
const PollEvents PollEvents::POLLHUP = PollEvents(0x010);
const PollEvents PollEvents::POLLNVAL = PollEvents(0x020);
const PollEvents PollEvents::POLLRDNORM = PollEvents(0x040);
const PollEvents PollEvents::POLLRDBAND = PollEvents(0x080);
const PollEvents PollEvents::POLLWRNORM = PollEvents(0x100);
const PollEvents PollEvents::POLLWRBAND = PollEvents(0x200);

} // namespace ovl::fuse::ll
