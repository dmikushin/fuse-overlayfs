// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Rust standard library surface this port used outside src/sys: std::fs and
// the descriptor part of std::io.
//
// R1 (PLAN.md section 9): Rust code outside src/sys called std::fs / std::io
// directly. Those are not raw syscalls, so the Rust tree needed no wrapper,
// but in the C++ port every libc call belongs to src/sys. This module is that
// boundary: names are the Rust std::fs names, every fallible call returns
// std::expected<T, int> with a positive errno, and nothing throws.
//
// Two calls are deliberately NOT here, because they own libc state:
// - directory iteration: ovl::sys::read_dir_names / ovl::sys::DirStream in
//   sys/dir.hpp (DIR* lives in one place).
// - fsync of a path: ovl::sys::sync_dir in sys/io.hpp (fsync lives there).

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <vector>

#include "sys/mod.hpp"

namespace ovl::sys::stdfs {

// C++: glibc declares `int stat(const char*, struct stat*)` as well as the
// struct, so the type is always spelled `struct stat` here.
using Stat = struct ::stat;

// ---------------------------------------------------------------------------
// std::fs::symlink_metadata / std::fs::metadata
// ---------------------------------------------------------------------------

/// std::fs::symlink_metadata: lstat, the link itself is described, not its
/// target.
std::expected<Stat, int> symlink_metadata(std::string_view path);

/// std::fs::metadata: stat, follows symlinks.
std::expected<Stat, int> metadata(std::string_view path);

// ---------------------------------------------------------------------------
// std::fs::create_dir / create_dir_all / remove_dir / remove_dir_all
// ---------------------------------------------------------------------------

/// std::fs::create_dir: mkdir, mode 0o777 minus umask. Fails with EEXIST if the
/// path exists.
std::expected<void, int> create_dir(std::string_view path);

/// std::fs::create_dir_all: every missing component, and an already existing
/// directory at PATH is success rather than EEXIST.
std::expected<void, int> create_dir_all(std::string_view path);

/// std::fs::remove_dir: rmdir, the directory must be empty.
std::expected<void, int> remove_dir(std::string_view path);

/// std::fs::remove_dir_all: the whole tree.
///
/// Measured on rustc, because the arms are load-bearing for the trash eviction
/// call site: a missing path is Err(ENOENT), not Ok; a symlink (dangling or to a
/// directory) is Ok and only the link is removed; a regular file is Err(ENOTDIR)
/// and the file is left alone.
std::expected<void, int> remove_dir_all(std::string_view path);

// ---------------------------------------------------------------------------
// std::fs::remove_file / rename / hard_link / symlink / read_link
// ---------------------------------------------------------------------------

/// std::fs::remove_file: unlink, no EISDIR retry -- a directory stays EISDIR.
std::expected<void, int> remove_file(std::string_view path);

/// std::fs::rename: rename, replacing the destination.
std::expected<void, int> rename(std::string_view from, std::string_view to);

/// std::fs::hard_link: link(2).
std::expected<void, int> hard_link(std::string_view original, std::string_view link);

/// std::os::unix::fs::symlink: the argument named `original` is the target the
/// new link points at, `link` is the path created.
std::expected<void, int> symlink(std::string_view original, std::string_view link);

/// std::fs::read_link: readlink, the target as raw bytes.
std::expected<std::string, int> read_link(std::string_view path);

// ---------------------------------------------------------------------------
// std::fs::read_dir
// ---------------------------------------------------------------------------

/// One entry of std::fs::read_dir. Rust's ReadDir yields `DirEntry`s with
/// `path()` (the directory joined with the name), `file_name()` and
/// `metadata()`.
struct DirEntry {
    /// DirEntry::path(): the directory joined with the name, exactly as
    /// Path::join builds it -- no doubled separator when the directory already
    /// ends in one, no separator at all when the directory is empty.
    std::string path;

    /// DirEntry::file_name().
    std::string name;

