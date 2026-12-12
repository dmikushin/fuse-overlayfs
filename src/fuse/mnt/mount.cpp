// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser mnt/mod.rs; see mount.hpp for the surface and the error type.

#include "fuse/mnt/mount.hpp"

#include <poll.h>

#include <cerrno>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "fuse/dev_fuse.hpp"
#include "fuse/mnt/fuse_pure.hpp"
#include "fuse/mnt/mount_options.hpp"
#include "log.hpp"
#include "sys/mount.hpp"
#include "util.hpp"

namespace ovl::fuse::mnt {

// fuser: Mount::new (mod.rs 99-144). The Rust code matches on the configured
// implementation; the port has one, fuse_pure.
std::expected<std::pair<std::shared_ptr<DevFuse>, Mount>, std::string>
Mount::new_(std::string_view mountpoint, const std::vector<MountOption> &options, SessionACL acl) {
    auto mounted = MountImpl::new_(mountpoint, options, acl);
    if (!mounted.has_value()) {
        return std::unexpected(mounted.error());
    }
    Mount mount;
    mount.mount_impl_ = std::make_unique<MountImpl>(std::move(mounted->second));
    mount.mount_point_ = std::string(mountpoint);
    return std::make_pair(std::move(mounted->first), std::move(mount));
}

Mount::Mount(Mount &&other) noexcept
    : mount_impl_(std::move(other.mount_impl_)), mount_point_(std::move(other.mount_point_)) {
    other.mount_impl_.reset();
}

// A live mount is given up before another one is taken over, with the Drop
// rule (a failure is a warning). noexcept: the unmount builds its error text
// (a std::string) and logs it, and one of those failing with memory exhausted
// would be std::terminate from a move assignment.
Mount &Mount::operator=(Mount &&other) noexcept {
    if (this == &other) {
        return *this;
    }
    if (mount_impl_ != nullptr) {
        try {
            if (auto result = mount_impl_->umount_impl(); !result.has_value()) {
                LOG_WARN("Unmount failed: {}", result.error());
            }
        } catch (...) {
            // The mount is dropped without its warning: nothing here can
            // report it any more (the logger degrades, the error string does
            // not exist).
        }
    }
    mount_impl_ = std::move(other.mount_impl_);
    other.mount_impl_.reset();
    mount_point_ = std::move(other.mount_point_);
    return *this;
}

// fuser: Mount::umount(mut self) (mod.rs 146-155).
std::expected<void, std::string> Mount::umount() {
    if (mount_impl_ == nullptr) {
        return {};
    }
    LOG_INFO("Unmounting {}", from_utf8_lossy(mount_point_));
    return umount_impl();
}

std::expected<void, std::string> Mount::umount_impl() {
    if (mount_impl_ == nullptr) {
        return {};
    }
    std::expected<void, std::string> result = mount_impl_->umount_impl();
    mount_impl_.reset();
    return result;
}

// fuser: impl Drop for Mount (mod.rs 157-166). "This is not necessarily an
// error: may happen if a user called 'umount'."
Mount::~Mount() {
    if (mount_impl_ == nullptr) {
        return;
    }
    // A destructor is noexcept: the unmount's own error text and the warning
    // that carries it allocate, and during an allocation failure those are
    // exactly what is not available. The mount is still given up; only the
    // warning is lost.
    try {
        if (auto result = mount_impl_->umount_impl(); !result.has_value()) {
            LOG_WARN("Unmount failed: {}", result.error());
        }
    } catch (...) {
    }
    mount_impl_.reset();
}

// fuser: libc_umount (mod.rs 168-191): nix::mount::umount, i.e. umount(2).
std::expected<void, int> libc_umount(std::string_view mountpoint) {
    return sys::umount(mountpoint);
}

// fuser: is_mounted (mod.rs 193-223). The poll has no events of interest; the
// kernel reports a live connection through POLLERR on /dev/fuse, and a
// descriptor that is ready for nothing at all is still mounted.
bool is_mounted(const DevFuse &fuse_device) {
    while (true) {
        auto result = sys::poll_zero(fuse_device.as_raw_fd(), 0);
        if (!result.has_value()) {
            if (result.error() == EINTR) {
                continue;
            }
            // C++: fuser panics here ("Poll failed with error {err}"), which
            // AGENTS.md forbids in product code. The mount is then treated as
            // live, so the unmount below still runs; the error is logged with
            // the same text the panic would have carried.
            LOG_ERROR("Poll failed with error {}", io_error_display(result.error()));
            return true;
        }
        if (result->ready == 0) {
            return true;
        }
        // poll on one descriptor cannot report more than one ready descriptor.
        return (result->revents & POLLERR) != 0;
    }
}

} // namespace ovl::fuse::mnt
