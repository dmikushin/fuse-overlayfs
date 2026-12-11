// SPDX-License-Identifier: GPL-2.0-or-later
//
// DirectAccess: implements DataSource for direct filesystem access.
// All file opens go through safe_openat (openat2 + RESOLVE_IN_ROOT).

#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <utility>

#include "datasource.hpp"
#include "error.hpp"
#include "sys/fs.hpp"
#include "sys/mod.hpp"
#include "sys/openat2.hpp"

namespace ovl {

// A directory iterator wrapping sys::dir::DirStream lives in direct.cpp: it is
// private to the Rust module, so it is not declared here.

class DirectAccess final : public DataSource {
public:
    // C++: Rust `direct::new()` -> this constructor. Call load_data_source()
    // to initialize the instance.
    DirectAccess();

    /// Override the detected stat override mode (used when xattr_permissions is configured).
    void set_stat_override(StatOverrideMode mode);

    std::expected<void, FsError> load_data_source(std::string_view path) override;
    std::expected<bool, FsError> file_exists(std::string_view path) const override;
    std::expected<sys::Stat, FsError> statat(std::string_view path, int flags,
                                             unsigned mask) const override;
    std::expected<sys::Stat, FsError> fstat(int fd, std::string_view path,
                                            unsigned mask) const override;
    std::expected<std::unique_ptr<DirIterator>, FsError>
    opendir(std::string_view path) const override;
    std::expected<sys::SafeFd, FsError> openat(std::string_view path, int flags,
                                               mode_t mode) const override;
    std::expected<size_t, FsError> listxattr(std::string_view path,
                                             std::span<uint8_t> buf) const override;
    std::expected<size_t, FsError> getxattr(std::string_view path, std::string_view name,
                                            std::span<uint8_t> buf) const override;
    std::expected<std::string, FsError> readlinkat(std::string_view path) const override;
    uint64_t get_nfs_filehandle(std::string_view path) const override;
    int root_fd() const override;
    dev_t st_dev() const override;
    StatOverrideMode stat_override_mode() const override;
    int32_t nfs_filehandles() const override;

private:
    int fd() const noexcept;

    /// Detect NFS file handle support for a given path.
    static std::pair<int32_t, uint32_t> probe_nfs_handles(std::string_view path);

    /// Resolved absolute path to the layer root.
    std::string resolved_path_;
    /// Open file descriptor to the layer root directory.
    std::optional<sys::UniqueFd> fd_;
    /// Device ID of the layer's filesystem.
    dev_t dev_ = 0;
    /// Detected stat override mode for this layer.
    StatOverrideMode stat_override_ = StatOverrideMode::None;
    /// NFS file handle support: -1=error, 0=no, 1=yes.
    int32_t nfs_fh_ = 0;
    /// Pre-allocated file handle buffer for name_to_handle_at.
    uint32_t fh_size_ = 0;
};

} // namespace ovl
