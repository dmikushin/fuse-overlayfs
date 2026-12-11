// SPDX-License-Identifier: GPL-2.0-or-later
//
// sys:: module root. This is the only place in the code base where libc and
// raw syscalls are called (the C++ counterpart of the Rust `unsafe` boundary).

#pragma once

#include <unistd.h>

#include <string>
#include <utility>

namespace ovl::sys {

// C++: replaces the Rust `mod dir; mod fs; ...` declarations in sys/mod.rs.
// Absent modules are owned by other agents and are declared in their own headers.

// Owning file descriptor. Replaces Rust `OwnedFd`: move-only, closes on
// destruction, and empty (raw() < 0) after a move or default construction.
class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd();

    UniqueFd(const UniqueFd &) = delete;
    UniqueFd &operator=(const UniqueFd &) = delete;

    UniqueFd(UniqueFd &&other) noexcept : fd_(other.release()) {}
    UniqueFd &operator=(UniqueFd &&other) noexcept;

    // AsRawFd: the fd is still owned by this object.
    int as_raw_fd() const noexcept { return fd_; }

    // The fd is NOT closed; the caller takes ownership.
    int into_raw() noexcept { return release(); }

    // BorrowedFd -> int: implicit conversion for call sites that pass a
    // descriptor to a wrapper taking `int`.
    operator int() const noexcept { return fd_; }

    bool is_valid() const noexcept { return fd_ >= 0; }
    explicit operator bool() const noexcept { return fd_ >= 0; }

    // Reset to a new fd, closing the old one.
    UniqueFd &reset(int fd = -1) noexcept;

private:
    int release() noexcept {
        int fd = fd_;
        fd_ = -1;
        return fd;
    }

    int fd_ = -1;
};

} // namespace ovl::sys
