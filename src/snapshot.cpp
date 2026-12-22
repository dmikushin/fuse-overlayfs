// SPDX-License-Identifier: GPL-2.0-or-later
//
// See snapshot.hpp.

#include "snapshot.hpp"

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/stat.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <format>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

#include "log.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/openat2.hpp"
#include "sys/stdfs.hpp"
#include "sys/unix_socket.hpp"
#include "sys/xattr.hpp"
#include "tree_copy.hpp"
#include "util.hpp"

namespace ovl::snapshot {

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::string_view REQUEST{"snapshot\0", 9};
/// Seconds a connected client has to send its request.
constexpr int REQUEST_SECS = 5;
/// The threads of one copy.
constexpr unsigned COPY_THREADS = 8;
/// How long to wait for the write-backs in progress; writers go on meanwhile.
constexpr std::chrono::milliseconds SETTLE_LIMIT{5000};

std::unexpected<TreeCopyError> failure(int err, std::string what) {
    return std::unexpected(TreeCopyError{err, std::move(what)});
}

int64_t micros(Clock::duration d) {
    return std::chrono::duration_cast<std::chrono::microseconds>(d).count();
}

/// S as a JSON string.
std::string json(std::string_view s) {
    std::string out = "\"";
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        size_t len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        if (c < 0x20 || c == '"' || c == '\\' || c == 0x7F) {
            out += std::format("\\u{:04x}", c);
            len = 1;
        } else if (i + len <= s.size() && is_valid_utf8(s.substr(i, len))) {
            out += s.substr(i, len);
        } else {
            out += std::format("\\udc{:02x}", c);
            len = 1;
        }
        i += len;
    }
    return out + "\"";
}

/// DIR without trailing slashes, split into its parent and itself.
std::pair<std::string, std::string> split(std::string_view dir) {
    while (dir.size() > 1 && dir.back() == '/') {
        dir.remove_suffix(1);
    }
    const size_t slash = dir.rfind('/');
    return {std::string(dir.substr(0, slash == 0 ? 1 : slash)), std::string(dir)};
}

/// A directory being filled: DIR.partial, removed again unless published.
class Partial {
public:
    explicit Partial(const std::string &dir) : path_(dir + ".partial") {}
    ~Partial() {
        if (!created_) {
            return;
        }
        if (auto r = remove_tree(path_); !r) {
            LOG_WARN("snapshot: remove {}: {}", path_, sys::stdfs::io_error_text(r.error()));
        }
    }
    Partial(const Partial &) = delete;
    Partial &operator=(const Partial &) = delete;

    std::expected<void, TreeCopyError> create() {
        // What an interrupted copy left under this name of ours.
        if (auto r = remove_tree(path_); !r && r.error() != ENOENT) {
            return failure(r.error(), "remove " + path_);
        }
        if (auto r = sys::mkdirat(AT_FDCWD, path_, 0700); !r) {
            return failure(r.error().err, "mkdir " + path_);
        }
        created_ = true;
        // Whatever the umask left.
        if (auto r = sys::fchmodat(AT_FDCWD, path_, 0700, 0); !r) {
            return failure(r.error().err, "chmod " + path_);
        }
        auto fd = sys::open_trusted(path_, O_RDONLY | O_DIRECTORY, 0);
        if (!fd) {
            return failure(fd.error().err, "open " + path_);
        }
        fd_ = std::move(*fd);
        // The parent's default ACL would be inherited by the whole copy.
        for (const char *acl : {"system.posix_acl_default", "system.posix_acl_access"}) {
            const auto r = sys::lremovexattr(path_, acl);
            if (!r && r.error().err != ENODATA && r.error().err != ENOTSUP) {
                return failure(r.error().err, std::format("remove {} of {}", acl, path_));
            }
        }
        return {};
    }

    int fd() const { return fd_; }

