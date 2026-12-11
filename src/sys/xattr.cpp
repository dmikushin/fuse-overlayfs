// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for xattr syscalls over libc.
//
// SAFETY (applies to all functions): Each wraps a single libc xattr FFI call.
// String arguments are converted to CString (null-terminated). Buffers are
// Rust-managed slices. Return values are checked for errors.

#include "sys/xattr.hpp"

#include <sys/xattr.h>

#include <string>

#include "error.hpp"

namespace ovl::sys {

std::expected<size_t, FsError> fgetxattr(int fd, std::string_view name, uint8_t *buf, size_t len) {
    auto c_name = cstr(name);
    if (!c_name) {
        return std::unexpected(c_name.error());
    }
    ssize_t ret = ::fgetxattr(fd, c_name->c_str(), buf, len);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

std::expected<size_t, FsError> lgetxattr(std::string_view path, std::string_view name, uint8_t *buf,
                                         size_t len) {
    auto c_path = cstr_bytes(path);
    if (!c_path) {
        return std::unexpected(c_path.error());
    }
    auto c_name = cstr(name);
    if (!c_name) {
        return std::unexpected(c_name.error());
    }
    ssize_t ret = ::lgetxattr(c_path->c_str(), c_name->c_str(), buf, len);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

std::expected<void, FsError> fsetxattr(int fd, std::string_view name, const uint8_t *value,
                                       size_t len, int flags) {
    auto c_name = cstr(name);
    if (!c_name) {
        return std::unexpected(c_name.error());
    }
    int ret = ::fsetxattr(fd, c_name->c_str(), value, len, flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

std::expected<void, FsError> lsetxattr(std::string_view path, std::string_view name,
                                       const uint8_t *value, size_t len, int flags) {
    auto c_path = cstr_bytes(path);
    if (!c_path) {
        return std::unexpected(c_path.error());
    }
    auto c_name = cstr(name);
    if (!c_name) {
        return std::unexpected(c_name.error());
    }
    int ret = ::lsetxattr(c_path->c_str(), c_name->c_str(), value, len, flags);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

std::expected<size_t, FsError> llistxattr(std::string_view path, uint8_t *buf, size_t len) {
    auto c_path = cstr_bytes(path);
    if (!c_path) {
        return std::unexpected(c_path.error());
    }
    ssize_t ret = ::llistxattr(c_path->c_str(), reinterpret_cast<char *>(buf), len);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

std::expected<size_t, FsError> flistxattr(int fd, uint8_t *buf, size_t len) {
    ssize_t ret = ::flistxattr(fd, reinterpret_cast<char *>(buf), len);
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return static_cast<size_t>(ret);
}

std::expected<void, FsError> lremovexattr(std::string_view path, std::string_view name) {
    auto c_path = cstr_bytes(path);
    if (!c_path) {
        return std::unexpected(c_path.error());
    }
    auto c_name = cstr(name);
    if (!c_name) {
        return std::unexpected(c_name.error());
    }
    int ret = ::lremovexattr(c_path->c_str(), c_name->c_str());
    if (ret < 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

} // namespace ovl::sys
