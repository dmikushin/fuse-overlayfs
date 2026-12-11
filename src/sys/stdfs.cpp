// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Rust standard library surface this port used outside src/sys: std::fs and
// the descriptor part of std::io. See stdfs.hpp for the module contract.

#include "sys/stdfs.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <optional>
#include <string>
#include <utility>

#include "error.hpp"
#include "sys/dir.hpp"
#include "sys/mod.hpp"

namespace ovl::sys::stdfs {

namespace {

// A NUL-terminated copy of PATH, EINVAL if it holds an interior NUL -- the same
// check Rust's CString::new did before every syscall it made from std::fs.
std::expected<std::string, int> cpath(std::string_view path) {
    auto c = cstr_bytes(path);
    if (!c) {
        return std::unexpected(c.error().err);
    }
    return std::string(std::move(*c));
}

// Parent of PATH as Rust Path::parent() computes it: the path without its last
// component, without a trailing slash; nullopt when there is no parent left.
std::optional<std::string> parent_of(std::string_view path) {
    if (path.empty()) {
        return std::nullopt;
    }
    size_t end = path.size();
    while (end > 1 && path[end - 1] == '/') {
        --end;
    }
    size_t slash = path.rfind('/', end - 1);
    if (slash == std::string_view::npos) {
        return std::nullopt;
    }
    while (slash > 0 && path[slash - 1] == '/') {
        --slash;
    }
    return std::string(path.substr(0, slash == 0 ? 1 : slash));
}

// Byte length of the valid UTF-8 sequence starting at S[I], or 0 if the bytes
// there are not a valid UTF-8 sequence (overlong forms, surrogates and values
// above U+10FFFF rejected, as Rust's str validation does).
size_t utf8_sequence_len(std::string_view s, size_t i) {
    auto byte = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
    unsigned char c = byte(i);
    if (c < 0x80) {
        return 1;
    }
    size_t len = 0;
    uint32_t value = 0;
    if ((c & 0xE0) == 0xC0) {
        len = 2;
        value = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        len = 3;
        value = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        len = 4;
        value = c & 0x07;
    } else {
        return 0;
    }
    if (i + len > s.size()) {
        return 0;
    }
    for (size_t k = 1; k < len; ++k) {
        unsigned char cc = byte(i + k);
        if ((cc & 0xC0) != 0x80) {
            return 0;
        }
        value = (value << 6) | (cc & 0x3F);
    }
    switch (len) {
    case 2:
        return value >= 0x80 ? len : 0;
    case 3:
        if (value < 0x800 || (value >= 0xD800 && value <= 0xDFFF)) {
            return 0;
        }
        return len;
    default:
        return (value >= 0x10000 && value <= 0x10FFFF) ? len : 0;
    }
}

bool is_valid_utf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        size_t len = utf8_sequence_len(s, i);
        if (len == 0) {
            return false;
        }
        i += len;
    }
    return true;
}

// remove_dir_all on a path already known to be a directory.
std::expected<void, int> remove_dir_all_dir(const std::string &path) {
    int raw = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (raw < 0) {
        // A directory that vanished between lstat and open is already gone.
        if (errno == ENOENT) {
            return {};
        }
        return std::unexpected(errno);
    }
    // C++: the names are collected before anything is removed. Measured:
    // unlinking an entry of the very directory a DIR* is iterating makes
    // readdir skip the entry that takes its place, and the directory with a
    // subdirectory in it then failed rmdir with ENOTEMPTY, leaving the subdir
    // behind. Collecting first keeps the result std::fs::remove_dir_all
    // promises, an empty directory removed; the outward behaviour (errors,
    // missing path accepted) is unchanged.
    std::vector<std::string> names;
    {
        auto stream = DirStream::from_fd(UniqueFd(raw));
        if (!stream) {
            return std::unexpected(stream.error().err);
        }
        for (;;) {
            auto entry = stream->next_entry();
            if (!entry) {
                break;
            }
            if (entry->name == "." || entry->name == "..") {
                continue;
            }
            names.push_back(entry->name);
        }
    }
    for (const auto &name : names) {
        std::string child = path + "/" + name;
        // The child's own type, by lstat and not by d_type (DT_UNKNOWN on some
        // filesystems): a directory is emptied and removed, everything else --
        // a symlink included -- is unlinked. Calling remove_dir_all on the child
        // would now fail ENOTDIR for a plain file, which is what
        // std::fs::remove_dir_all does at the top level; and calling only the
        // emptying helper left the child directory itself behind, so the parent
        // failed rmdir with ENOTEMPTY (both measured).
        auto st = symlink_metadata(child);
        if (!st) {
            // An entry removed by someone else in the meantime is not an error.
            if (st.error() == ENOENT) {
                continue;
            }
            return std::unexpected(st.error());
        }
        auto removed = S_ISDIR(st->st_mode) ? remove_dir_all(child) : remove_file(child);
        if (!removed) {
            if (removed.error() == ENOENT) {
                continue;
            }
            return removed;
        }
    }
    return {};
}

} // namespace

