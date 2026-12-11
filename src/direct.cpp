// SPDX-License-Identifier: GPL-2.0-or-later
//
// DirectAccess: implements DataSource for direct filesystem access.
// All file opens go through safe_openat (openat2 + RESOLVE_IN_ROOT).

#include "direct.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "datasource.hpp"
#include "error.hpp"
#include "log.hpp"
#include "util.hpp"
#include "sys/dir.hpp"
#include "sys/fs.hpp"
#include "sys/handle.hpp"
#include "sys/openat2.hpp"
#include "sys/statx.hpp"
#include "sys/xattr.hpp"

namespace ovl {
namespace {

/// A directory iterator wrapping sys::DirStream.
class DirectDirIterator final : public DirIterator {
public:
    explicit DirectDirIterator(sys::DirStream stream) : stream_(std::move(stream)) {}

    std::optional<SourceDirEntry> next_entry() override {
        std::optional<sys::RawDirEntry> raw = stream_.next_entry();
        if (!raw) {
            return std::nullopt;
        }
        SourceDirEntry entry;
        entry.name = std::move(raw->name);
        entry.ino = raw->ino;
        entry.dtype = raw->dtype;
        return entry;
    }

private:
    sys::DirStream stream_;
};

} // namespace

DirectAccess::DirectAccess() = default;

int DirectAccess::fd() const noexcept { return fd_.has_value() ? fd_->as_raw_fd() : -1; }

/// Detect NFS file handle support for a given path.
std::pair<int32_t, uint32_t> DirectAccess::probe_nfs_handles(std::string_view path) {
    auto fh = sys::name_to_handle_at(AT_FDCWD, path, 0);
    if (fh) {
        return {1, fh->handle_bytes};
    }
    if (fh.error().err == ENOTSUP) {
        return {0, 0};
    }
    return {-1, 0};
}

std::expected<void, FsError> DirectAccess::load_data_source(std::string_view path) {
    auto c_path = cstr(path);
    if (!c_path) {
        return std::unexpected(c_path.error());
    }
    auto resolved_bytes = sys::realpath(*c_path);
    if (!resolved_bytes) {
        LOG_WARN("cannot resolve path {}", path);
        return std::unexpected(resolved_bytes.error());
    }
    // C++: sys::realpath returns raw bytes, while Rust's realpath() already made
    // the String with to_string_lossy(); that lossy value is what both
    // probe_nfs_handles() and resolved_path see, so it is made here.
    const std::string resolved = from_utf8_lossy(*resolved_bytes);

    auto opened = sys::open_trusted(path, O_DIRECTORY, 0);
    if (!opened) {
        return std::unexpected(opened.error());
    }
    sys::UniqueFd fd = std::move(*opened);

    auto st = sys::fstat(fd.as_raw_fd());
    if (!st) {
        return std::unexpected(st.error());
    }

    const auto [nfs_fh, fh_size] = probe_nfs_handles(resolved);

    std::string tmp(64, '\0');
    // C++: sys::xattr reads the value into a uint8_t buffer; tmp is the 64-byte
    // scratch of the Rust code and only its address matters here.
    std::span<uint8_t> tmp_buf(reinterpret_cast<uint8_t *>(tmp.data()), tmp.size());
    StatOverrideMode stat_override = StatOverrideMode::None;
    if (sys::fgetxattr(fd.as_raw_fd(), XATTR_PRIVILEGED_OVERRIDE_STAT, tmp_buf)) {
        stat_override = StatOverrideMode::Privileged;
    } else if (sys::fgetxattr(fd.as_raw_fd(), XATTR_OVERRIDE_CONTAINERS_STAT, tmp_buf)) {
        stat_override = StatOverrideMode::Containers;
    } else if (sys::fgetxattr(fd.as_raw_fd(), XATTR_OVERRIDE_STAT, tmp_buf)) {
        stat_override = StatOverrideMode::User;
    } else {
        stat_override = StatOverrideMode::None;
    }

    resolved_path_ = resolved;
    fd_ = std::move(fd);
    dev_ = static_cast<dev_t>(st->st_dev);
    stat_override_ = stat_override;
    nfs_fh_ = nfs_fh;
    fh_size_ = fh_size;

    return {};
}

std::expected<bool, FsError> DirectAccess::file_exists(std::string_view path) const {
    // Open parent safely for multi-component paths
    auto parent = sys::open_parent_safe(fd(), path);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    auto &[parent_fd, basename] = *parent;
    const int dirfd = parent_fd.has_value() ? parent_fd->as_raw_fd() : fd();
    return sys::file_exists_at(dirfd, basename);
}

std::expected<sys::Stat, FsError> DirectAccess::statat(std::string_view path, int flags,
                                                       unsigned mask) const {
    // Open parent safely to prevent symlink traversal in intermediate components
    auto parent = sys::open_parent_safe(fd(), path);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    auto &[parent_fd, basename] = *parent;
    const int dirfd = parent_fd.has_value() ? parent_fd->as_raw_fd() : fd();
    auto c_name = cstr_bytes(basename);
    if (!c_name) {
        return std::unexpected(c_name.error());
    }

    auto stx = sys::statx(dirfd, *c_name, AT_STATX_DONT_SYNC | flags, mask);
    if (stx) {
        return sys::statx_to_stat(*stx);
    }
    const int err = stx.error().err;
    if (err != ENOSYS && err != EINVAL) {
        return std::unexpected(stx.error());
    }
    // Fall through to fstatat
    return sys::fstatat(dirfd, *c_name, flags);
}

std::expected<sys::Stat, FsError> DirectAccess::fstat(int fd, std::string_view /*path*/,
                                                      unsigned mask) const {
    const std::string empty;

    auto stx = sys::statx(fd, empty, AT_STATX_DONT_SYNC | AT_EMPTY_PATH, mask);
    if (stx) {
        return sys::statx_to_stat(*stx);
    }
    const int err = stx.error().err;
    if (err != ENOSYS && err != EINVAL) {
        return std::unexpected(stx.error());
    }
    // Fall through to fstat
    return sys::fstat(fd);
}

std::expected<std::unique_ptr<DirIterator>, FsError>
DirectAccess::opendir(std::string_view path) const {
    auto safe_fd = sys::safe_openat(fd(), path, O_DIRECTORY | O_NOFOLLOW, 0);
    if (!safe_fd) {
        return std::unexpected(safe_fd.error());
    }
    auto stream = sys::DirStream::from_fd(safe_fd->into_owned());
    if (!stream) {
        return std::unexpected(stream.error());
    }
    return std::unique_ptr<DirIterator>(new DirectDirIterator(std::move(*stream)));
}

std::expected<sys::SafeFd, FsError> DirectAccess::openat(std::string_view path, int flags,
                                                         mode_t mode) const {
    return sys::safe_openat(fd(), path, flags, mode);
}

std::expected<size_t, FsError> DirectAccess::listxattr(std::string_view path,
                                                       std::span<uint8_t> buf) const {
    // Open parent safely then use /proc/self/fd/<parent_fd>/<basename>
    auto parent = sys::open_parent_safe(fd(), path);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    auto &[parent_fd, basename] = *parent;
    const int dirfd = parent_fd.has_value() ? parent_fd->as_raw_fd() : fd();
    const std::string full_path = sys::proc_fd_path(dirfd, basename);
    return sys::llistxattr(full_path, buf);
}

std::expected<size_t, FsError> DirectAccess::getxattr(std::string_view path, std::string_view name,
                                                      std::span<uint8_t> buf) const {
    auto parent = sys::open_parent_safe(fd(), path);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    auto &[parent_fd, basename] = *parent;
    const int dirfd = parent_fd.has_value() ? parent_fd->as_raw_fd() : fd();
    const std::string full_path = sys::proc_fd_path(dirfd, basename);
    return sys::lgetxattr(full_path, name, buf);
}

std::expected<std::string, FsError> DirectAccess::readlinkat(std::string_view path) const {
    auto parent = sys::open_parent_safe(fd(), path);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    auto &[parent_fd, basename] = *parent;
    const int dirfd = parent_fd.has_value() ? parent_fd->as_raw_fd() : fd();
    auto c_name = cstr_bytes(basename);
    if (!c_name) {
        return std::unexpected(c_name.error());
    }
    return sys::readlinkat(dirfd, *c_name);
}

uint64_t DirectAccess::get_nfs_filehandle(std::string_view path) const {
    if (nfs_fh_ != 1 || fh_size_ == 0) {
        return 0;
    }
    // Open parent safely for multi-component paths
    auto parent = sys::open_parent_safe(fd(), path);
    if (!parent) {
        return 0;
    }
    auto &[parent_fd, basename] = *parent;
    const int dirfd = parent_fd.has_value() ? parent_fd->as_raw_fd() : fd();
    auto fh = sys::name_to_handle_at(dirfd, basename, 0);
    if (!fh) {
        return 0;
    }
    return sys::fnv1a_hash(fh->handle);
}

int DirectAccess::root_fd() const { return fd(); }

dev_t DirectAccess::st_dev() const { return dev_; }

StatOverrideMode DirectAccess::stat_override_mode() const { return stat_override_; }

int32_t DirectAccess::nfs_filehandles() const { return nfs_fh_; }

/// Override the detected stat override mode (used when xattr_permissions is configured).
void DirectAccess::set_stat_override(StatOverrideMode mode) { stat_override_ = mode; }

} // namespace ovl
