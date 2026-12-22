// SPDX-License-Identifier: GPL-2.0-or-later

#include "sys/unix_socket.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>

namespace ovl::sys {

namespace {

std::expected<struct sockaddr_un, FsError> address(std::string_view path) {
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        return std::unexpected(FsError{ENAMETOOLONG});
    }
    std::memcpy(addr.sun_path, path.data(), path.size());
    return addr;
}

} // namespace

std::expected<UniqueFd, FsError> unix_connect(std::string_view path) {
    const auto addr = address(path);
    if (!addr) {
        return std::unexpected(addr.error());
    }
    UniqueFd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!fd.is_valid() ||
        ::connect(fd.as_raw_fd(), reinterpret_cast<const sockaddr *>(&*addr), sizeof(*addr)) != 0) {
        return std::unexpected(FsError::last());
    }
    return fd;
}

std::expected<UniqueFd, FsError> unix_listen(std::string_view path) {
    const auto addr = address(path);
    if (!addr) {
        return std::unexpected(addr.error());
    }
    struct ::stat st{};
    if (::lstat(addr->sun_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            return std::unexpected(FsError{EEXIST});
        }
        const auto peer = unix_connect(path);
        if (peer || peer.error().err != ECONNREFUSED) {
            return std::unexpected(FsError{EADDRINUSE});
        }
        if (::unlink(addr->sun_path) != 0) {
            return std::unexpected(FsError::last());
        }
    }
    UniqueFd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    // bind(2) gives the node the mode of the unbound socket less the umask, so
    // it is never wider than 0600; the chmod undoes the umask. Nobody can
    // connect before listen(2).
    if (!fd.is_valid() || ::fchmod(fd.as_raw_fd(), 0600) != 0 ||
        ::bind(fd.as_raw_fd(), reinterpret_cast<const sockaddr *>(&*addr), sizeof(*addr)) != 0 ||
        ::chmod(addr->sun_path, 0600) != 0 || ::listen(fd.as_raw_fd(), 8) != 0) {
        return std::unexpected(FsError::last());
    }
    return fd;
}

std::expected<UniqueFd, FsError> unix_accept(int listener, int timeout_secs) {
    UniqueFd fd(::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC));
    struct timeval tv{};
    tv.tv_sec = timeout_secs;
    if (!fd.is_valid() ||
        ::setsockopt(fd.as_raw_fd(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        return std::unexpected(FsError::last());
    }
    return fd;
}

std::expected<void, FsError> shutdown_write(int fd) {
    if (::shutdown(fd, SHUT_WR) != 0) {
        return std::unexpected(FsError::last());
    }
    return {};
}

} // namespace ovl::sys
