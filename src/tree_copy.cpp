// SPDX-License-Identifier: GPL-2.0-or-later
//
// See tree_copy.hpp. The unit of work is a directory (its entries are created
// and its small files copied by one thread) or one large file. Directories are
// created 0700 and get their metadata after all the work is done, children
// before parents: creating an entry changes its directory's mtime, and a
// read-only directory accepts no entries.

#include "tree_copy.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <expected>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "error.hpp"
#include "sys/dir.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/openat2.hpp"
#include "sys/process.hpp"
#include "sys/stdfs.hpp"
#include "sys/xattr.hpp"

namespace ovl {

namespace {

/// A regular file above this size is a unit of work of its own.
constexpr int64_t LARGE_FILE = 1 << 20;

using Result = std::expected<void, TreeCopyError>;

std::unexpected<TreeCopyError> failure(int err, std::string_view step, std::string_view rel) {
    return std::unexpected(TreeCopyError{err, std::string(step) + " " + std::string(rel)});
}

/// Return from the calling function when CALL, the STEP on REL, failed.
#define STEP(call, step, rel)                                                                      \
    if (const auto &step_result = (call); !step_result) {                                          \
        return failure(step_result.error().err, step, rel);                                        \
    }

/// Return from the calling function when CALL failed with a TreeCopyError.
#define PASS_ON(call)                                                                              \
    if (const auto &passed = (call); !passed) {                                                    \
        return std::unexpected(passed.error());                                                    \
    }

using Xattrs = std::vector<std::pair<std::string, std::vector<uint8_t>>>;

/// Read a variable-size answer: ask for its size, then for its bytes.
template <typename Call> std::expected<std::vector<uint8_t>, FsError> sized(Call call) {
    auto n = call(nullptr, size_t{0});
    if (!n) {
        return std::unexpected(n.error());
    }
    std::vector<uint8_t> buf(*n);
    if (!buf.empty()) {
        n = call(buf.data(), buf.size());
        if (!n) {
            return std::unexpected(n.error());
        }
        buf.resize(*n);
    }
    return buf;
}

/// Every xattr of PATH (a /proc/self/fd path; the last component is not
/// followed). A filesystem without xattrs has none to copy.
std::expected<Xattrs, TreeCopyError> read_xattrs(const std::string &path, std::string_view rel) {
    const auto list = sized([&](uint8_t *b, size_t n) { return sys::llistxattr(path, b, n); });
    Xattrs out;
    if (!list) {
        if (list.error().err == ENOTSUP) {
            return out;
        }
        return failure(list.error().err, "listxattr", rel);
    }
    const std::string_view names(reinterpret_cast<const char *>(list->data()), list->size());
    for (size_t at = 0; at < names.size();) {
        const std::string name(names.substr(at, names.find('\0', at) - at));
        at += name.size() + 1;
        auto value = sized([&](uint8_t *b, size_t n) { return sys::lgetxattr(path, name, b, n); });
        if (!value) {
            return failure(value.error().err, "getxattr " + name, rel);
        }
        out.emplace_back(name, std::move(*value));
    }
    return out;
}

/// Owner, xattrs, times, mode. The order matters: chown clears setuid and file
/// capabilities, an access ACL rewrites the group bits, and a directory without
/// its search bit no longer resolves the "." this is called with.
Result apply_meta(int dirfd, const std::string &name, const struct stat &st, const Xattrs &xattrs,
                  std::string_view rel) {
    const auto now = sys::fstatat(dirfd, name, AT_SYMLINK_NOFOLLOW);
    STEP(now, "stat copy", rel);
    if (now->st_uid != st.st_uid || now->st_gid != st.st_gid) {
        STEP(sys::fchownat(dirfd, name, st.st_uid, st.st_gid, AT_SYMLINK_NOFOLLOW), "chown", rel);
    }
    const std::string path = sys::proc_fd_path(dirfd, name);
    for (const auto &[key, value] : xattrs) {
        STEP(sys::lsetxattr(path, key, std::span<const uint8_t>(value), 0), "setxattr " + key, rel);
    }
    STEP(sys::utimensat(dirfd, name, {st.st_atim, st.st_mtim}, AT_SYMLINK_NOFOLLOW), "utimens",
         rel);
    if (!S_ISLNK(st.st_mode)) {
        STEP(sys::fchmodat(dirfd, name, st.st_mode & 07777, 0), "chmod", rel);
    }
    return {};
}

class Copier {
public:
    Copier(int src, int dst) : src_(src), dst_(dst) {}

