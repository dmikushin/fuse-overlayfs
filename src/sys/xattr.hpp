// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for xattr syscalls over libc.
//
// SAFETY (applies to all functions): Each wraps a single libc xattr FFI call.
// String arguments are converted to CString (null-terminated). Buffers are
// Rust-managed slices. Return values are checked for errors.

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "error.hpp"

namespace ovl::sys {

std::expected<size_t, FsError> fgetxattr(int fd, std::string_view name, uint8_t *buf, size_t len);
inline std::expected<size_t, FsError> fgetxattr(int fd, std::string_view name,
                                                std::span<uint8_t> buf) {
    return fgetxattr(fd, name, buf.data(), buf.size());
}

std::expected<size_t, FsError> lgetxattr(std::string_view path, std::string_view name, uint8_t *buf,
                                         size_t len);
inline std::expected<size_t, FsError> lgetxattr(std::string_view path, std::string_view name,
                                                std::span<uint8_t> buf) {
    return lgetxattr(path, name, buf.data(), buf.size());
}

std::expected<void, FsError> fsetxattr(int fd, std::string_view name, const uint8_t *value,
                                       size_t len, int flags);
inline std::expected<void, FsError> fsetxattr(int fd, std::string_view name,
                                              std::span<const uint8_t> value, int flags) {
    return fsetxattr(fd, name, value.data(), value.size(), flags);
}
inline std::expected<void, FsError> fsetxattr(int fd, std::string_view name, std::string_view value,
                                              int flags) {
    return fsetxattr(fd, name, reinterpret_cast<const uint8_t *>(value.data()), value.size(),
                     flags);
}

std::expected<void, FsError> lsetxattr(std::string_view path, std::string_view name,
                                       const uint8_t *value, size_t len, int flags);
inline std::expected<void, FsError> lsetxattr(std::string_view path, std::string_view name,
                                              std::span<const uint8_t> value, int flags) {
    return lsetxattr(path, name, value.data(), value.size(), flags);
}
inline std::expected<void, FsError> lsetxattr(std::string_view path, std::string_view name,
                                              std::string_view value, int flags) {
    return lsetxattr(path, name, reinterpret_cast<const uint8_t *>(value.data()), value.size(),
                     flags);
}

std::expected<size_t, FsError> llistxattr(std::string_view path, uint8_t *buf, size_t len);
inline std::expected<size_t, FsError> llistxattr(std::string_view path, std::span<uint8_t> buf) {
    return llistxattr(path, buf.data(), buf.size());
}

std::expected<size_t, FsError> flistxattr(int fd, uint8_t *buf, size_t len);
inline std::expected<size_t, FsError> flistxattr(int fd, std::span<uint8_t> buf) {
    return flistxattr(fd, buf.data(), buf.size());
}

std::expected<void, FsError> lremovexattr(std::string_view path, std::string_view name);

} // namespace ovl::sys
