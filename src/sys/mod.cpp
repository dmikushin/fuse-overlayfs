// SPDX-License-Identifier: GPL-2.0-or-later
//
// sys:: module root: UniqueFd (the C++ OwnedFd).

#include "sys/mod.hpp"

#include <unistd.h>

namespace ovl::sys {

UniqueFd::~UniqueFd() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

UniqueFd &UniqueFd::operator=(UniqueFd &&other) noexcept {
    if (this != &other) {
        reset(other.release());
    }
    return *this;
}

UniqueFd &UniqueFd::reset(int fd) noexcept {
    // Take the new descriptor before closing the old one, so that resetting a
    // UniqueFd to its own descriptor never closes it.
    int old = fd_;
    fd_ = fd;
    if (old >= 0 && old != fd) {
        ::close(old);
    }
    return *this;
}

} // namespace ovl::sys