    std::expected<TreeCopyReport, TreeCopyError> run(unsigned threads) {
        const auto root = sys::fstat(src_);
        STEP(root, "stat", ".");
        const auto dst = sys::fstat(dst_);
        STEP(dst, "stat copy", ".");
        dst_stat_ = *dst;
        push({".", *root});
        std::vector<std::thread> pool;
        for (unsigned i = 1; i < threads; ++i) {
            try {
                pool.emplace_back([this] { work(); });
            } catch (const std::system_error &) {
                break; // no more threads to have: the ones running do the work
            }
        }
        work();
        for (std::thread &t : pool) {
            t.join();
        }
        restore_modes();
        if (failed_) {
            return std::unexpected(*failed_);
        }
        for (auto d = dirs_.rbegin(); d != dirs_.rend(); ++d) {
            // Through its own descriptor, as "."; its xattrs were read already.
            const auto fd = sys::safe_openat(dst_, d->rel, O_RDONLY | O_DIRECTORY, 0);
            STEP(fd, "open copy", d->rel);
            PASS_ON(apply_meta(*fd, ".", d->st, d->xattrs, d->rel));
        }
        report_.copied_bytes = copied_;
        report_.reflinked_bytes = reflinked_;
        std::sort(report_.sockets.begin(), report_.sockets.end());
        return std::move(report_);
    }

private:
    struct Task {
        std::string rel;
        struct stat st;
    };
    struct Dir {
        std::string rel;
        struct stat st;
        Xattrs xattrs;
    };

    /// Take tasks until none is left and none is running, or one failed.
    void work() {
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait(lock, [this] { return !tasks_.empty() || pending_ == 0 || failed_; });
                if (tasks_.empty() || failed_) {
                    return;
                }
                task = std::move(tasks_.back());
                tasks_.pop_back();
            }
            Result done;
            try {
                done = S_ISDIR(task.st.st_mode) ? copy_dir(task) : copy_large(task);
            } catch (const std::exception &) { // the standard library's bad_alloc
                done = std::unexpected(TreeCopyError{ENOMEM, "copy"});
            }
            std::lock_guard<std::mutex> lock(mutex_);
            if (!done && !failed_) {
                failed_ = std::move(done.error());
            }
            if (--pending_ == 0 || failed_) {
                changed_.notify_all();
            }
        }
    }

    void push(Task task) {
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_.push_back(std::move(task));
        ++pending_;
        changed_.notify_one();
    }

    /// Make NAME readable when its owner, this process, locked himself out.
    /// Root needs no permission bit.
    Result make_readable(int dirfd, const std::string &name, const std::string &rel,
                         const struct stat &st) {
        const mode_t want = S_ISDIR(st.st_mode) ? 0500 : 0400;
        const uint32_t euid = sys::geteuid();
        if (euid == 0 || st.st_uid != euid || (st.st_mode & want) == want) {
            return {};
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            modes_.push_back({rel, st});
        }
        STEP(sys::fchmodat(dirfd, name, (st.st_mode & 07777) | want, 0), "chmod u+r", rel);
        return {};
    }

    /// Undo make_readable, children before parents.
    void restore_modes() {
        for (auto m = modes_.rbegin(); m != modes_.rend(); ++m) {
            auto parent = sys::open_parent_safe_cstr(src_, m->rel);
            auto done = parent ? sys::fchmodat(std::get<1>(*parent), std::get<2>(*parent),
                                               m->st.st_mode & 07777, 0)
                               : std::unexpected(parent.error());
            if (!done && !failed_) {
                failed_ = TreeCopyError{done.error().err, "restore the mode of " + m->rel};
            }
        }
    }