    /// DirEntry::metadata(), which does NOT traverse a symlink this entry
    /// points at: Rust documents "This function will not traverse symlinks if
    /// this entry points at a symlink", and its unix implementation is lstat
    /// on the path. trash measured the difference: stat(2) here made a symlink
    /// to a directory look like the directory, and the trash walker recursed
    /// into it instead of charging the link's own length.
    ///
    /// An entry that could not be described (removed between readdir and the
    /// lstat, unreadable parent) keeps its error here rather than failing the
    /// whole listing, so a caller translates Rust's
    /// `let Ok(m) = e.metadata() else { continue }` directly. Every caller MUST
    /// test the result before dereferencing: `*metadata` on the error state is
    /// undefined, and quota.cpp was doing exactly that. ok() exists so the check
    /// reads as one: `if (!entry.ok()) { continue; }`.
    std::expected<struct ::stat, int> metadata;

    bool ok() const { return metadata.has_value(); }
};

/// std::fs::read_dir: every entry except "." and ".." (Rust's ReadDir skips
/// both), in the order readdir returns them. The directory is read with
/// ovl::sys::DirStream, which owns DIR*.
std::expected<std::vector<DirEntry>, int> read_dir(std::string_view path);

// ---------------------------------------------------------------------------
// std::fs::read / read_to_string / write
// ---------------------------------------------------------------------------

/// std::fs::read: the whole file as bytes.
std::expected<std::vector<uint8_t>, int> read(std::string_view path);

/// std::fs::read_to_string: the whole file, which must be valid UTF-8.
/// C++: Rust reports invalid UTF-8 as an ErrorKind::InvalidData error with no
/// errno; the int result cannot carry that, so EINVAL is returned instead. A
/// caller that wrote `.unwrap_or_default()` behaves identically ("" in both
/// cases); a caller that propagated the error would print a different message.
std::expected<std::string, int> read_to_string(std::string_view path);

/// std::fs::write: create or truncate, mode 0o666 minus umask.
std::expected<void, int> write(std::string_view path, std::string_view contents);

// ---------------------------------------------------------------------------
// std::fs::File::open / File::create and the OpenOptions combinations used
// ---------------------------------------------------------------------------

/// Open with explicit flags and mode, the OpenOptions escape hatch (Rust used
/// it for the mount lock, the quota file and the trash log). O_CLOEXEC is added
/// to FLAGS: nothing this daemon opens may leak into a child process.
std::expected<UniqueFd, int> open(std::string_view path, int flags, uint32_t mode);

/// OpenOptions::new().create(true).append(true).open(path): create if missing,
/// append, mode 0o666 minus umask.
std::expected<UniqueFd, int> open_append(std::string_view path);

/// File::create: O_WRONLY|O_CREAT|O_TRUNC, mode 0o666 minus umask.
std::expected<UniqueFd, int> create(std::string_view path);

// ---------------------------------------------------------------------------
// Path::exists / std::fs::exists
// ---------------------------------------------------------------------------

/// std::fs::exists: stat and report whether it resolved. A path the daemon may
/// not stat is an error, not "absent".
std::expected<bool, int> exists(std::string_view path);

/// Path::exists: the same question with every error folded into false.
bool path_exists(std::string_view path);

// ---------------------------------------------------------------------------
// std::io on descriptors
// ---------------------------------------------------------------------------

/// io::Write::write_all: write until every byte is out, retrying EINTR.
std::expected<void, int> write_all(int fd, std::string_view bytes);

/// io::Read::read_to_end: read until EOF.
std::expected<std::vector<uint8_t>, int> read_to_end(int fd);

/// io::copy: read/write loop with a 64 KiB buffer, retrying EINTR, from IN_FD
/// to OUT_FD, returning the byte count. Named copy_fd because std::fs::copy
/// (path to path) already holds the name `copy` in this namespace.
std::expected<uint64_t, int> copy_fd(int in_fd, int out_fd);

// ---------------------------------------------------------------------------
// std::io::Error Display
// ---------------------------------------------------------------------------

/// std::io::Error Display for an errno: "No such file or directory (os error 2)".
/// Same text as ovl::FsError::to_string()/its std::formatter; log lines that
/// print an error reproduce Rust byte for byte through this one function.
std::string io_error_text(int errno_value);

} // namespace ovl::sys::stdfs
