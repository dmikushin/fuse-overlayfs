// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for name_to_handle_at / open_by_handle_at.
// Used for NFS file handle-based stable inode numbers (xino mode).

#include "sys/handle.hpp"

#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>

namespace ovl::sys {

namespace {

// C++: <fcntl.h> defines MAX_HANDLE_SZ as a macro (128), so the constant has its own name.
constexpr size_t RAW_HANDLE_SZ = 128;

} // namespace

/// Call name_to_handle_at to get a file handle for the given path.
std::expected<FileHandle, FsError> name_to_handle_at(int dirfd, std::string_view pathname,
                                                     int flags) {
    // C++: src/error's cstr_bytes(): a NUL byte is EINVAL, never a truncated path.
    std::string c_path(pathname);
    if (c_path.find('\0') != std::string::npos) {
        return std::unexpected(FsError(EINVAL));
    }

    // The kernel struct file_handle has a variable-length f_handle[] array.
    // We allocate enough space for the header + MAX_HANDLE_SZ bytes of handle data.
    struct RawFileHandle {
        uint32_t handle_bytes;
        int32_t handle_type;
        uint8_t f_handle[RAW_HANDLE_SZ];
    };

    RawFileHandle fh{
        (uint32_t)RAW_HANDLE_SZ,
        0,
        {},
    };
    int mount_id = 0;

    // Rust calls SYS_name_to_handle_at through libc::syscall (src/sys/handle.rs), and this does
    // the same: bionic has no name_to_handle_at() wrapper at all (NDK r28c has neither the
    // function nor struct file_handle; the kernel's argument is the raw struct built below),
    // while glibc's wrapper is that syscall with these arguments and the same errno.
    long ret = ::syscall(SYS_name_to_handle_at, dirfd, c_path.c_str(),
                         reinterpret_cast<struct file_handle *>(&fh), &mount_id, flags);

    if (ret < 0) {
        return std::unexpected(FsError::last());
    }

    size_t bytes = (size_t)fh.handle_bytes;
    return FileHandle{
        fh.handle_bytes,
        std::string(reinterpret_cast<const char *>(fh.f_handle), bytes),
    };
}

/// FNV-1a hash of a file handle, matching the C code's get_nfs_filehandle.
uint64_t fnv1a_hash(std::string_view data) {
    constexpr uint64_t FNV_OFFSET_BASIS = 0xcbf29ce484222325;
    constexpr uint64_t FNV_PRIME = 0x100000001b3;

    uint64_t hash = FNV_OFFSET_BASIS;
    for (unsigned char byte : data) {
        hash ^= (uint64_t)byte;
        hash *= FNV_PRIME;
    }
    return hash;
}

} // namespace ovl::sys
