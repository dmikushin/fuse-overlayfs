// SPDX-License-Identifier: GPL-2.0-or-later
//
// DataSource trait: abstraction for accessing lower layer filesystems.
// Replaces the C data_source vtable.

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>

#include "error.hpp"
#include "sys/fs.hpp"
#include "sys/openat2.hpp"

namespace ovl {

/// Xattr names for stat override detection.
// C++: `&'static str` -> std::string_view.
inline constexpr std::string_view XATTR_OVERRIDE_STAT = "user.fuseoverlayfs.override_stat";
inline constexpr std::string_view XATTR_PRIVILEGED_OVERRIDE_STAT =
    "security.fuseoverlayfs.override_stat";
inline constexpr std::string_view XATTR_OVERRIDE_CONTAINERS_STAT = "user.containers.override_stat";

/// Stat override mode, matching the C enum.
enum class StatOverrideMode { None, User, Privileged, Containers };

struct SourceDirEntry;

/// Iterator over directory entries.
class DirIterator {
public:
    // C++: `trait DirIterator: Send` -> abstract class; Send is a compile-time
    // property of the concrete iterator, not a declaration.
    virtual ~DirIterator() = default;

    /// Returns the next directory entry, or None when exhausted.
    virtual std::optional<SourceDirEntry> next_entry() = 0;
};

/// A single directory entry from readdir.
// C++: renamed from `DirEntry` because overlay.rs declares its own private
// `DirEntry` (overlay.cpp: name, ino, mode, attr, node_id) and both would land
// in namespace ovl.
struct SourceDirEntry {
    std::string name;
    uint64_t ino = 0;
    uint8_t dtype = 0;
};

/// Abstraction for accessing a filesystem layer.
/// All implementations must use safe_openat internally for file opens,
/// ensuring RESOLVE_IN_ROOT is applied.
class DataSource {
public:
    // C++: `trait DataSource: Send + Sync` -> abstract class with a virtual
    // destructor; the concrete type (DirectAccess) is used behind a
    // unique_ptr, so destruction goes through this class.
    virtual ~DataSource() = default;

    /// Initialize this data source for a specific layer.
    virtual std::expected<void, FsError> load_data_source(std::string_view path) = 0;

    /// Check if a file exists at the given path relative to the layer root.
    virtual std::expected<bool, FsError> file_exists(std::string_view path) const = 0;

    /// Stat a file relative to the layer root.
    virtual std::expected<sys::Stat, FsError> statat(std::string_view path, int flags,
                                                     unsigned mask) const = 0;

    /// Stat an open file descriptor.
    virtual std::expected<sys::Stat, FsError> fstat(int fd, std::string_view path,
                                                    unsigned mask) const = 0;

    /// Open a directory for iteration. Returns a boxed DirIterator.
    virtual std::expected<std::unique_ptr<DirIterator>, FsError>
    opendir(std::string_view path) const = 0;

    /// Open a file. Returns a SafeFd (enforces openat2/RESOLVE_IN_ROOT).
    virtual std::expected<sys::SafeFd, FsError> openat(std::string_view path, int flags,
                                                       mode_t mode) const = 0;

    /// List extended attributes.
    // C++: `buf: &mut [u8]` -> std::span<uint8_t> (writable byte buffer, the
    // same shape sys::xattr takes).
    virtual std::expected<size_t, FsError> listxattr(std::string_view path,
                                                     std::span<uint8_t> buf) const = 0;

    /// Get an extended attribute value.
    virtual std::expected<size_t, FsError> getxattr(std::string_view path, std::string_view name,
                                                    std::span<uint8_t> buf) const = 0;

    /// Read a symbolic link.
    virtual std::expected<std::string, FsError> readlinkat(std::string_view path) const = 0;

    /// Get an NFS file handle hash for stable inode numbers.
    /// Returns 0 if not supported.
    virtual uint64_t get_nfs_filehandle(std::string_view path) const = 0;

    /// Get the layer's root fd.
    virtual int root_fd() const = 0;

    /// Get the device ID of the layer's filesystem.
    virtual dev_t st_dev() const = 0;

    /// Get the stat override mode detected for this layer.
    virtual StatOverrideMode stat_override_mode() const = 0;

    /// Does this layer support NFS file handles?
    /// -1 = error, 0 = no, 1 = yes
    virtual int32_t nfs_filehandles() const = 0;
};

} // namespace ovl
