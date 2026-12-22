// SPDX-License-Identifier: GPL-2.0-or-later
//
// copy_tree: an exact copy of an upper directory, used in both directions by
// snapshots (snapshot.hpp).
//
// Everything the overlay's representation consists of is copied as it is
// stored: whiteouts (character devices 0/0 and .wh.* files), opaque markers and
// every other xattr (the overlay's own included), hard links, holes, FIFOs,
// socket nodes, owners, modes, times. The copy either has all of it or
// copy_tree fails and names the entry; nothing is skipped.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <vector>

namespace ovl {

struct TreeCopyReport {
    /// Names created below the root of the copy.
    uint64_t entries = 0;
    /// Regular-file bytes written, and bytes shared by FICLONE instead.
    uint64_t copied_bytes = 0;
    uint64_t reflinked_bytes = 0;
    /// Paths of the sockets. The node is copied, so it still hides a lower
    /// entry of that name, but no process listens on the copy: connect(2) on
    /// it answers ECONNREFUSED until its server binds again.
    std::vector<std::string> sockets;
};

struct TreeCopyError {
    int err;
    /// The failed step and the entry's path relative to the root.
    std::string what;
};

/// Copy the content and the metadata of the directory SRC_FD into the empty
/// directory DST_FD, with THREADS threads. The caller guarantees that nothing
/// changes SRC_FD meanwhile; a file found shorter than its size is an error.
///
/// An entry of SRC_FD whose owner took his own read permission away (chmod 0)
/// gets it back for the duration of the copy when this process is that owner
/// and not root; its mode is restored before copy_tree returns. A process
/// killed in between leaves the added owner bits (u+r, u+rx on a directory).
std::expected<TreeCopyReport, TreeCopyError> copy_tree(int src_fd, int dst_fd, unsigned threads);

/// Remove the copy at PATH, finished or not: like remove_dir_all, but the
/// directories in it may already have modes that forbid their owner to remove
/// an entry. The error is an errno; ENOENT when there is no PATH.
std::expected<void, int> remove_tree(const std::string &path);

} // namespace ovl