    /// Everything on disk, then the final name DIR, below PARENT.
    std::expected<void, TreeCopyError> publish(const std::string &parent, const std::string &dir,
                                               uint32_t rename_flags) {
        if (auto r = sys::syncfs(fd_); !r) {
            return failure(r.error().err, "syncfs " + path_);
        }
        if (auto r = sys::renameat2(AT_FDCWD, path_, AT_FDCWD, dir, rename_flags); !r) {
            return failure(r.error().err, "rename " + path_ + " to " + dir);
        }
        created_ = false;
        if (auto r = sys::sync_dir(parent); !r) {
            return failure(r.error().err, "fsync " + parent);
        }
        return {};
    }

private:
    std::string path_;
    /// path_ is ours to remove: made here, not renamed yet.
    bool created_ = false;
    sys::UniqueFd fd_;
};

struct Taken {
    TreeCopyReport copy;
    int64_t paused_us;
    int64_t total_us;
    bool mapped_flushed;
};

std::expected<Taken, TreeCopyError> take(const Server &server, OverlayFs &fs,
                                         std::string_view target) {
    const auto started = Clock::now();
    if (!target.starts_with('/')) {
        return failure(EINVAL, "not an absolute directory: " + std::string(target));
    }
    const auto [parent, dir] = split(target);
    if (const auto st = sys::fstatat(AT_FDCWD, dir, AT_SYMLINK_NOFOLLOW); st) {
        return failure(EEXIST, dir);
    } else if (st.error().err != ENOENT) {
        return failure(st.error().err, "stat " + dir);
    }
    const auto parent_st = sys::fstatat(AT_FDCWD, parent, 0);
    if (!parent_st) {
        return failure(parent_st.error().err, "stat " + parent);
    }
    {
        // A stat asks nothing of the root's mode, which may deny this process.
        const auto mount_st = sys::fstatat(AT_FDCWD, server.mountpoint, 0);
        if (!mount_st) {
            return failure(mount_st.error().err, "stat " + server.mountpoint);
        }
        if (mount_st->st_dev == parent_st->st_dev) {
            // The copy would write into the mount it holds back: for ever.
            return failure(EINVAL, dir + " is inside the mount");
        }
    }
    // Before the gate closes: the other threads must serve the write-backs.
    const bool mapped_flushed = fs.flush_mapped(*server.barrier, SETTLE_LIMIT);
    if (!mapped_flushed) {
        LOG_WARN("snapshot: {}: stores into shared mappings may be missing", dir);
    }
    Partial partial(dir);
    if (auto r = partial.create(); !r) {
        return std::unexpected(r.error());
    }
    std::expected<TreeCopyReport, TreeCopyError> copy;
    const auto paused = Clock::now();
    {
        const WriteGate::Closed closed(fs.gate);
        copy = copy_tree(server.upper, partial.fd(), COPY_THREADS);
    }
    const int64_t paused_us = micros(Clock::now() - paused);
    if (!copy) {
        return std::unexpected(copy.error());
    }
    if (auto r = partial.publish(parent, dir, RENAME_NOREPLACE); !r) {
        return std::unexpected(r.error());
    }
    return Taken{std::move(*copy), paused_us, micros(Clock::now() - started), mapped_flushed};
}

std::string answer(const std::expected<Taken, TreeCopyError> &taken) {
    if (!taken) {
        const TreeCopyError &e = taken.error();
        return std::format("{{\"ok\": false, \"errno\": {}, \"error\": {}}}\n", e.err,
                           json(e.what + ": " + sys::stdfs::io_error_text(e.err)));
    }
    std::string sockets;
    for (const std::string &s : taken->copy.sockets) {
        sockets += (sockets.empty() ? "" : ", ") + json(s);
    }
    return std::format("{{\"ok\": true, \"entries\": {}, \"copied_bytes\": {}, "
                       "\"reflinked_bytes\": {}, \"paused_us\": {}, \"total_us\": {}, "
                       "\"mapped_flushed\": {}, \"sockets\": [{}]}}\n",
                       taken->copy.entries, taken->copy.copied_bytes, taken->copy.reflinked_bytes,
                       taken->paused_us, taken->total_us, taken->mapped_flushed, sockets);
}