    Result copy_dir(const Task &task) {
        const auto src = sys::safe_openat(src_, task.rel, O_RDONLY | O_DIRECTORY, 0);
        STEP(src, "open directory", task.rel);
        const auto dst = sys::safe_openat(dst_, task.rel, O_RDONLY | O_DIRECTORY, 0);
        STEP(dst, "open copy", task.rel);
        auto xattrs = read_xattrs(sys::proc_fd_path(*src, "."), task.rel);
        PASS_ON(xattrs);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            dirs_.push_back({task.rel, task.st, std::move(*xattrs)});
        }
        auto stream = sys::DirStream::from_raw_fd(*src);
        STEP(stream, "read directory", task.rel);
        uint64_t entries = 0;
        for (;;) {
            errno = 0; // readdir(3): the only way to tell an error from the end
            const auto entry = stream->next_entry();
            if (!entry) {
                if (errno != 0) {
                    return failure(errno, "read directory", task.rel);
                }
                break;
            }
            if (entry->name == "." || entry->name == "..") {
                continue;
            }
            PASS_ON(copy_entry(*src, *dst, entry->name,
                               task.rel == "." ? entry->name : task.rel + "/" + entry->name));
            ++entries;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        report_.entries += entries;
        return {};
    }

    Result copy_entry(int src, int dst, const std::string &name, const std::string &rel) {
        const auto found = sys::fstatat(src, name, AT_SYMLINK_NOFOLLOW);
        STEP(found, "stat", rel);
        const struct stat &st = *found;
        if (S_ISDIR(st.st_mode)) {
            if (st.st_dev == dst_stat_.st_dev && st.st_ino == dst_stat_.st_ino) {
                return failure(EINVAL, "the copy would contain itself:", rel);
            }
            PASS_ON(make_readable(src, name, rel, st));
            STEP(sys::mkdirat(dst, name, 0700), "mkdir", rel);
            STEP(sys::fchmodat(dst, name, 0700, 0), "chmod", rel); // whatever the umask left
            push({rel, st});
            return {};
        }
        if (st.st_nlink > 1) {
            // Under the lock from the lookup to the creation, so the thread
            // that finds the first name in the map also finds the file.
            std::lock_guard<std::mutex> lock(links_mutex_);
            const auto [first, added] = links_.try_emplace({st.st_dev, st.st_ino}, rel);
            if (!added) {
                const auto parent = sys::open_parent_safe_cstr(dst_, first->second);
                STEP(parent, "open copy", first->second);
                STEP(sys::linkat(std::get<1>(*parent), std::get<2>(*parent), dst, name, 0), "link",
                     rel);
                return {};
            }
            PASS_ON(create(src, dst, name, rel, st));
        } else {
            PASS_ON(create(src, dst, name, rel, st));
        }
        if (S_ISREG(st.st_mode)) {
            PASS_ON(make_readable(src, name, rel, st));
            if (st.st_size > LARGE_FILE) {
                push({rel, st});
                return {};
            }
            return copy_regular(src, dst, name, rel, st);
        }
        const auto xattrs = read_xattrs(sys::proc_fd_path(src, name), rel);
        PASS_ON(xattrs);
        return apply_meta(dst, name, st, *xattrs, rel);
    }

    /// Create the object; its content and metadata come later.
    Result create(int src, int dst, const std::string &name, const std::string &rel,
                  const struct stat &st) {
        if (S_ISREG(st.st_mode)) {
            STEP(sys::mknodat(dst, name, S_IFREG | 0600, 0), "create", rel);
            STEP(sys::fchmodat(dst, name, 0600, 0), "chmod", rel); // whatever the umask left
        } else if (S_ISLNK(st.st_mode)) {
            const auto target = sys::readlinkat(src, name);
            STEP(target, "readlink", rel);
            STEP(sys::symlinkat(*target, dst, name), "symlink", rel);
        } else {
            // FIFO, socket, device; a whiteout is the character device 0/0,
            // the one device an unprivileged process may create. Never opened
            // here, so the umask does not matter: apply_meta sets the mode.
            STEP(sys::mknodat(dst, name, (st.st_mode & S_IFMT) | 0600, st.st_rdev), "mknod", rel);
            if (S_ISSOCK(st.st_mode)) {
                std::lock_guard<std::mutex> lock(mutex_);
                report_.sockets.push_back(rel);
            }
        }
        return {};
    }

    Result copy_large(const Task &task) {
        const auto src = sys::open_parent_safe_cstr(src_, task.rel);
        STEP(src, "open", task.rel);
        const auto dst = sys::open_parent_safe_cstr(dst_, task.rel);
        STEP(dst, "open copy", task.rel);
        return copy_regular(std::get<1>(*src), std::get<1>(*dst), std::get<2>(*src), task.rel,
                            task.st);
    }

