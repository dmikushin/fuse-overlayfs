// SPDX-License-Identifier: GPL-2.0-or-later
//
// safe_openat: openat2 with RESOLVE_IN_ROOT to prevent path traversal.
// SafeFd: newtype that can only be constructed through safe_openat.

#pragma once

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// FsError lives in src/error.hpp (owner: leaf).
#include "error.hpp"
// UniqueFd lives in src/sys/mod.hpp (same owner).
#include "sys/mod.hpp"

namespace ovl::sys {

// C++: const RESOLVE_IN_ROOT / SYS_OPENAT2 / VALID_OPEN_FLAGS are internal
// details of the openat2.cpp translation unit and are not declared here.

/// A file descriptor that was opened through safe_openat (openat2 with RESOLVE_IN_ROOT).
/// Cannot be constructed from a raw fd, only via `safe_openat()`.
class SafeFd {
public:
    // C++: no default constructor: a SafeFd only ever holds a descriptor the kernel
    // returned to safe_openat(). "Maybe none" is std::optional<SafeFd>, which holds no
    // object at all, as Rust's Option<SafeFd> holds no SafeFd. Only safe_openat()
    // constructs a SafeFd.
    friend std::expected<SafeFd, FsError> safe_openat(int dirfd, std::string_view pathname,
                                                      int flags, mode_t mode);

    int as_raw_fd() const noexcept { return fd_.as_raw_fd(); }

    UniqueFd into_owned() { return std::move(fd_); }

    // C++: BorrowedFd -> int, same as UniqueFd.
    operator int() const noexcept { return fd_.as_raw_fd(); }

    // C++: `Option<SafeFd>::as_ref()` -> pointer to the SafeFd.
    SafeFd *get() noexcept { return this; }
    const SafeFd *get() const noexcept { return this; }

private:
    explicit SafeFd(UniqueFd fd) noexcept : fd_(std::move(fd)) {}

    UniqueFd fd_;
};

/// Open a file relative to dirfd, using openat2 with RESOLVE_IN_ROOT to prevent
/// path traversal attacks. Returns an error if openat2 is not supported.
std::expected<SafeFd, FsError> safe_openat(int dirfd, std::string_view pathname, int flags,
                                           mode_t mode);

/// Open a trusted path (not user-controlled). Used only for:
/// - Mount-time layer directory opens
/// - Workdir initialization
/// - /proc reads
/// - Plugin directory scanning
std::expected<UniqueFd, FsError> open_trusted(std::string_view path, int flags, mode_t mode);

/// Open the parent directory of a multi-component path safely (via safe_openat),
/// returning (parent_fd, basename). For single-component paths, returns None
/// (meaning the dirfd itself is the parent).
///
/// This is used to convert unsafe multi-component operations like
/// `mknodat(root_fd, "a/b/c", ...)` into safe sequences:
/// `open_parent_safe(root_fd, "a/b/c")` → `(fd_for_a/b, "c")`
/// then `mknodat(fd_for_a/b, "c", ...)`.
///
/// C++: the returned basename is a view into `path`, exactly as in Rust.
std::pair<std::optional<SafeFd>, std::string_view> open_parent_safe(int dirfd,
                                                                    std::string_view path);

/// Like `open_parent_safe` but also converts the basename to CString.
///
/// C++: Rust returns `CString`; here the C string is the basename itself
/// (std::string) and `dirfd_raw` is the parent fd (or `dirfd`).
std::expected<std::tuple<std::optional<SafeFd>, int, std::string>, FsError>
open_parent_safe_cstr(int dirfd, std::string_view path);

/// Build a `/proc/self/fd/<fd>/<basename>` path as raw bytes.
std::string proc_fd_path(int fd, std::string_view basename);

/// Check if a file exists at the given path relative to dirfd.
bool file_exists_at(int dirfd, std::string_view pathname);

} // namespace ovl::sys