// std::fs::symlink_metadata: lstat, the link itself is described, not its
// target.
std::expected<Stat, int> symlink_metadata(std::string_view path) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    Stat st{};
    if (::lstat(c->c_str(), &st) < 0) {
        return std::unexpected(errno);
    }
    return st;
}

// std::fs::metadata: stat, follows symlinks.
std::expected<Stat, int> metadata(std::string_view path) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    Stat st{};
    if (::stat(c->c_str(), &st) < 0) {
        return std::unexpected(errno);
    }
    return st;
}

// std::fs::create_dir: mkdir, mode 0o777 minus umask. Fails with EEXIST if the
// path exists.
std::expected<void, int> create_dir(std::string_view path) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    if (::mkdir(c->c_str(), 0777) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

// std::fs::create_dir_all: every missing component, and an already existing
// directory at PATH is success rather than EEXIST.
std::expected<void, int> create_dir_all(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    for (;;) {
        auto c = cpath(path);
        if (!c) {
            return std::unexpected(c.error());
        }
        if (::mkdir(c->c_str(), 0777) == 0) {
            return {};
        }
        int err = errno;
        if (err == EEXIST) {
            auto st = metadata(path);
            if (st && S_ISDIR(st->st_mode)) {
                return {};
            }
            return std::unexpected(EEXIST);
        }
        if (err != ENOENT) {
            return std::unexpected(err);
        }
        auto parent = parent_of(path);
        if (!parent) {
            return std::unexpected(err);
        }
        auto made = create_dir_all(*parent);
        if (!made) {
            return made;
        }
    }
}

// std::fs::remove_dir: rmdir, the directory must be empty.
std::expected<void, int> remove_dir(std::string_view path) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    if (::rmdir(c->c_str()) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

// std::fs::remove_dir_all: the whole tree, and a path that does not exist is
// success rather than ENOENT.
std::expected<void, int> remove_dir_all(std::string_view path) {
    auto st = symlink_metadata(path);
    if (!st) {
        // Measured on rustc: std::fs::remove_dir_all of a missing path is
        // Err(NotFound), not Ok -- "tree again" below returns code 2. The trash
        // eviction call site (overlay.rs:5887) takes a different arm on Ok, so
        // this must not be swallowed.
        return std::unexpected(st.error());
    }
    // Measured on rustc, the three non-directory cases:
    //   a symlink (to a directory or dangling) -> Ok, only the link is removed,
    //     the target survives;
    //   a regular file -> Err(NotADirectory) code 20, the file SURVIVES.
    // So a symlink is unlinked here, and anything else that is not a directory
    // is ENOTDIR. Never unlink a non-directory in this function: that would
    // delete a file Rust refuses to touch.
    if (S_ISLNK(st->st_mode)) {
        return remove_file(path);
    }
    if (!S_ISDIR(st->st_mode)) {
        return std::unexpected(ENOTDIR);
    }
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    auto removed = remove_dir_all_dir(*c);
    if (!removed) {
        return removed;
    }
    if (::rmdir(c->c_str()) < 0) {
        // The directory went away under us: nothing left to remove.
        if (errno == ENOENT) {
            return {};
        }
        return std::unexpected(errno);
    }
    return {};
}

// std::fs::remove_file: unlink, no EISDIR retry -- a directory stays EISDIR.
std::expected<void, int> remove_file(std::string_view path) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    if (::unlink(c->c_str()) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

// std::fs::rename: rename, replacing the destination.
std::expected<void, int> rename(std::string_view from, std::string_view to) {
    auto c_from = cpath(from);
    if (!c_from) {
        return std::unexpected(c_from.error());
    }
    auto c_to = cpath(to);
    if (!c_to) {
        return std::unexpected(c_to.error());
    }
    if (::rename(c_from->c_str(), c_to->c_str()) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

// std::fs::hard_link: link(2).
std::expected<void, int> hard_link(std::string_view original, std::string_view link) {
    auto c_original = cpath(original);
    if (!c_original) {
        return std::unexpected(c_original.error());
    }
    auto c_link = cpath(link);
    if (!c_link) {
        return std::unexpected(c_link.error());
    }
    if (::link(c_original->c_str(), c_link->c_str()) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

// std::os::unix::fs::symlink: the argument named `original` is the target the
// new link points at, `link` is the path created.
std::expected<void, int> symlink(std::string_view original, std::string_view link) {
    auto c_original = cpath(original);
    if (!c_original) {
        return std::unexpected(c_original.error());
    }
    auto c_link = cpath(link);
    if (!c_link) {
        return std::unexpected(c_link.error());
    }
    if (::symlink(c_original->c_str(), c_link->c_str()) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

// std::fs::read_link: readlink, the target as raw bytes.
std::expected<std::string, int> read_link(std::string_view path) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    std::string buf(256, '\0');
    for (;;) {
        ssize_t n = ::readlink(c->c_str(), buf.data(), buf.size());
        if (n < 0) {
            return std::unexpected(errno);
        }
        // A result that fills the buffer may be truncated: grow and ask again.
        if (static_cast<size_t>(n) < buf.size()) {
            buf.resize(static_cast<size_t>(n));
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

// std::fs::read_dir: every entry except "." and ".." (Rust's ReadDir skips
// both), in the order readdir returns them. The directory is read with
// ovl::sys::DirStream, which owns DIR*.
std::expected<std::vector<DirEntry>, int> read_dir(std::string_view path) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    int fd = ::open(c->c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(errno);
    }
    auto stream = DirStream::from_fd(UniqueFd(fd));
    if (!stream) {
        return std::unexpected(stream.error().err);
    }
    std::vector<DirEntry> out;
    for (;;) {
        auto entry = stream->next_entry();
        if (!entry) {
            break;
        }
        if (entry->name == "." || entry->name == "..") {
            continue;
        }
        DirEntry item;
        item.name = entry->name;
        // Path::join: no doubled separator, none at all for an empty directory.
        if (path.empty()) {
            item.path = entry->name;
        } else if (path.back() == '/') {
            item.path = std::string(path) + entry->name;
        } else {
            item.path = std::string(path) + "/" + entry->name;
        }
        // Resolved with symlink_metadata (lstat on the full path), which is what
        // Rust's DirEntry::metadata() does -- it must not traverse a symlink the
        // entry points at. Measured: for a symlink to a longer file Rust gives
        // is_symlink with the link's own length, and stat(2) gave the target's.
        // Rust resolves lazily, when the caller asks; here it is resolved once
        // per entry while the listing is built. A caller that asked for every
        // entry's metadata, as the Rust call sites did, sees the same results.
        auto st = symlink_metadata(item.path);
        if (st) {
            item.metadata = *st;
        } else {
            item.metadata = std::unexpected(st.error());
        }
        out.push_back(std::move(item));
    }
    return out;
}

// std::fs::read: the whole file as bytes.
std::expected<std::vector<uint8_t>, int> read(std::string_view path) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    int fd = ::open(c->c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(errno);
    }
    UniqueFd owned(fd);
    return read_to_end(owned.as_raw_fd());
}

// std::fs::read_to_string: the whole file, which must be valid UTF-8.
std::expected<std::string, int> read_to_string(std::string_view path) {
    auto bytes = read(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    std::string_view view(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    if (!is_valid_utf8(view)) {
        // C++: see stdfs.hpp -- Rust has no errno for this, EINVAL stands in.
        return std::unexpected(EINVAL);
    }
    return std::string(view);
}

// std::fs::write: create or truncate, mode 0o666 minus umask.
std::expected<void, int> write(std::string_view path, std::string_view contents) {
    auto fd = create(path);
    if (!fd) {
        return std::unexpected(fd.error());
    }
    return write_all(fd->as_raw_fd(), contents);
}

// Open with explicit flags and mode, the OpenOptions escape hatch (Rust used it
// for the mount lock, the quota file and the trash log). O_CLOEXEC is added to
// FLAGS: nothing this daemon opens may leak into a child process.
std::expected<UniqueFd, int> open(std::string_view path, int flags, uint32_t mode) {
    auto c = cpath(path);
    if (!c) {
        return std::unexpected(c.error());
    }
    int fd = ::open(c->c_str(), flags | O_CLOEXEC, static_cast<mode_t>(mode));
    if (fd < 0) {
        return std::unexpected(errno);
    }
    return UniqueFd(fd);
}

// OpenOptions::new().create(true).append(true).open(path): create if missing,
// append, mode 0o666 minus umask.
std::expected<UniqueFd, int> open_append(std::string_view path) {
    return open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
}

// File::create: O_WRONLY|O_CREAT|O_TRUNC, mode 0o666 minus umask.
std::expected<UniqueFd, int> create(std::string_view path) {
    return open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
}

// std::fs::exists: stat and report whether it resolved. A path the daemon may
// not stat is an error, not "absent".
std::expected<bool, int> exists(std::string_view path) {
    auto st = metadata(path);
    if (st) {
        return true;
    }
    if (st.error() == ENOENT) {
        return false;
    }
    return std::unexpected(st.error());
}

// Path::exists: the same question with every error folded into false.
bool path_exists(std::string_view path) { return metadata(path).has_value(); }

// io::Write::write_all: write until every byte is out, retrying EINTR.
std::expected<void, int> write_all(int fd, std::string_view bytes) {
    size_t done = 0;
    while (done < bytes.size()) {
        ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(errno);
        }
        done += static_cast<size_t>(n);
    }
    return {};
}

// io::Read::read_to_end: read until EOF.
std::expected<std::vector<uint8_t>, int> read_to_end(int fd) {
    std::vector<uint8_t> out;
    uint8_t buf[8192];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(errno);
        }
        if (n == 0) {
            return out;
        }
        out.insert(out.end(), buf, buf + n);
    }
}

// io::copy: read/write loop with a 64 KiB buffer, retrying EINTR, from IN_FD
// to OUT_FD, returning the byte count. Named copy_fd because std::fs::copy
// (path to path) already holds the name `copy` in this namespace.
std::expected<uint64_t, int> copy_fd(int in_fd, int out_fd) {
    std::vector<uint8_t> buf(64 * 1024);
    uint64_t total = 0;
    for (;;) {
        ssize_t n = ::read(in_fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(errno);
        }
        if (n == 0) {
            return total;
        }
        size_t done = 0;
        while (done < static_cast<size_t>(n)) {
            ssize_t w = ::write(out_fd, buf.data() + done, static_cast<size_t>(n) - done);
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return std::unexpected(errno);
            }
            done += static_cast<size_t>(w);
        }
        total += static_cast<uint64_t>(n);
    }
}

// std::io::Error Display for an errno: "No such file or directory (os error 2)".
std::string io_error_text(int errno_value) { return FsError::from_errno(errno_value).to_string(); }

} // namespace ovl::sys::stdfs