void serve_one(const Server &server, OverlayFs &fs) {
    const auto conn = sys::unix_accept(server.listener, REQUEST_SECS);
    if (!conn) {
        LOG_WARN("control: accept: {}", conn.error().to_string());
        // EMFILE and the like do not go away by asking again at once.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return;
    }
    const auto bytes = sys::stdfs::read_to_end(*conn);
    if (!bytes) {
        LOG_WARN("control: reading a request: {}", sys::stdfs::io_error_text(bytes.error()));
        return;
    }
    const std::string_view request(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    std::expected<Taken, TreeCopyError> taken;
    if (!request.starts_with(REQUEST) || request.find('\0', REQUEST.size()) != request.npos) {
        taken = failure(EINVAL, "control: unknown request");
    } else {
        taken = take(server, fs, request.substr(REQUEST.size()));
    }
    const std::string line = answer(taken);
    LOG_INFO("control: {}", line);
    if (auto r = sys::stdfs::write_all(*conn, line); !r) {
        LOG_WARN("control: the client left before the answer {}", line);
    }
}

} // namespace

std::expected<Server, std::string> Server::open(const std::string &socket,
                                                const std::string &upperdir,
                                                const std::string &mountpoint) {
    auto upper = sys::open_trusted(upperdir, O_RDONLY | O_DIRECTORY, 0);
    if (!upper) {
        return std::unexpected(std::format("open {}: {}", upperdir, upper.error().to_string()));
    }
    auto listener = sys::unix_listen(socket);
    if (!listener) {
        return std::unexpected(
            std::format("listen on {}: {}", socket, listener.error().to_string()));
    }
    return Server{std::move(*listener), std::move(*upper), mountpoint, nullptr};
}

void start(Server server, OverlayFs &fs) {
    try {
        std::thread([server = std::move(server), &fs] {
            for (;;) {
                try {
                    serve_one(server, fs);
                } catch (const std::exception &e) { // the standard library's bad_alloc
                    LOG_ERROR("control: a request was dropped: {}", e.what());
                }
            }
        }).detach();
    } catch (const std::system_error &e) {
        LOG_ERROR("control: starting the thread failed ({}); no snapshots can be taken", e.what());
    }
}

int client(std::string_view socket, const std::string &dir) {
    const auto say = [](std::string_view step, const std::string &error) {
        std::fprintf(stderr, "fuse-overlayfs: %.*s: %s\n", static_cast<int>(step.size()),
                     step.data(), error.c_str());
        return 1;
    };
    const auto conn = sys::unix_connect(socket);
    if (!conn) {
        return say(socket, conn.error().to_string());
    }
    if (auto r = sys::stdfs::write_all(*conn, std::string(REQUEST) + dir); !r) {
        return say("send the request", sys::stdfs::io_error_text(r.error()));
    }
    if (auto r = sys::shutdown_write(*conn); !r) {
        return say("send the request", r.error().to_string());
    }
    const auto bytes = sys::stdfs::read_to_end(*conn);
    if (!bytes) {
        return say("read the answer", sys::stdfs::io_error_text(bytes.error()));
    }
    const std::string_view line(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    if (!line.ends_with('\n')) {
        return say("no answer", "the daemon ended or dropped the request");
    }
    std::fwrite(line.data(), 1, line.size(), stdout);
    return line.starts_with("{\"ok\": true") ? 0 : 1;
}

std::expected<void, std::string> restore(const std::string &snapshot, const std::string &upperdir) {
    const auto message = [](const TreeCopyError &e) {
        return std::unexpected(e.what + ": " + sys::stdfs::io_error_text(e.err));
    };
    const auto [parent, dir] = split(upperdir);
    const auto present = sys::stdfs::read_dir(dir);
    if (!present) {
        return message({present.error(), "read " + dir});
    }
    if (!present->empty()) {
        return message({ENOTEMPTY, dir});
    }
    const auto src = sys::open_trusted(snapshot, O_RDONLY | O_DIRECTORY, 0);
    if (!src) {
        return message({src.error().err, "open " + snapshot});
    }
    Partial partial(dir);
    if (auto r = partial.create(); !r) {
        return message(r.error());
    }
    if (auto r = copy_tree(*src, partial.fd(), COPY_THREADS); !r) {
        return message(r.error());
    }
    // Replaces the empty directory; ENOTEMPTY if it is not empty any more.
    if (auto r = partial.publish(parent, dir, 0); !r) {
        return message(r.error());
    }
    return {};
}

} // namespace ovl::snapshot
