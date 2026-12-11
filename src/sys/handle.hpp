// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for name_to_handle_at / open_by_handle_at.
// Used for NFS file handle-based stable inode numbers (xino mode).

#pragma once

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

// FsError lives in src/error.hpp (owner: leaf).
#include "error.hpp"

namespace ovl::sys {

// C++: const MAX_HANDLE_SZ is an internal detail of handle.cpp.

/// Result of name_to_handle_at.
struct FileHandle {
    uint32_t handle_bytes = 0;
    std::string handle;

    // C++: Rust derives Clone; the struct is trivially copyable.
    FileHandle() = default;
    FileHandle(uint32_t bytes, std::string h) : handle_bytes(bytes), handle(std::move(h)) {}
};

/// Call name_to_handle_at to get a file handle for the given path.
std::expected<FileHandle, FsError> name_to_handle_at(int dirfd, std::string_view pathname,
                                                     int flags);

/// FNV-1a hash of a file handle, matching the C code's get_nfs_filehandle.
uint64_t fnv1a_hash(std::string_view data);

} // namespace ovl::sys
