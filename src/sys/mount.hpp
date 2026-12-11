// SPDX-License-Identifier: GPL-2.0-or-later
//
// Raw syscalls of the FUSE mount layer (fuser mnt/fuse_pure.rs, mnt/mod.rs).
//
// C++: libc is called only from src/sys/ (AGENTS.md). fuser reaches these
// through nix and std: nix::mount::mount/umount/umount2, UnixStream::pair,
// recvmsg with SCM_RIGHTS, fcntl, poll, getuid/getgid, and std::process::Command
// for the fusermount3 helper. PLAN2 gives the mnt owner this file for them; the
// same code also uses sys::realpath and sys::fstatat (sys/fs.hpp) and
// sys::io::read (sys/io.hpp), which already exist.

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sys/mod.hpp"

namespace ovl::sys {

// ---------------------------------------------------------------------------
// The mount table
// ---------------------------------------------------------------------------

// nix::mount::mount, Linux: mount(source, target, fstype, flags, data).
// `flags` are the MS_* bits of <sys/mount.h>. The error is the errno.
std::expected<void, int> mount(std::string_view source, std::string_view target,
                               std::string_view fstype, unsigned long flags, std::string_view data);

// nix::mount::umount, Linux: umount(2) on the path.
std::expected<void, int> umount(std::string_view target);

// nix::mount::umount2 with MNT_DETACH / MNT_FORCE (<sys/mount.h>).
std::expected<void, int> umount2(std::string_view target, int flags);

// The text nix's `Errno` Display prints, "<VARIANT>: <desc>". fuser's mount(2)
// failure message is built from a nix::errno::Errno (fuse_pure.rs 489-494),
// not from an io::Error, so that one site needs this spelling, while every
// other error of this layer is an io::Error and uses ovl::io_error_display
// ("<strerror> (os error N)").
std::string nix_errno_display(int errno_value);

// ---------------------------------------------------------------------------
// The socketpair fusermount3 hands the /dev/fuse descriptor over on
// ---------------------------------------------------------------------------

// UnixStream::pair(): AF_UNIX, SOCK_STREAM, both ends close-on-exec (std sets
// SOCK_CLOEXEC; fuser clears it again in the child before exec).
struct SocketPair {
    // Handed to fusermount3 as _FUSE_COMMFD.
    UniqueFd child;
    // The parent receives the /dev/fuse descriptor on this one.
    UniqueFd receive;
};
std::expected<SocketPair, int> unix_stream_pair();

// One control message of a received datagram. The descriptors of an
// SCM_RIGHTS message come back as raw fds the CALLER owns and must close
// (Rust: ControlMessageOwned::ScmRights(Vec<RawFd>), owned by the Vec).
struct ControlMessage {
    int level = 0;
    int type = 0;
    std::vector<int> fds;
};

struct ReceivedMessage {
    // recvmsg's return value; 0 means the peer closed the socket.
    size_t bytes = 0;
    std::vector<ControlMessage> cmsgs;
};

// recvmsg(2) of a one-byte message with a control buffer sized for ONE
// descriptor -- exactly what fuser's receive_fusermount_message sets up
// (nix::cmsg_space!(RawFd)). EINTR is reported to the caller, which retries
// as the Rust loop does.
std::expected<ReceivedMessage, int> recvmsg_one_fd(int fd);

// ---------------------------------------------------------------------------
// fcntl on the descriptors the helper inherits
// ---------------------------------------------------------------------------

// fcntl(fd, cmd) where the command returns flags (F_GETFD, F_GETFL).
std::expected<int, int> fcntl_get(int fd, int cmd);

// fcntl(fd, cmd, arg) where the command sets flags (F_SETFD, F_SETFL).
std::expected<void, int> fcntl_set(int fd, int cmd, long arg);

// ---------------------------------------------------------------------------
// poll
// ---------------------------------------------------------------------------

struct PollResult {
    // poll's return: 0 on timeout, 1 when the single descriptor has events.
    int ready = 0;
    // The descriptor's revents.
    short revents = 0;
};

// poll(2) on one descriptor with a zero timeout (fuser is_mounted).
std::expected<PollResult, int> poll_zero(int fd, short events);

// std's read2, the reader behind Command::wait_with_output: both descriptors
// are read to EOF, multiplexed over poll(2) so that a helper filling one pipe
// while the other is drained cannot deadlock. The two strings are the bytes
// read from `first` and `second`.
std::expected<std::pair<std::string, std::string>, int> read_both_to_end(int first, int second);

// ---------------------------------------------------------------------------
// ids
// ---------------------------------------------------------------------------

// nix::unistd::getuid / getgid: the REAL uid/gid, as mount's user_id= and
// group_id= take them.
uint32_t getuid();
uint32_t getgid();

// ---------------------------------------------------------------------------
// The mount helper binary
// ---------------------------------------------------------------------------

// A helper spawned with stdout and stderr captured on pipes. Its stdin is
// /dev/null or the inherited one, per the call (see spawn_mount_helper).
struct MountHelper {
    int pid = -1;
    UniqueFd stdout_read;
    UniqueFd stderr_read;
};

// Command::new(program).args(args).env(env_add).stdout(piped).stderr(piped)
// [.stdin(null)].spawn(), the way fuser runs fusermount3:
// - null_stdin true is Command::output()'s stdin (detect_fusermount_bin,
//   fuse_unmount_pure); false is spawn()'s inherited stdin (the mount call).
// - keep_open_fd is a descriptor whose FD_CLOEXEC this call clears IN THE
//   CHILD before exec -- fuser's clear_cloexec_in_pre_exec for the
//   _FUSE_COMMFD socket; pass -1 for none. Clearing it in the child and never
//   in the parent is what keeps the handshake race-free with other threads.
// A failed fork, pipe or exec is the errno Command::spawn would return; the
// child never outlives a failed exec (it reports the errno over a
// close-on-exec pipe and exits, as sys::spawn_piped does).
std::expected<MountHelper, int>
spawn_mount_helper(std::string_view program, const std::vector<std::string> &args,
                   const std::vector<std::pair<std::string, std::string>> &env_add, bool null_stdin,
                   int keep_open_fd = -1);

} // namespace ovl::sys
