// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of src/error.rs.

#include "error.hpp"

#include <cerrno>
#include <cstring>

#include "util.hpp"

namespace ovl {

FsError FsError::last() {
    // Rust: `io::Error::last_os_error().raw_os_error().unwrap_or(EIO)`.  The
    // unwrap_or never fires: `from_raw_os_error` always carries the code, even
    // when it is 0, so the observed errno is reported as is.
    return FsError{errno};
}

std::string FsError::to_string() const {
    // Rust: `impl fmt::Display for FsError` writes
    // `io::Error::from_raw_os_error(self.0)`, i.e. "<strerror> (os error N)".
    return io_error_display(err);
}

std::string FsError::debug_string() const {
    // Rust: `{:?}` of the derived Debug impl of `struct FsError(c_int)`.
    return "FsError(" + std::to_string(err) + ")";
}

FsResult<std::string> cstr(std::string_view s) {
    // Rust: `CString::new(s).map_err(|_| FsError(EINVAL))`.
    if (s.find('\0') != std::string_view::npos) {
        return std::unexpected(FsError{EINVAL});
    }
    return std::string(s);
}

FsResult<std::string> cstr_bytes(std::string_view s) { return cstr(s); }

} // namespace ovl
