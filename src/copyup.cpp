// SPDX-License-Identifier: GPL-2.0-or-later
//
// Copy-up logic: copies files from lower layers to the upper layer
// so that modifications can be applied.

#include "copyup.hpp"

#include <fcntl.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "datasource.hpp"
#include "error.hpp"
#include "layer.hpp"
#include "node.hpp"
#include "quota.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/openat2.hpp"
#include "sys/xattr.hpp"
#include "whiteout.hpp"
#include "xattr.hpp"

namespace ovl {
namespace {

/// Build a [atime, mtime] timespec pair from a stat result.
std::array<struct timespec, 2> stat_times(const struct stat &st) {
    return {timespec{.tv_sec = st.st_atim.tv_sec, .tv_nsec = st.st_atim.tv_nsec},
            timespec{.tv_sec = st.st_mtim.tv_sec, .tv_nsec = st.st_mtim.tv_nsec}};
}

// C++: Rust tests xattr names with `std::str::from_utf8(s).ok()`, which accepts
// a byte sequence only when it is well-formed UTF-8 (no overlong form, no
// surrogate, nothing above U+10FFFF). The standard library has no such test,
// so it is spelled out here.
bool is_utf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        const auto lead = static_cast<unsigned char>(s[i]);
        if (lead < 0x80) {
            i += 1;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0;
        if ((lead & 0xE0) == 0xC0) {
            len = 2;
            cp = lead & 0x1Fu;
        } else if ((lead & 0xF0) == 0xE0) {
            len = 3;
            cp = lead & 0x0Fu;
        } else if ((lead & 0xF8) == 0xF0) {
            len = 4;
            cp = lead & 0x07u;
        } else {
            return false;
        }
        if (i + len > s.size()) {
            return false;
        }
        for (size_t k = 1; k < len; ++k) {
            const auto next = static_cast<unsigned char>(s[i + k]);
            if ((next & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (next & 0x3Fu);
        }
        const uint32_t minimum = len == 2 ? 0x80u : len == 3 ? 0x800u : 0x10000u;
        if (cp < minimum || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            return false;
        }
        i += len;
    }
    return true;
}

/// Copy xattrs from source fd to destination fd.
std::expected<void, FsError> copy_xattr(int sfd, int dfd) {
    std::vector<uint8_t> list_buf(64 * 1024, 0);
    auto list_len = sys::flistxattr(sfd, std::span<uint8_t>(list_buf));
    if (!list_len) {
        if (list_len.error().err == ENOTSUP || list_len.error().err == ENODATA) {
            return {};
        }
        return std::unexpected(list_len.error());
    }

    // xattr names are null-separated bytes; split on \0 and skip non-UTF8 names
    std::vector<std::string_view> names;
    const std::string_view list(reinterpret_cast<const char *>(list_buf.data()), *list_len);
    size_t start = 0;
    while (start < list.size()) {
        const size_t end = list.find('\0', start);
        const std::string_view name = list.substr(start, end - start);
        if (!name.empty() && is_utf8(name)) {
            names.push_back(name);
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }

    std::vector<uint8_t> value_buf(64 * 1024, 0);
    for (std::string_view name : names) {
        // Skip internal overlay xattrs
        if (name.starts_with(xattr::PRIVILEGED_XATTR_PREFIX) ||
            name.starts_with(xattr::UNPRIVILEGED_XATTR_PREFIX) ||
            name.starts_with(xattr::XATTR_PREFIX)) {
            continue;
        }

        auto vlen = sys::fgetxattr(sfd, name, std::span<uint8_t>(value_buf));
        if (!vlen) {
            if (vlen.error().err == ENODATA) {
                continue;
            }
            return std::unexpected(vlen.error());
        }

        auto set = sys::fsetxattr(dfd, name, std::span<const uint8_t>(value_buf.data(), *vlen), 0);
        if (!set) {
            if (set.error().err == EPERM || set.error().err == ENOTSUP) {
                continue;
            }
            return std::unexpected(set.error());
        }
    }

    return {};
}

/// Record the lower path `origin` a node was copied up from.
std::expected<void, FsError> set_fd_origin(int fd, std::string_view origin) {
    std::string value(origin);
    value.push_back('\0');
    auto set = sys::fsetxattr(fd, xattr::ORIGIN_XATTR, value, 0);
    if (set) {
        return {};
    }
    if (set.error().err == ENOTSUP) {
        return {};
    }
    return std::unexpected(set.error());
}

/// Copy data from source fd to destination fd using FICLONE → sendfile → read/write fallback.
std::expected<void, FsError> copy_data(int sfd, int dfd, int64_t size) {
    // Try FICLONE first
    if (sys::ficlone(dfd, sfd)) {
        return {};
    }

    // Try sendfile
    int64_t copied = 0;
    while (copied < size) {
        // C++: `(size - copied) as usize` is already below usize::MAX.
        const size_t tocopy = static_cast<size_t>(size - copied);
        auto n = sys::sendfile(dfd, sfd, nullptr, tocopy);
        if (!n) {
            if (n.error().err == EINTR) {
                continue;
            }
            break; // fall through to read/write
        }
        if (*n == 0) {
            return {}; // EOF
        }
        copied += static_cast<int64_t>(*n);
    }

    if (copied >= size) {
        return {};
    }

    // Read/write fallback
    constexpr size_t buf_size = 1 << 20; // 1 MB
    std::vector<uint8_t> buf(buf_size, 0);
    while (true) {
        auto nread = sys::read(sfd, std::span<uint8_t>(buf));
        if (!nread) {
            return std::unexpected(nread.error());
        }
        if (*nread == 0) {
            break;
        }
        size_t written = 0;
        while (written < *nread) {
            auto n =
                sys::write(dfd, std::span<const uint8_t>(buf.data() + written, *nread - written));
            if (!n) {
                return std::unexpected(n.error());
            }
            written += *n;
        }
    }

    return {};
}

} // namespace

/// Create parent directories on the upper layer for a node that needs copy-up.
/// Recursively walks up the parent chain.
std::expected<void, FsError> create_node_directory(const std::vector<OvlLayer> &layers,
                                                   NodeArena &nodes, NodeId node_id, int workdir_fd,
                                                   uint64_t &wd_counter) {
    const OvlNode *node = nodes.get(node_id);
    if (node == nullptr) {
        return std::unexpected(FsError(ENOENT));
    }
    if (layers.empty()) {
        return std::unexpected(FsError(EROFS));
    }
    const OvlLayer &upper_ref = layers.front();
    if (node->layer_idx == 0 && !upper_ref.low) {
        return {};
    }

    // Recursively ensure parent is on upper first
    if (node->parent.has_value()) {
        const NodeId parent_id = *node->parent;
        const OvlNode *parent = nodes.get(parent_id);
        const size_t parent_layer = parent != nullptr ? parent->layer_idx : 0;
        if (parent_layer != 0 || upper_ref.low) {
            auto r = create_node_directory(layers, nodes, parent_id, workdir_fd, wd_counter);
            if (!r) {
                return r;
            }
        }
    }

    // Re-borrow after recursive call (arena may have been modified)
    const std::string path = compute_path(nodes, node_id);
    node = nodes.get(node_id);
    if (node == nullptr) {
        return std::unexpected(FsError(ENOENT));
    }
    const size_t layer_idx = node->layer_idx;
    const std::optional<NodeId> parent_id = node->parent;
    const std::string node_name = node->name;

    if (layer_idx >= layers.size()) {
        return std::unexpected(FsError(ENOENT));
    }
    const OvlLayer &layer = layers[layer_idx];
    const OvlLayer &upper = layers.front();
    const int upper_fd = upper.ds->root_fd();

    // Open and stat source directory
    auto sfd = layer.ds->openat(path, O_RDONLY | O_NONBLOCK, 0755);
    if (!sfd) {
        return std::unexpected(sfd.error());
    }
    auto st = sys::fstat(sfd->as_raw_fd());
    if (!st) {
        return std::unexpected(st.error());
    }
    const std::array<struct timespec, 2> times = stat_times(*st);

    // Create temp dir in workdir
    const StatOverrideMode stat_override_mode = upper.stat_override_mode();
    const uint32_t backing_mode =
        stat_override_mode != StatOverrideMode::None ? st->st_mode | 0755u : st->st_mode;
    // Create the directory accessible by its owner, so that the xattrs below
    // can be written and the directory can be renamed (which updates its
    // ".." entry) also without CAP_FOWNER and CAP_DAC_OVERRIDE.  The final
    // mode is applied once the directory is in place.
    auto claimed = claim_wd_name<void>(wd_counter, [&](std::string_view c) {
        return sys::mkdirat(workdir_fd, c, backing_mode | 0700u);
    });
    if (!claimed) {
        return std::unexpected(claimed.error());
    }
    const std::string wd_name = claimed->name;
    const std::string c_wd_name = claimed->c_name;

    // Open the new dir to set ownership/xattrs/timestamps
    auto dfd = sys::safe_openat(workdir_fd, wd_name, O_RDONLY, 0);
    if (!dfd) {
        return std::unexpected(dfd.error());
    }

    if (stat_override_mode != StatOverrideMode::None) {
        std::string_view xattr_name;
        switch (stat_override_mode) {
        case StatOverrideMode::User:
            [[fallthrough]];
        case StatOverrideMode::Containers:
            xattr_name = XATTR_OVERRIDE_CONTAINERS_STAT;
            break;
        case StatOverrideMode::Privileged:
            xattr_name = XATTR_PRIVILEGED_OVERRIDE_STAT;
            break;
        case StatOverrideMode::None:
            // unreachable!()
            break;
        }
        const std::string override_val =
            std::format("{}:{}:{:o}", st->st_uid, st->st_gid, st->st_mode & 07777u);
        (void)sys::fsetxattr(dfd->as_raw_fd(), xattr_name, override_val, 0);
    } else {
        (void)sys::fchown(dfd->as_raw_fd(), st->st_uid, st->st_gid);
    }
    (void)sys::futimens(dfd->as_raw_fd(), times);

    // Copy xattrs from source to new dir
    (void)copy_xattr(sfd->as_raw_fd(), dfd->as_raw_fd());

    // Store the lower path before publishing the copied-up directory, so
    // that its inode number is preserved after the node is reloaded.
    // A failure leaves the node on the lower layer.
    if (auto origin = set_fd_origin(dfd->as_raw_fd(), path); !origin) {
        (void)sys::unlinkat(workdir_fd, c_wd_name, AT_REMOVEDIR);
        return std::unexpected(origin.error());
    }

    // Safely resolve destination parent for rename
    auto dst = sys::open_parent_safe_cstr(upper_fd, path);
    if (!dst) {
        return std::unexpected(dst.error());
    }
    [[maybe_unused]] auto &[dst_guard, dst_dirfd, c_dst_name] = *dst;
    if (auto renamed = sys::renameat(workdir_fd, c_wd_name, dst_dirfd, c_dst_name); !renamed) {
        const int err = renamed.error().err;
        if (err == EEXIST || err == ENOTEMPTY) {
            // Directory already exists, use RENAME_EXCHANGE
            // C++: the constant copyup.rs declares locally is the macro of the
            // same name in <fcntl.h>, with the same value 2.
            if (auto exchanged =
                    sys::renameat2(workdir_fd, c_wd_name, dst_dirfd, c_dst_name, RENAME_EXCHANGE)) {
                (void)sys::unlinkat(workdir_fd, c_wd_name, AT_REMOVEDIR);
            } else {
                (void)sys::unlinkat(workdir_fd, c_wd_name, AT_REMOVEDIR);
                return std::unexpected(exchanged.error());
            }
        } else if (err == ENOTDIR) {
            // Non-dir in the way, remove it and retry
            (void)sys::unlinkat(dst_dirfd, c_dst_name, 0);
            if (auto retried = sys::renameat(workdir_fd, c_wd_name, dst_dirfd, c_dst_name);
                !retried) {
                (void)sys::unlinkat(workdir_fd, c_wd_name, AT_REMOVEDIR);
                return std::unexpected(retried.error());
            }
        } else {
            (void)sys::unlinkat(workdir_fd, c_wd_name, AT_REMOVEDIR);
            return std::unexpected(renamed.error());
        }
    }

    if (auto chmod = sys::fchmod(dfd->as_raw_fd(), backing_mode & 07777u); !chmod) {
        return std::unexpected(chmod.error());
    }

    // Mark node as on upper layer
    if (OvlNode *n = nodes.get_mut(node_id); n != nullptr) {
        n->layer_idx = 0;
    }

    // Delete whiteout for this directory if one exists
    if (parent_id.has_value()) {
        const std::string parent_path = compute_path(nodes, *parent_id);
        (void)whiteout::delete_whiteout(upper_fd, std::nullopt, parent_path, node_name);
    }

    return {};
}

/// Copy a file from a lower layer to the upper layer.
/// After this call, node's layer_idx will be 0 (upper).
///
/// With `sync`, a regular file's data is flushed with fsync(2) before it is renamed
/// into place, like kernel overlayfs's default `fsync=auto`: otherwise a crash can
/// leave an empty or partial upper file that hides the intact lower one.
std::expected<void, FsError> copyup(const std::vector<OvlLayer> &layers, NodeArena &nodes,
                                    NodeId node_id, int workdir_fd, uint64_t &wd_counter,
                                    bool sync) {
    if (layers.empty()) {
        return std::unexpected(FsError(EROFS));
    }
    const OvlLayer &upper = layers.front();
    if (upper.low) {
        return std::unexpected(FsError(EROFS));
    }

    const int upper_fd = upper.ds->root_fd();

    const std::string path = compute_path(nodes, node_id);
    const OvlNode *node = nodes.get(node_id);
    if (node == nullptr) {
        return std::unexpected(FsError(ENOENT));
    }
    const size_t layer_idx = node->layer_idx;
    const std::optional<NodeId> parent_id = node->parent;

    if (layer_idx >= layers.size()) {
        return std::unexpected(FsError(ENOENT));
    }
    const OvlLayer &src_layer = layers[layer_idx];

    // Stat the source
    auto st = src_layer.ds->statat(path, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS);
    if (!st) {
        return std::unexpected(st.error());
    }

    // Ensure parent directory exists on upper
    if (parent_id.has_value()) {
        auto r = create_node_directory(layers, nodes, *parent_id, workdir_fd, wd_counter);
        if (!r) {
            return r;
        }
    }

    const uint32_t mode = st->st_mode;
    const uint32_t file_type = mode & S_IFMT;

    // Directory copy-up
    if (file_type == S_IFDIR) {
        return create_node_directory(layers, nodes, node_id, workdir_fd, wd_counter);
    }

    // Symlink copy-up: create in workdir, then rename to upper
    if (file_type == S_IFLNK) {
        auto target = src_layer.ds->readlinkat(path);
        if (!target) {
            return std::unexpected(target.error());
        }
        auto c_target = cstr_bytes(*target);
        if (!c_target) {
            return std::unexpected(c_target.error());
        }
        auto claimed = claim_wd_name<void>(wd_counter, [&](std::string_view c) {
            return sys::symlinkat(*c_target, workdir_fd, c);
        });
        if (!claimed) {
            return std::unexpected(claimed.error());
        }
        const std::string c_wd_name = claimed->c_name;
        (void)sys::fchownat(workdir_fd, c_wd_name, st->st_uid, st->st_gid, AT_SYMLINK_NOFOLLOW);

        auto dst = sys::open_parent_safe_cstr(upper_fd, path);
        if (!dst) {
            return std::unexpected(dst.error());
        }
        [[maybe_unused]] auto &[dst_guard, dst_dirfd, c_dst_name] = *dst;
        if (auto renamed = sys::renameat(workdir_fd, c_wd_name, dst_dirfd, c_dst_name); !renamed) {
            (void)sys::unlinkat(workdir_fd, c_wd_name, 0);
            return std::unexpected(renamed.error());
        }
        if (OvlNode *n = nodes.get_mut(node_id); n != nullptr) {
            n->layer_idx = 0;
        }
        return {};
    }

    // Special file copy-up (devices, FIFOs, sockets): create in workdir, then rename to upper
    if (file_type == S_IFCHR || file_type == S_IFBLK || file_type == S_IFIFO ||
        file_type == S_IFSOCK) {
        auto claimed = claim_wd_name<void>(wd_counter, [&](std::string_view c) {
            return sys::mknodat(workdir_fd, c, mode, st->st_rdev);
        });
        if (!claimed) {
            return std::unexpected(claimed.error());
        }
        const std::string wd_name = claimed->name;
        const std::string c_wd_name = claimed->c_name;
        (void)sys::fchownat(workdir_fd, c_wd_name, st->st_uid, st->st_gid, AT_SYMLINK_NOFOLLOW);

        // Copy xattrs to the workdir node before rename
        if (auto wd_fd =
                sys::safe_openat(workdir_fd, wd_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0)) {
            auto sfd = src_layer.ds->openat(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
            if (sfd) {
                (void)copy_xattr(sfd->as_raw_fd(), wd_fd->as_raw_fd());
            }
        }

        auto dst = sys::open_parent_safe_cstr(upper_fd, path);
        if (!dst) {
            return std::unexpected(dst.error());
        }
        [[maybe_unused]] auto &[dst_guard, dst_dirfd, c_dst_name] = *dst;
        if (auto renamed = sys::renameat(workdir_fd, c_wd_name, dst_dirfd, c_dst_name); !renamed) {
            (void)sys::unlinkat(workdir_fd, c_wd_name, 0);
            return std::unexpected(renamed.error());
        }
        if (OvlNode *n = nodes.get_mut(node_id); n != nullptr) {
            n->layer_idx = 0;
        }
        return {};
    }

    // Regular file copy-up
    // Open source
    auto sfd = src_layer.ds->openat(path, O_RDONLY | O_NOFOLLOW, 0);
    if (!sfd) {
        return std::unexpected(sfd.error());
    }

    // The copy is upper data: refuse it before anything is created when it
    // would exceed max_upper_bytes (see quota.rs).
    auto reserved = quota::reserve(quota::allocated(*st) + quota::INODE_COST);
    if (!reserved) {
        return std::unexpected(FsError(reserved.error()));
    }
    quota::Ticket ticket = std::move(*reserved);

    // Create temp file in workdir
    auto claimed = claim_wd_name<sys::SafeFd>(wd_counter, [&](std::string_view c) {
        return sys::safe_openat(workdir_fd, c, O_CREAT | O_EXCL | O_WRONLY, mode | 0200u);
    });
    if (!claimed) {
        return std::unexpected(claimed.error());
    }
    const std::string c_wd_name = claimed->c_name;
    sys::SafeFd &dfd = claimed->value;

    // Set ownership
    (void)sys::fchown(dfd.as_raw_fd(), st->st_uid, st->st_gid);

    // Copy data
    const int64_t size = static_cast<int64_t>(st->st_size);
    // Rust returns here with `?` and leaves the workdir entry in place; the
    // unlink of the claimed name belongs to the fsync and rename failures only.
    if (auto written = copy_data(sfd->as_raw_fd(), dfd.as_raw_fd(), size); !written) {
        return std::unexpected(written.error());
    }
    uint64_t copied = 0;
    if (auto dst_st = sys::fstat(dfd.as_raw_fd())) {
        copied = quota::allocated(*dst_st);
    }
    quota::settle(std::move(ticket), copied + quota::INODE_COST);

    // Set timestamps
    (void)sys::futimens(dfd.as_raw_fd(), stat_times(*st));

    // Copy xattrs
    (void)copy_xattr(sfd->as_raw_fd(), dfd.as_raw_fd());

    // Restore original mode (file was created with mode | 0o200 for writing)
    (void)sys::fchmod(dfd.as_raw_fd(), mode);

    // Make the copy durable before it becomes visible (see `sync` above)
    if (sync) {
        if (auto flushed = sys::fsync(dfd.as_raw_fd()); !flushed) {
            (void)sys::unlinkat(workdir_fd, c_wd_name, 0);
            return std::unexpected(flushed.error());
        }
    }

    // Move to final location, safely resolve destination parent
    auto dst = sys::open_parent_safe_cstr(upper_fd, path);
    if (!dst) {
        return std::unexpected(dst.error());
    }
    [[maybe_unused]] auto &[dst_guard, dst_dirfd, c_dst_name] = *dst;
    if (auto renamed = sys::renameat(workdir_fd, c_wd_name, dst_dirfd, c_dst_name); !renamed) {
        (void)sys::unlinkat(workdir_fd, c_wd_name, 0);
        return std::unexpected(renamed.error());
    }

    // Delete any whiteout for this file
    const size_t slash = path.rfind('/');
    const std::string_view basename = slash == std::string::npos
                                          ? std::string_view(path)
                                          : std::string_view(path).substr(slash + 1);
    std::string wh_bytes = ".wh.";
    wh_bytes.append(basename);
    if (auto wh_name = cstr_bytes(wh_bytes)) {
        (void)sys::unlinkat(dst_dirfd, *wh_name, 0);
    }

    if (OvlNode *n = nodes.get_mut(node_id); n != nullptr) {
        n->layer_idx = 0;
    }
    return {};
}

} // namespace ovl
