// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrapper for the statx syscall.

#include "sys/statx.hpp"

#include <sys/sysmacros.h>

#include "sys/fs.hpp"

namespace ovl::sys {

/// Convert a statx result to a traditional stat struct.
struct ::stat statx_to_stat(const struct statx &stx) {
    struct ::stat st{};
    st.st_dev = makedev(stx.stx_dev_major, stx.stx_dev_minor);
    st.st_ino = stx.stx_ino;
    st.st_mode = stx.stx_mode;
    st.st_nlink = stx.stx_nlink;
    st.st_uid = stx.stx_uid;
    st.st_gid = stx.stx_gid;
    st.st_rdev = makedev(stx.stx_rdev_major, stx.stx_rdev_minor);
    st.st_size = stx.stx_size;
    st.st_blksize = stx.stx_blksize;
    st.st_blocks = stx.stx_blocks;
    st.st_atim.tv_sec = stx.stx_atime.tv_sec;
    st.st_atim.tv_nsec = stx.stx_atime.tv_nsec;
    st.st_mtim.tv_sec = stx.stx_mtime.tv_sec;
    st.st_mtim.tv_nsec = stx.stx_mtime.tv_nsec;
    st.st_ctim.tv_sec = stx.stx_ctime.tv_sec;
    st.st_ctim.tv_nsec = stx.stx_ctime.tv_nsec;
    return st;
}

} // namespace ovl::sys
