// SPDX-License-Identifier: GPL-2.0-or-later
//
// Snapshots of the upper layer: `-o control=SOCKET` with
// `fuse-overlayfs --snapshot SOCKET DIR` takes one from a running mount,
// `-o restore=DIR` mounts one.
//
// A snapshot is a plain directory, the upper as it was at one instant between
// two operations of the mount. It exists under its name only when it is whole
// and on disk: it is copied to DIR.partial, synced and renamed.
//
// The protocol is one request per connection: the client writes
// "snapshot\0<absolute dir>", shuts its side down, and reads one JSON line.
// {"ok": true, "entries": N, "copied_bytes": N, "reflinked_bytes": N,
//  "paused_us": N, "total_us": N, "mapped_flushed": bool,
//  "sockets": ["path", ...]}
// or {"ok": false, "errno": N, "error": "text"}. Bytes of a path that are not
// UTF-8 are written \udcXX, as Python's surrogateescape reads them.

#pragma once

#include <expected>
#include <memory>
#include <string>
#include <string_view>

#include "fuse/barrier.hpp"
#include "overlay.hpp"
#include "sys/mod.hpp"

namespace ovl::snapshot {

/// What the control thread needs of the mount.
struct Server {
    sys::UniqueFd listener;
    /// The upper layer's root.
    sys::UniqueFd upper;
    std::string mountpoint;
    /// Of the mount's session, which does not exist yet when open() is called.
    std::shared_ptr<fuse::RequestBarrier> barrier;

    /// Open the socket and the upper; the error is a message.
    static std::expected<Server, std::string>
    open(const std::string &socket, const std::string &upperdir, const std::string &mountpoint);
};

/// Serve requests about FS on a detached thread, for the life of the process,
/// which FS must share. Called after the daemonizing fork.
void start(Server server, OverlayFs &fs);

/// `--snapshot SOCKET DIR`: ask, print the answer; the exit status.
int client(std::string_view socket, const std::string &dir);

/// Fill the empty directory UPPERDIR from SNAPSHOT: copied beside it, synced
/// and renamed over it, so a crash leaves an empty upper, never half of one.
std::expected<void, std::string> restore(const std::string &snapshot, const std::string &upperdir);

} // namespace ovl::snapshot