    Result copy_regular(int src, int dst, const std::string &name, const std::string &rel,
                        const struct stat &st) {
        if (st.st_size > 0) {
            const auto in = sys::safe_openat(src, name, O_RDONLY | O_NOFOLLOW, 0);
            STEP(in, "open", rel);
            const auto out = sys::safe_openat(dst, name, O_WRONLY | O_NOFOLLOW, 0);
            STEP(out, "open copy", rel);
            PASS_ON(copy_data(*in, *out, st.st_size, rel));
        }
        const auto xattrs = read_xattrs(sys::proc_fd_path(src, name), rel);
        PASS_ON(xattrs);
        return apply_meta(dst, name, st, *xattrs, rel);
    }

    /// Share the data by FICLONE where the filesystem can, else copy the
    /// extents that hold data. Small files too: on btrfs 100000 files of 600
    /// bytes took 21 to 31 s cloned and 48 to 62 s copied.
    Result copy_data(int in, int out, int64_t size, const std::string &rel) {
        if (reflink_) {
            const auto cloned = sys::ficlone(out, in);
            if (cloned) {
                reflinked_ += static_cast<uint64_t>(size);
                return {};
            }
            // EINVAL is about this file (e.g. btrfs nodatacow); the rest are
            // about the pair of filesystems, so nobody needs to ask again.
            if (cloned.error().err != EINVAL) {
                reflink_ = false;
            }
        }
        STEP(sys::ftruncate(out, size), "truncate", rel);
        int64_t at = 0;
        while (at < size) {
            const auto data = sys::lseek(in, at, SEEK_DATA);
            if (!data && data.error().err == ENXIO) {
                break; // a hole up to the end
            }
            STEP(data, "seek data", rel);
            at = *data;
            const auto hole = sys::lseek(in, at, SEEK_HOLE);
            STEP(hole, "seek hole", rel);
            const int64_t end = std::min(size, *hole);
            STEP(sys::lseek(out, at, SEEK_SET), "seek copy", rel);
            while (at < end) {
                const auto n = sys::sendfile(out, in, &at, static_cast<size_t>(end - at));
                STEP(n, "copy", rel);
                if (*n == 0) {
                    return failure(EIO, "changed while it was copied:", rel);
                }
                copied_ += *n;
            }
        }
        return {};
    }

    const int src_;
    const int dst_;
    struct stat dst_stat_{};
    std::atomic<bool> reflink_{true};
    std::atomic<uint64_t> copied_{0};
    std::atomic<uint64_t> reflinked_{0};

    std::mutex links_mutex_;
    /// The first copied name of each inode with several names.
    std::map<std::pair<dev_t, ino_t>, std::string> links_; // links_mutex_

    std::mutex mutex_; // everything below; taken after links_mutex_
    std::condition_variable changed_;
    std::vector<Task> tasks_;
    /// Tasks queued or running.
    size_t pending_ = 0;
    std::optional<TreeCopyError> failed_;
    /// Every directory, parents before children.
    std::vector<Dir> dirs_;
    /// What make_readable changed, parents before children.
    std::vector<Task> modes_;
    TreeCopyReport report_;
};

} // namespace

std::expected<void, int> remove_tree(const std::string &path) {
    const auto top = sys::stdfs::symlink_metadata(path);
    if (!top) {
        return std::unexpected(top.error());
    }
    std::vector<std::string> dirs;
    if (S_ISDIR(top->st_mode)) {
        dirs.push_back(path);
    }
    while (!dirs.empty()) {
        const std::string dir = std::move(dirs.back());
        dirs.pop_back();
        if (const auto r = sys::fchmodat(AT_FDCWD, dir, 0700, 0); !r) {
            return std::unexpected(r.error().err);
        }
        const auto entries = sys::stdfs::read_dir(dir);
        if (!entries) {
            return std::unexpected(entries.error());
        }
        for (const auto &entry : *entries) {
            if (entry.ok() && S_ISDIR(entry.metadata->st_mode)) {
                dirs.push_back(entry.path);
            }
        }
    }
    return sys::stdfs::remove_dir_all(path);
}

std::expected<TreeCopyReport, TreeCopyError> copy_tree(int src_fd, int dst_fd, unsigned threads) {
    try {
        return Copier(src_fd, dst_fd).run(threads);
    } catch (const std::exception &) { // the standard library's bad_alloc
        return std::unexpected(TreeCopyError{ENOMEM, "copy"});
    }
}

} // namespace ovl
