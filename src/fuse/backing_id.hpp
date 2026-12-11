// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 passthrough.rs.
//
// C++ deviation: the file is named backing_id.hpp, not passthrough.hpp,
// because until phase 3 deletes it the libfuse3 adapter (src/fuse/fuse.cpp in
// the old trees) also defines a class BackingId in this namespace; a distinct
// file name keeps the two apart while both exist, and nothing includes the old
// adapter's header anymore (dispatch's fuse.hpp is the one that pulls this
// one in).
//
// "A reference to a previously opened fd intended to be used for passthrough"
// (the FUSE passthrough feature of Linux 6.9+): created by FUSE_DEV_IOC_BACKING_OPEN
// on the session's /dev/fuse, sent to the kernel in fuse_open_out.backing_id,
// and closed by FUSE_DEV_IOC_BACKING_CLOSE when the last reference drops.
//
// C++: the Arc<DevFuse> becomes std::shared_ptr<const DevFuse>, the Weak
// becomes std::weak_ptr, and the Drop impl becomes the destructor.

#pragma once

#include <cstdint>
#include <expected>
#include <memory>

#include "error.hpp"
#include "fuse/dev_fuse.hpp"

namespace ovl::fuse {

// fuser passthrough.rs 26-30: `pub struct BackingId { channel: Weak<DevFuse>,
// backing_id: u32 }`. Move-only (Rust's Drop owns it; the overlay keeps it in
// an Arc, which is a std::shared_ptr on the C++ side).
class BackingId {
public:
    BackingId() = default;
    BackingId(std::weak_ptr<const DevFuse> channel, uint32_t backing_id)
        : channel_(std::move(channel)), backing_id_(backing_id) {}
    BackingId(BackingId &&other) noexcept;
    BackingId &operator=(BackingId &&other) noexcept;
    BackingId(const BackingId &) = delete;
    BackingId &operator=(const BackingId &) = delete;
    // fuser's Drop: the matching FUSE_DEV_IOC_BACKING_CLOSE.
    ~BackingId();

    // fuser: BackingId::create(&Arc<DevFuse>, fd) -> io::Result<Self>. Registers
    // FD (borrowed, not taken) with the kernel; the ioctl's result is the id.
    // Err: the errno of the failing ioctl (EPERM unprivileged: "passthrough
    // disabled at runtime: Operation not permitted (os error 1)").
    static std::expected<BackingId, FsError> create(std::shared_ptr<const DevFuse> channel, int fd);
    // C++: wraps an id the kernel already gave (tests only; fuser constructs
    // the struct literal directly inside create).
    static BackingId make(std::shared_ptr<const DevFuse> channel, uint32_t backing_id);

    // fuser: the backing_id field, written into fuse_open_out.backing_id.
    uint32_t backing_id() const { return backing_id_; }

private:
    std::weak_ptr<const DevFuse> channel_;
    uint32_t backing_id_ = 0;
    // C++: the no-op state of a moved-from / default value. fuser has no such
    // state (a BackingId always wraps a registered id); closing id 0 would be
    // an ioctl the kernel rejects, so a default-constructed value never sends
    // one.
    bool valid_ = false;
};

} // namespace ovl::fuse
