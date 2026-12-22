// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unix stream sockets for the control channel (snapshot.hpp).

#pragma once

#include <expected>
#include <string_view>

#include "error.hpp"
#include "sys/mod.hpp"

namespace ovl::sys {

/// Listen on PATH, a socket of mode 0600. A socket left there by a process that
/// is gone (nobody accepts on it) is replaced; EADDRINUSE when somebody does,
/// EEXIST when PATH is something else, ENAMETOOLONG above 107 bytes.
std::expected<UniqueFd, FsError> unix_listen(std::string_view path);

/// The next connection on LISTENER. Its reads give up after TIMEOUT_SECS, so a
/// silent client cannot occupy the server.
std::expected<UniqueFd, FsError> unix_accept(int listener, int timeout_secs);

std::expected<UniqueFd, FsError> unix_connect(std::string_view path);

/// shutdown(SHUT_WR): the peer reads the end of the stream.
std::expected<void, FsError> shutdown_write(int fd);

} // namespace ovl::sys
