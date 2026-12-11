// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser mnt/fuse_pure.rs: mounting without libfuse -- through the
// setuid fusermount3 helper when the process is unprivileged, and through
// mount(2) directly when it is root. The port is built without the `libfuse`
// feature, exactly as the Rust oracle was, so fuse_pure is the only mount
// implementation (mnt/fuse2.rs and mnt/fuse3.rs are libfuse paths and are not
// translated).
//
// The /dev/fuse descriptor travels back from fusermount3 over a socketpair
// (_FUSE_COMMFD, SCM_RIGHTS); see src/sys/mount.hpp for the raw syscalls.

#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fuse/fuse.hpp"
#include "sys/mod.hpp"

namespace ovl::fuse {

// fuser: dev_fuse.rs, owned by the session agent (src/fuse/dev_fuse.hpp).
class DevFuse;

} // namespace ovl::fuse

namespace ovl::fuse::mnt {

// fuser: pub(crate) struct MountImpl (fuse_pure.rs 52-57)
class MountImpl {
public:
    // fuser: MountImpl::new (fuse_pure.rs 58-75). Canonicalizes the mount
    // point, mounts it, and hands back the /dev/fuse descriptor together with
    // the handle that unmounts it.
    static std::expected<std::pair<std::shared_ptr<DevFuse>, MountImpl>, std::string>
    new_(std::string_view mountpoint, const std::vector<MountOption> &options, SessionACL acl);

    // fuser: MountImpl::umount_impl (fuse_pure.rs 77-101): nothing when the
    // kernel already ended the mount; drop the auto-unmount socket when there
    // is one (fusermount3 is then the one that unmounts); otherwise umount(2),
    // and for a non-root process let "fusermount3 -u" do it.
    std::expected<void, std::string> umount_impl();

    MountImpl(MountImpl &&) noexcept = default;
    MountImpl &operator=(MountImpl &&) noexcept = default;
    MountImpl(const MountImpl &) = delete;
    MountImpl &operator=(const MountImpl &) = delete;

private:
    MountImpl(std::string mountpoint, std::optional<sys::UniqueFd> auto_unmount_socket,
              std::shared_ptr<DevFuse> fuse_device);

    // CString in Rust: the canonical mount point, handed to umount(2) and to
    // fusermount3.
    std::string mountpoint_;
    // Option<UnixStream>: the socket fusermount3 keeps open while mounted with
    // auto_unmount; closing it is the unmount.
    std::optional<sys::UniqueFd> auto_unmount_socket_;
    std::shared_ptr<DevFuse> fuse_device_;
};

} // namespace ovl::fuse::mnt
