// SPDX-License-Identifier: GPL-2.0-or-later
//
// Data path of the overlay: open, read, write, release, fsync, fallocate,
// lseek, copy_file_range, ioctl.
//
// Translated from src/overlay.rs 4011-4282, 4962-4991, 5057-5305 (commit
// 04ca1ff). The quota helpers (trunc_charge, trunc_release, write_growth,
// metered) and clear_suid_sgid of overlay.rs 93-159 are declared in
// overlay.hpp and defined in src/overlay/core.cpp (owner: ovcore).

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <expected>
#include <fcntl.h>
#include <limits>
#include <linux/fs.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <utility>
#include <vector>

#include "log.hpp"
#include "overlay.hpp"
#include "quota.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"

namespace ovl {

// ---------------------------------------------------------------------------
// open
// ---------------------------------------------------------------------------

void OverlayFs::open(const Request &req, INodeNo ino, OpenFlags flags, ReplyOpen reply) {
    (void)req; // C++: Rust `_req`
    // C++: OpenFlags carries the raw i32 as `.v` (fuser's OpenFlags.0).
    const int flags_raw = flags.v;
    if ((flags_raw & (O_WRONLY | O_RDWR | O_TRUNC | O_APPEND)) != 0 && this->protected_inode(ino)) {
        reply.error(Errno::EPERM_);
        return;
    }
    LOG_DEBUG("open(ino={}, flags={:#x})", static_cast<uint64_t>(ino), flags_raw);
    // Counted before any lock (BusyLock::hold never waits or fails).
    BusyHold busy = this->busy.hold();
    const bool needs_write = (flags_raw & (O_APPEND | O_RDWR | O_WRONLY | O_CREAT | O_TRUNC)) != 0;
    // An open for writing copies up or truncates.
    std::optional<WriteGate::Pass> pass;
    if (needs_write) {
        pass.emplace(gate);
    }
    // A truncating open of the caller's own (upper-only) file keeps its
    // old content in the trash first (copy-on-truncate); an open that
    // fails below discards it.
    std::optional<Staged> trunc_staged;
    if ((flags_raw & O_TRUNC) != 0) {
        auto st = this->trash_before_truncate(ino, std::nullopt);
        if (!st.has_value()) {
            reply.error(st.error());
            return;
        }
        trunc_staged = std::move(*st);
    }
    // Rust: macro_rules! bail -- discard the staged trash entry, reply E,
    // return.
    auto bail = [&](Errno e) {
        if (trunc_staged) {
            this->trash_discard(std::move(*trunc_staged));
            trunc_staged.reset();
        }
        reply.error(e);
    };

    int open_flags = flags_raw | O_NOFOLLOW;
    open_flags &= ~O_DIRECT;
    if (this->config.writeback && !quota::active()) {
        if ((open_flags & O_ACCMODE) == O_WRONLY) {
            open_flags = (open_flags & ~O_ACCMODE) | O_RDWR;
        }
        open_flags &= ~O_APPEND;
    }

    // The upper is changed and the inode lock given back: let the gate go,
    // then tell the kernel what a truncation did (gate.hpp).
    auto finish = [&] {
        pass.reset();
        if ((flags_raw & O_TRUNC) != 0) {
            if (auto nt = notifier_get(this->notifier)) {
                std::ignore = nt->inval_inode(INodeNo(ino), -1, 0);
            }
        }
    };

    // FAST PATH: read lock when no copy-up is needed (read-only or already on upper).
    // C++: Rust `drop(inner)` (overlay.rs 4097) runs before the reply; a C++
    // guard unlocks only at scope exit, so the work of the fast path is done in
    // the scope below and the reply follows it (no truncation of controls).
    std::shared_ptr<sys::UniqueFd> fast_fd;
    bool fast_go = false;
    bool fast_may_passthrough = false;
    {
        auto inner = this->inner.read();
        auto node_id = inner->resolve_node(ino);
        if (!node_id.has_value()) {
            bail(Errno::from_i32(node_id.error().err));
            return;
        }
        auto node = inner->node(*node_id);
        if (!node.has_value()) {
            bail(Errno::from_i32(node.error().err));
            return;
        }
        const size_t layer_idx = (*node)->layer_idx;
        // C++: Rust `inner.layers.get(layer_idx).map(|l| l.low).unwrap_or(false)`.
        const bool is_low = layer_idx < inner->layers.size() && inner->layers[layer_idx].low;

        if (!needs_write || !is_low) {
            // No copy-up needed: open directly under read lock
            const std::string path = inner->node_path(*node_id);
            auto layer = inner->layer(layer_idx);
            if (!layer.has_value()) {
                bail(Errno::from_i32(layer.error().err));
                return;
            }
            const std::optional<uint64_t> before = trunc_charge(**layer, path, flags_raw);
            auto opened = (*layer)->ds->openat(path, open_flags, 0700);
            if (!opened.has_value()) {
                bail(Errno::from_i32(opened.error().err));
                return;
            }
            fast_fd = std::make_shared<sys::UniqueFd>(std::move(*opened).into_owned());
            trunc_release(before, fast_fd->as_raw_fd());
            fast_may_passthrough = inner->may_passthrough(*node_id, this->config);
            fast_go = true;
        }
    }
    if (fast_go) {
        finish();
        this->reply_open_maybe_passthrough(ino, std::move(fast_fd), fast_may_passthrough, busy,
                                           std::move(reply));
        return;
    }

    // SLOW PATH: write lock for copy-up (writable open on a lower-layer file).
    // C++: Rust `drop(inner)` (overlay.rs 4145) runs before the reply, inside
    // this function; the body is therefore scoped so that the lock is gone
    // before reply_open_maybe_passthrough, exactly as in Rust. In Rust a
    // `bail!` releases nothing (its guard is still in scope at the return);
    // here the guard is also released at the return, with the same effect.
    std::shared_ptr<sys::UniqueFd> slow_fd;
    bool slow_may_passthrough = false;
    {
        auto inner = this->inner.write();

        auto node_id = inner->resolve_node(ino);
        if (!node_id.has_value()) {
            bail(Errno::from_i32(node_id.error().err));
            return;
        }

        if (auto up = inner->get_node_up(*node_id); !up.has_value()) {
            bail(Errno::from_i32(up.error().err));
            return;
        }
        const std::string path = inner->node_path(*node_id);
        auto node_layer = inner->node_and_layer(*node_id);
        if (!node_layer.has_value()) {
            bail(Errno::from_i32(node_layer.error().err));
            return;
        }
        const OvlLayer *layer = node_layer->second;
        const std::optional<uint64_t> before = trunc_charge(*layer, path, flags_raw);
        auto opened = layer->ds->openat(path, open_flags, 0700);
        if (!opened.has_value()) {
            bail(Errno::from_i32(opened.error().err));
            return;
        }
        slow_fd = std::make_shared<sys::UniqueFd>(std::move(*opened).into_owned());
        trunc_release(before, slow_fd->as_raw_fd());
        slow_may_passthrough = inner->may_passthrough(*node_id, this->config);
    }
    finish();
    this->reply_open_maybe_passthrough(ino, std::move(slow_fd), slow_may_passthrough, busy,
                                       std::move(reply));
}

// ---------------------------------------------------------------------------
// read
// ---------------------------------------------------------------------------

void OverlayFs::read(const Request /*req*/ &, INodeNo /*ino*/, FileHandle fh, uint64_t offset,
                     uint32_t size, OpenFlags /*flags*/, std::optional<LockOwner> /*lock_owner*/,
                     ReplyData reply) {
    LOG_DEBUG("read(fh={}, offset={}, size={})", static_cast<uint64_t>(fh), offset, size);
    auto fd = this->get_file(fh);
    if (!fd) {
        reply.error(Errno::EBADF_);
        return;
    }
    const size_t alloc_size = static_cast<size_t>(std::min(size, 1u << 21));
    // thread_local! { static READ_BUF: RefCell<Vec<u8>> }
    thread_local std::vector<uint8_t> read_buf;
    if (read_buf.size() < alloc_size) {
        read_buf.resize(alloc_size, 0);
    }
    auto r = sys::pread(fd->as_raw_fd(), std::span<uint8_t>(read_buf.data(), alloc_size),
                        static_cast<int64_t>(offset));
    if (!r.has_value()) {
        reply.error(Errno::from_i32(r.error().err));
        return;
    }
    reply.data(read_buf.data(), *r);
}

// ---------------------------------------------------------------------------
// write
// ---------------------------------------------------------------------------

void OverlayFs::write(const Request /*req*/ &, INodeNo /*ino*/, FileHandle fh, uint64_t offset,
                      const void *data, size_t data_len, fuse::WriteFlags write_flags,
                      OpenFlags /*flags*/, std::optional<LockOwner> /*lock_owner*/,
                      ReplyWrite reply) {
    const auto pass = gate.enter();
    // C++: std::string_view(nullptr, 0) is undefined; a zero-length data with a
    // null pointer is a legal (empty) Rust slice.
    const std::string_view data_view =
        data != nullptr ? std::string_view(static_cast<const char *>(data), data_len)
                        : std::string_view();
    LOG_DEBUG("write(fh={}, offset={}, size={})", static_cast<uint64_t>(fh), offset,
              data_view.size());
    auto fd = this->get_file(fh);
    if (!fd) {
        reply.error(Errno::EBADF_);
        return;
    }
    const int raw_fd = fd->as_raw_fd();

    // For writepage (cache flush), preserve setuid/setgid bits.
    // The kernel may clear them, but writepage isn't a user write.
    std::optional<uint32_t> restore_mode;
    if (write_flags.contains(fuse::WriteFlags::FUSE_WRITE_CACHE)) {
        auto st = sys::fstat(raw_fd);
        if (st.has_value() && (st->st_mode & (S_ISUID | S_ISGID)) != 0) {
            restore_mode = static_cast<uint32_t>(st->st_mode);
        } else {
            restore_mode = std::nullopt;
        }
    } else {
        restore_mode = std::nullopt;
    }

    auto res = metered(raw_fd, offset, static_cast<uint64_t>(data_view.size()), [&]() {
        return sys::pwrite(raw_fd, data_view, static_cast<int64_t>(offset));
    });
    if (!res.has_value()) {
        // C++: Rust `reply.error(Errno::from_i32(e))` where e is the i32 of
        // metered(); Errno's implicit int constructor has from_i32 semantics.
        reply.error(res.error());
        return;
    }
    auto &r = *res;
    if (!r.has_value()) {
        reply.error(Errno::from_i32(r.error().err));
        return;
    }
    const size_t n = *r;
    if (restore_mode) {
        (void)sys::fchmod(raw_fd, *restore_mode);
    } else {
        (void)clear_suid_sgid(raw_fd);
    }
    reply.written(static_cast<uint32_t>(n));
}

// ---------------------------------------------------------------------------
// release
// ---------------------------------------------------------------------------

void OverlayFs::release(const Request /*req*/ &, INodeNo /*ino*/, FileHandle fh,
                        OpenFlags /*flags*/, std::optional<LockOwner> /*lock_owner*/,
                        bool /*flush*/, ReplyEmpty reply) {
    bool had_backing = false;
    // C++: one std::mutex guards each map (PLAN section 3); the Rust code
    // took the fh_to_ino write lock and then the inode_backings write lock,
    // in that order, which this reproduces.
    {
        std::lock_guard<std::mutex> fh_lock(this->fh_to_ino_mutex);
        auto it = this->fh_to_ino.find(fh);
        if (it != this->fh_to_ino.end()) {
            const uint64_t ino = it->second;
            this->fh_to_ino.erase(it);
            std::lock_guard<std::mutex> backing_lock(this->inode_backings_mutex);
            auto bit = this->inode_backings.find(ino);
            if (bit != this->inode_backings.end()) {
                bit->second.second -= 1;
                if (bit->second.second == 0) {
                    this->inode_backings.erase(bit);
                }
            }
            had_backing = true;
        }
    }
    bool had_file = false;
    {
        std::lock_guard<std::mutex> files_lock(this->open_files_mutex);
        had_file = this->open_files.erase(fh) > 0;
    }
    if (had_file) {
        this->busy.closed();
    }
    LOG_DEBUG("release(fh={}, had_backing={}, had_file={})", static_cast<uint64_t>(fh), had_backing,
              had_file);
    reply.ok();
}

// ---------------------------------------------------------------------------
// fsync
// ---------------------------------------------------------------------------

void OverlayFs::fsync(const Request /*req*/ &, INodeNo /*ino*/, FileHandle fh, bool datasync,
                      ReplyEmpty reply) {
    LOG_DEBUG("fsync(fh={}, datasync={})", static_cast<uint64_t>(fh), datasync);
    if (!this->config.fsync) {
        reply.error(Errno::ENOSYS_);
        return;
    }
    auto fd = this->get_file(fh);
    if (!fd) {
        reply.error(Errno::EBADF_);
        return;
    }
    std::expected<void, FsError> result =
        datasync ? sys::fdatasync(fd->as_raw_fd()) : sys::fsync(fd->as_raw_fd());
    if (!result.has_value()) {
        reply.error(Errno::from_i32(result.error().err));
    } else {
        reply.ok();
    }
}

// ---------------------------------------------------------------------------
// fallocate
// ---------------------------------------------------------------------------

void OverlayFs::fallocate(const Request /*req*/ &, INodeNo /*ino*/, FileHandle fh, uint64_t offset,
                          uint64_t length, int32_t mode, ReplyEmpty reply) {
    const auto pass = gate.enter();
    LOG_DEBUG("fallocate(fh={}, offset={}, length={}, mode={})", static_cast<uint64_t>(fh), offset,
              length, mode);
    auto fd = this->get_file(fh);
    if (!fd) {
        reply.error(Errno::EBADF_);
        return;
    }
    // A hole punch allocates nothing (metered() sees the release).
    const uint64_t growth_len = (mode & FALLOC_FL_PUNCH_HOLE) != 0 ? 0 : length;
    auto res = metered(fd->as_raw_fd(), offset, growth_len, [&]() {
        return sys::fallocate(fd->as_raw_fd(), mode, static_cast<int64_t>(offset),
                              static_cast<int64_t>(length));
    });
    if (!res.has_value()) {
        reply.error(res.error());
        return;
    }
    auto &r = *res;
    if (!r.has_value()) {
        reply.error(Errno::from_i32(r.error().err));
        return;
    }
    (void)clear_suid_sgid(fd->as_raw_fd());
    reply.ok();
}

// ---------------------------------------------------------------------------
// lseek
// ---------------------------------------------------------------------------

void OverlayFs::lseek(const Request /*req*/ &, INodeNo /*ino*/, FileHandle fh, int64_t offset,
                      int32_t whence, ReplyLseek reply) {
    LOG_DEBUG("lseek(fh={}, offset={}, whence={})", static_cast<uint64_t>(fh), offset, whence);
    auto fd = this->get_file(fh);
    if (!fd) {
        reply.error(Errno::EBADF_);
        return;
    }
    auto pos = sys::lseek(fd->as_raw_fd(), offset, whence);
    if (pos.has_value()) {
        reply.offset(*pos);
    } else {
        reply.error(Errno::from_i32(pos.error().err));
    }
}

// ---------------------------------------------------------------------------
// copy_file_range
// ---------------------------------------------------------------------------

void OverlayFs::copy_file_range(const Request /*req*/ &, INodeNo /*ino_in*/, FileHandle fh_in,
                                uint64_t offset_in, INodeNo /*ino_out*/, FileHandle fh_out,
                                uint64_t offset_out, uint64_t len, CopyFileRangeFlags /*flags*/,
                                ReplyWrite reply) {
    const auto pass = gate.enter();
    LOG_DEBUG("copy_file_range(fh_in={}, fh_out={}, len={})", static_cast<uint64_t>(fh_in),
              static_cast<uint64_t>(fh_out), len);
    auto fd_in = this->get_file(fh_in);
    if (!fd_in) {
        reply.error(Errno::EBADF_);
        return;
    }
    auto fd_out = this->get_file(fh_out);
    if (!fd_out) {
        reply.error(Errno::EBADF_);
        return;
    }
    int64_t off_in = static_cast<int64_t>(offset_in);
    int64_t off_out = static_cast<int64_t>(offset_out);
    const size_t capped_len = static_cast<size_t>(
        std::min(len, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
    auto res = metered(fd_out->as_raw_fd(), offset_out, static_cast<uint64_t>(capped_len), [&]() {
        return sys::copy_file_range(fd_in->as_raw_fd(), &off_in, fd_out->as_raw_fd(), &off_out,
                                    capped_len);
    });
    if (!res.has_value()) {
        reply.error(res.error());
        return;
    }
    auto &r = *res;
    if (!r.has_value()) {
        reply.error(Errno::from_i32(r.error().err));
        return;
    }
    const size_t n = *r;
    (void)clear_suid_sgid(fd_out->as_raw_fd());
    reply.written(static_cast<uint32_t>(
        std::min(n, static_cast<size_t>(std::numeric_limits<uint32_t>::max()))));
}

// ---------------------------------------------------------------------------
// ioctl
// ---------------------------------------------------------------------------

void OverlayFs::ioctl(const Request /*req*/ &, INodeNo ino, FileHandle fh, IoctlFlags flags,
                      uint32_t cmd, const void *in_data, size_t in_data_len, uint32_t out_size,
                      ReplyIoctl reply) {
    // C++: as in write(): a null pointer with length 0 is a legal empty slice in Rust.
    const std::string_view in_data_view =
        in_data != nullptr ? std::string_view(static_cast<const char *>(in_data), in_data_len)
                           : std::string_view();
    LOG_DEBUG("ioctl(ino={}, fh={}, cmd={})", static_cast<uint64_t>(ino), static_cast<uint64_t>(fh),
              cmd);

    if (flags.contains(fuse::IoctlFlags::FUSE_IOCTL_COMPAT_)) {
        reply.error(Errno::ENOSYS_);
        return;
    }

    // FS_IOC_SETFLAGS/SETVERSION change the upper; a GET passes too, for one
    // place to decide in.
    const auto pass = gate.enter();

    auto inner = this->inner.write();

    auto node_id = inner->resolve_node(ino);
    if (!node_id.has_value()) {
        reply.error(Errno::from_i32(node_id.error().err));
        return;
    }

    // C++: `cmd as libc::Ioctl` (libc::Ioctl is c_int on Linux); the sys
    // wrapper takes the c_ulong form of the same bits.
    const int cmd_ioctl = static_cast<int>(cmd);
    // C++: zero-extend the u32 cmd (Rust `cmd as libc::Ioctl` is a c_int, and
    // libc::ioctl takes it back as c_ulong; sign-extending a cmd with bit 31
    // set would set the upper half). Measured equivalent by opsxdir
    // (~/scratch/fuse-overlayfs/cpp-port/ioctl_probe2.c), made explicit here.
    const unsigned long cmd_ulong = static_cast<unsigned long>(cmd);
    long val = 0;
    const bool is_set = cmd_ioctl == FS_IOC_SETVERSION || cmd_ioctl == FS_IOC_SETFLAGS;
    const bool is_get = cmd_ioctl == FS_IOC_GETVERSION || cmd_ioctl == FS_IOC_GETFLAGS;

    if (!is_set && !is_get) {
        reply.error(Errno::ENOSYS_);
        return;
    }

    if (is_set) {
        if (auto up = inner->get_node_up(*node_id); !up.has_value()) {
            reply.error(Errno::from_i32(up.error().err));
            return;
        }
        if (in_data_view.size() >= sizeof(long)) {
            // Rust: libc::c_long::from_ne_bytes on the first sizeof(c_long)
            // bytes; from_ne_bytes over an exact slice cannot fail, so the
            // Rust EINVAL branch is unreachable.
            std::memcpy(&val, in_data_view.data(), sizeof(long));
        }
    }

    const std::string node_path = inner->node_path(*node_id);
    auto node = inner->node(*node_id);
    if (!node.has_value()) {
        reply.error(Errno::from_i32(node.error().err));
        return;
    }
    const bool is_dir = (*node)->is_dir();
    const size_t layer_idx = (*node)->layer_idx;

    std::shared_ptr<sys::UniqueFd> opened_fh;
    if (is_get && !is_dir && fh.v != 0) {
        opened_fh = this->get_file(fh);
    }
    if (opened_fh) {
        if (auto e = sys::ioctl_long(opened_fh->as_raw_fd(), cmd_ulong, &val); !e.has_value()) {
            reply.error(Errno::from_i32(e.error().err));
        } else if (out_size > 0) {
            reply.ioctl(0, &val, sizeof(val));
        } else {
            reply.ioctl(0, nullptr, 0);
        }
        return;
    }

    auto layer = inner->layer(layer_idx);
    if (!layer.has_value()) {
        reply.error(Errno::from_i32(layer.error().err));
        return;
    }
    auto opened = (*layer)->ds->openat(node_path, O_RDONLY | O_NONBLOCK, 0755);
    if (!opened.has_value()) {
        reply.error(Errno::from_i32(opened.error().err));
        return;
    }

    if (auto e = sys::ioctl_long(opened->as_raw_fd(), cmd_ulong, &val); !e.has_value()) {
        reply.error(Errno::from_i32(e.error().err));
    } else if (out_size > 0) {
        reply.ioctl(0, &val, sizeof(val));
    } else {
        reply.ioctl(0, nullptr, 0);
    }
}

} // namespace ovl
