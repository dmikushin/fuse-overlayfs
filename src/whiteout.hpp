// SPDX-License-Identifier: GPL-2.0-or-later
//
// Whiteout operations: create/delete whiteouts, opaque directory detection.
// Port of src/whiteout.rs.
//
// Whiteout styles:
// - Privileged: mknod char device (0,0) at the file's path
// - Unprivileged: create a .wh.<name> file
//
// Opaque directories: detected via xattrs (trusted.overlay.opaque,
// user.overlay.opaque, user.fuseoverlayfs.opaque) or the .wh..wh..opq sentinel.

#pragma once

#include <expected>
#include <optional>
#include <string_view>
#include <sys/types.h>

#include "datasource.hpp"
#include "error.hpp"

namespace ovl::whiteout {

/// Check if a directory is opaque (hides all entries from lower layers).
///
/// Returns: true = opaque, false = not opaque, Err = error
FsResult<bool> is_directory_opaque(const DataSource &ds, std::string_view path);

/// Set a directory as opaque via xattr. Also creates the .wh..wh..opq sentinel.
FsResult<void> set_fd_opaque(int fd);

/// Delete a whiteout for the given name. Checks both mknod-style and .wh.-style.
///
/// When `dirfd` is set, it should be a safely-opened parent directory fd.
/// When empty, opens `parent_path` safely relative to `upper_fd`.
FsResult<void> delete_whiteout(int upper_fd, std::optional<int> dirfd, std::string_view parent_path,
                               std::string_view name);

/// Create a whiteout for `name` under the directory at `parent_path`.
///
/// When can_mknod is true, creates a char device (0,0) at the original name
/// (kernel overlayfs format). Falls back to creating a regular `.wh.<name>` file.
FsResult<void> create_whiteout(int dirfd, std::string_view parent_path, std::string_view name,
                               bool can_mknod);

}  // namespace ovl::whiteout
