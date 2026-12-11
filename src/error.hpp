// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of src/error.rs.

#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <expected>
#include <format>
#include <string>
#include <string_view>

namespace ovl {

/// Filesystem error wrapping an errno value.
/// Rust: `pub struct FsError(pub libc::c_int)`; the errno is read as `e.err`
/// here (`e.0` in Rust).
struct FsError {
    int err;

    /// Rust: `FsError::last()` -- the current errno.  error.rs writes
    /// `unwrap_or(EIO)`, but that never fires: `io::Error::last_os_error()`
    /// always carries a code, even 0 (measured on rustc 1.100.1).
    static FsError last();

    /// Rust: `FsError(e)` from an explicit errno value.
    static constexpr FsError from_errno(int e) { return FsError{e}; }

    /// Rust: `impl fmt::Display for FsError`, which prints
    /// `io::Error::from_raw_os_error(self.0)`: "<strerror text> (os error N)".
    std::string to_string() const;
};

constexpr bool operator==(const FsError &a, const FsError &b) { return a.err == b.err; }
constexpr bool operator!=(const FsError &a, const FsError &b) { return a.err != b.err; }

/// Rust: `pub type FsResult<T> = Result<T, FsError>`.
template <typename T>
using FsResult = std::expected<T, FsError>;

/// Rust: `pub fn cstr(s: &str) -> FsResult<CString>` -- EINVAL if `s` contains a
/// null byte.  A std::string is already NUL-terminated for the C wrappers in
/// src/sys/.
FsResult<std::string> cstr(std::string_view s);

/// Rust: `pub fn cstr_bytes(s: &[u8]) -> FsResult<CString>`.
FsResult<std::string> cstr_bytes(std::string_view s);

}  // namespace ovl

/// Rust `{}` on an FsError prints the Display text ("No such file or directory
/// (os error 2)"); Rust `{:?}` prints the derived Debug text ("FsError(2)").
template <>
struct std::formatter<ovl::FsError, char> {
    bool debug = false;

    constexpr auto parse(std::format_parse_context &ctx) {
        auto it = ctx.begin();
        if (it != ctx.end() && *it == '?') {
            debug = true;
            ++it;
        }
        if (it != ctx.end() && *it != '}') {
            throw std::format_error("invalid format specifier for FsError");
        }
        return it;
    }

    auto format(const ovl::FsError &e, std::format_context &ctx) const {
        if (debug) {
            return std::format_to(ctx.out(), "FsError({})", e.err);
        }
        const std::string text = e.to_string();
        return std::ranges::copy(text, ctx.out()).out;
    }
};
