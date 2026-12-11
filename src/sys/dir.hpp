// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe directory iteration wrapper around libc DIR*.
// Encapsulates all unsafe DIR* operations.

#pragma once

#include <cstdint>
#include <dirent.h>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "error.hpp"
#include "sys/mod.hpp"

namespace ovl::sys {

/// A directory entry returned by DirStream.
struct RawDirEntry {
    std::string name;
    uint64_t ino;
    uint8_t dtype;
};

/// Safe wrapper around a libc DIR* for directory iteration.
///
/// # Safety invariant
/// DIR* is not thread-safe, but this type is used exclusively within
/// the OverlayFs big-lock mutex, so only one thread accesses it at a time.
///
/// C++: the Rust type is Send but not Sync (exclusive access enforced by
/// `&mut self`); the C++ type is move-only, which gives the same guarantee.
class DirStream {
public:
    /// Open a directory from an OwnedFd using fdopendir.
    /// Takes ownership of the fd (fdopendir takes ownership of the fd).
    static std::expected<DirStream, FsError> from_fd(UniqueFd fd);

    /// Open a directory from a raw fd. The raw fd is duplicated first
    /// so we don't take ownership of the caller's fd.
    static std::expected<DirStream, FsError> from_raw_fd(int fd);

    /// Read the next directory entry. Returns None at end of directory.
    std::optional<RawDirEntry> next_entry();

    DirStream(DirStream &&other) noexcept;
    DirStream &operator=(DirStream &&other) noexcept;
    DirStream(const DirStream &) = delete;
    DirStream &operator=(const DirStream &) = delete;
    ~DirStream();

private:
    explicit DirStream(DIR *dir) noexcept;

    DIR *dir_;
};

/// C++: not in sys/dir.rs -- the whole contents of a directory as
/// (name, d_type) pairs, the shape Rust code got from
/// `std::fs::read_dir(path).collect()` plus `entry.file_type()`. DIR* may only
/// be touched in this module, so collection happens here. A d_type of
/// DT_UNKNOWN is passed through unchanged: resolving it needs an lstat, which
/// is the caller's decision.
std::expected<std::vector<std::pair<std::string, uint8_t>>, FsError>
read_dir_names(std::string_view path);

} // namespace ovl::sys
