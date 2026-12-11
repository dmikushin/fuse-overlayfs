// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser mnt/mod.rs: the Mount handle a session owns for its lifetime.
// fence: the only MountImpl variant that exists in this port is the pure one
// (mnt/fuse_pure.rs), because the port, like the Rust oracle, has no `libfuse`
// feature; MountImpl::Fuse2/Fuse3 and the macos-no-mount variant are libfuse
// and macOS paths and are not translated.
//
// The error type is std::expected<T, std::string> holding the text Rust's
// io::Error Display prints: either "<strerror> (os error N)" for an errno
// (ovl::io_error_display) or a message fusermount3 or mount(2) produced. That
// is the convention fuse.hpp documents for io::Error ("{}", e ->
// ovl::io_error_display) and the one Session::new uses; an errno alone cannot
// carry fusermount3's stderr, which is the visible text of "mount failed: {}"
// in main.rs 276.

#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fuse/fuse.hpp"

namespace ovl::fuse {

class DevFuse;

} // namespace ovl::fuse

namespace ovl::fuse::mnt {

// fuser: pub(crate) struct MountImpl, in fuse_pure.hpp. Only pointed to here:
// including fuse_pure.hpp from this header closes an include cycle through
// fuse.hpp (fuse.hpp -> session.hpp -> mount.hpp), and when fuse_pure.hpp is
// already being read its guard leaves MountImpl undeclared. A std::unique_ptr
// member needs the complete type only where Mount's special members are
// defined, and those are out of line in mount.cpp.
class MountImpl;

// fuser: pub(crate) struct Mount (mod.rs 92-96)
class Mount {
public:
    // fuser: Mount::new (mod.rs 99-144). The descriptor is the shared
    // /dev/fuse handle both the session and this Mount keep alive.
    static std::expected<std::pair<std::shared_ptr<DevFuse>, Mount>, std::string>
    new_(std::string_view mountpoint, const std::vector<MountOption> &options, SessionACL acl);

    // fuser: Mount::umount(mut self) (mod.rs 146-155): logs "Unmounting
    // <point>" at info and unmounts. The Mount is spent afterwards; an error
    // is returned, not logged.
    std::expected<void, std::string> umount();

    // fuser: impl Drop for Mount (mod.rs 157-166): unmount, and a failure is
    // only a warning -- "This is not necessarily an error: may happen if a
    // user called 'umount'."
    ~Mount();

    // C++: Rust's moves leave nothing behind, but std::optional keeps the
    // moved-from object engaged with a moved-from MountImpl (a null
    // fuse_device_), and the destructor would then unmount it. These moves
    // empty the source, so a moved-from Mount behaves as the Rust one does.
    Mount(Mount &&other) noexcept;
    Mount &operator=(Mount &&other) noexcept;
    Mount(const Mount &) = delete;
    Mount &operator=(const Mount &) = delete;

private:
    Mount() = default;

    std::expected<void, std::string> umount_impl();

    // fuser: mount_impl: Option<MountImpl>. Empty once unmounted, which is what
    // makes the destructor a no-op after an explicit umount. C++: a
    // std::unique_ptr because MountImpl is incomplete here (see above); the
    // Rust field is an inline Option<MountImpl>.
    std::unique_ptr<MountImpl> mount_impl_;
    std::string mount_point_;
};

// fuser: libc_umount (mod.rs 168-191): umount(2), on Linux without flags. The
// errno is returned because the caller compares it against EPERM.
std::expected<void, int> libc_umount(std::string_view mountpoint);

// fuser: is_mounted (mod.rs 193-223): whether the kernel still has this
// connection mounted. Warning: this is also true for a filesystem that was
// detached (lazy unmounted) and not yet destroyed by the kernel.
bool is_mounted(const DevFuse &fuse_device);

} // namespace ovl::fuse::mnt
