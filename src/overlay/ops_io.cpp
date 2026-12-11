// SPDX-License-Identifier: GPL-2.0-or-later
//
// Data path of the overlay: open, read, write, release, fsync, fallocate,
// lseek, copy_file_range, ioctl.
//
// Translated from src/overlay.rs 4011-4282, 4962-4991, 5057-5305 (commit
// 04ca1ff). The quota helpers metered()/write_growth()/trunc_charge()/
// trunc_release() and clear_suid_sgid() (overlay.rs 93-159) are file-private
// in Rust and used only by the operations of this file, so they live here.

#include <algorithm>
#include <atomic>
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
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <utility>
#include <vector>

#include "log.hpp"
#include "node.hpp"
#include "overlay.hpp"
#include "quota.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"

namespace ovl {

namespace {
// C++: the Rust helpers of this file are private to overlay.rs, i.e. to
// namespace ovl; an unnamed namespace nested in ovl has the same reach.

// Rust: fn trunc_charge(layer: &OvlLayer, path: &[u8], flags: i32) -> Option<u64>
// max_upper_bytes: the data charge of the file at PATH before an open
// with FLAGS truncates it (None: no O_TRUNC, or no bound).
std::optional<uint64_t> trunc_charge(const OvlLayer &layer, std::string_view path, int flags) {
    if ((flags & O_TRUNC) == 0 || !quota::active()) {
        return std::nullopt;
    }
    auto st = layer.ds->statat(path, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS);
    if (!st.has_value()) {
        return std::nullopt;
    }
    return quota::allocated(*st);
}

// Give back what the truncating open of FD freed (BEFORE: trunc_charge).
void trunc_release(std::optional<uint64_t> before, int fd) {
    if (before) {
        auto st = sys::fstat(fd);
        if (st.has_value()) {
            quota::release((*before > quota::allocated(*st) ? *before - quota::allocated(*st) : 0));
        } else {
            quota::freed();
        }
    }
}

// max_upper_bytes (quota.rs): the allocation of FD now, and the growth a
// data write of LEN bytes at OFFSET may cause.  A write inside the size of a
// file without holes allocates nothing; anything else is charged in full.
std::pair<uint64_t, uint64_t> write_growth(int fd, uint64_t offset, uint64_t len) {
    auto st = sys::fstat(fd);
    if (st.has_value()) {
        const uint64_t before = quota::allocated(*st);
        // C++: Rust offset.saturating_add(len) -> checked add saturated at UINT64_MAX.
        const uint64_t end = offset > UINT64_MAX - len ? UINT64_MAX : offset + len;
        const bool inside =
            end <= static_cast<uint64_t>(st->st_size) && before >= static_cast<uint64_t>(st->st_size);
        return {before, inside ? 0 : len};
    }
    return {0, len};
}

// Meter one data call on FD (quota.rs): reserve the growth writing LEN
// bytes at OFFSET may cause (ENOSPC when it does not fit), run F, then
// replace the reservation by the measured allocation change.
template <typename F>
std::expected<std::invoke_result_t<F>, int> metered(int fd, uint64_t offset, uint64_t len, F f) {
    if (!quota::active()) {
        return std::expected<std::invoke_result_t<F>, int>(f());
    }
    auto [before, growth] = write_growth(fd, offset, len);
    auto ticket = quota::reserve(growth);
    if (!ticket.has_value()) {
        return std::unexpected(ticket.error());
    }
    auto r = f();
    uint64_t after = before;
    if (auto st = sys::fstat(fd); st.has_value()) {
        after = quota::allocated(*st);
    }
    if (after < before) {
        quota::release(before - after);
    }
    quota::settle(std::move(*ticket), after > before ? after - before : 0);
    return std::expected<std::invoke_result_t<F>, int>(std::move(r));
}

// Clear SUID/SGID bits on a file descriptor after a content-modifying operation.
FsResult<void> clear_suid_sgid(int fd) {
    auto st = sys::fstat(fd);
    if (!st.has_value()) {
        return std::unexpected(st.error());
    }
    if ((st->st_mode & (S_ISUID | S_ISGID)) != 0) {
        const uint32_t new_mode = st->st_mode & ~static_cast<uint32_t>(S_ISUID | S_ISGID);
        auto r = sys::fchmod(fd, new_mode);
        if (!r.has_value()) {
            return std::unexpected(r.error());
        }
    }
    return {};
}

} // namespace

// ---------------------------------------------------------------------------
// open
// ---------------------------------------------------------------------------

void OverlayFs::open(const Request &_req, INodeNo ino, OpenFlags flags, ReplyOpen reply) {
    if ((flags.0 & (O_WRONLY | O_RDWR | O_TRUNC | O_APPEND)) != 0 && this->protected_inode(ino)) {
        reply.error(Errno::EPERM);
        return;
    }
    const uint64_t ino_v = ino;
    const int flags_raw = flags.0;
    LOG_DEBUG("open(ino={}, flags={:#x})", ino_v, flags_raw);
    // Counted before any lock (BusyLock::hold never waits or fails).
    auto busy = this->busy.hold();
    // A truncating open of the caller's own (upper-only) file keeps its
    // old content in the trash first (copy-on-truncate); an open that
    // fails below discards it.
    std::optional<Staged> trunc_staged;
    if ((flags_raw & O_TRUNC) != 0) {
        auto st = this->trash_before_truncate(ino_v, std::nullopt);
        if (st.has_value()) {
            trunc_staged = std::move(*st);
        } else {
            reply.error(Errno::from_i32(st.error()));
            return;
        }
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

    const bool needs_write =
        (flags_raw & (O_APPEND | O_RDWR | O_WRONLY | O_CREAT | O_TRUNC)) != 0;

    // FAST PATH: read lock when no copy-up is needed (read-only or already on upper).
    {
        auto inner = this->inner.read();
        auto node_id = inner->resolve_node(ino_v);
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
        const bool is_low = layer_idx < inner->layers.size() && inner->layers[layer_idx].low;

        if (!needs_write || !is_low) {
            // No copy-up needed: open directly under read lock
            std::string path = inner->node_path(*node_id);
            auto layer = inner->layer(layer_idx);
            if (!layer.has_value()) {
                bail(Errno::from_i32(layer.error().err));
                return;
            }
            auto before = trunc_charge(**layer, path, flags_raw);
            auto opened = (*layer)->ds->openat(path, open_flags, 0700);
            if (opened.has_value()) {
                Fd owned_fd = std::move(*opened);
                trunc_release(before, owned_fd.as_raw_fd());
                if ((flags_raw & O_TRUNC) != 0) {
                    if (auto *notifier = this->notifier.get()) {
                        (void)notifier->inval_inode(INodeNo(ino_v), -1, 0);
                    }
                }
                const bool may_passthrough = inner->may_passthrough(*node_id);
                inner = {}; // drop(inner)
                this->reply_open_maybe_passthrough(ino_v, std::move(owned_fd), may_passthrough,
                                                   std::move(busy), std::move(reply));
                return;
            }
            bail(Errno::from_i32(opened.error().err));
            return;
        }
    }

    // SLOW PATH: write lock for copy-up (writable open on a lower-layer file).
    auto inner = this->inner.write();

    auto node_id = inner->resolve_node(ino_v);
    if (!node_id.has_value()) {
        bail(Errno::from_i32(node_id.error().err));
        return;
    }

    if (auto up = inner->get_node_up(*node_id); !up.has_value()) {
        bail(Errno::from_i32(up.error().err));
        return;
    }
    std::string path = inner->node_path(*node_id);
    auto node_layer = inner->node_and_layer(*node_id);
    if (!node_layer.has_value()) {
        bail(Errno::from_i32(node_layer.error().err));
        return;
    }
    const OvlLayer &layer = *std::get<1>(*node_layer);
    auto before = trunc_charge(layer, path, flags_raw);
    auto opened = layer.ds->openat(path, open_flags, 0700);
    if (opened.has_value()) {
        Fd owned_fd = std::move(*opened);
        trunc_release(before, owned_fd.as_raw_fd());
        if ((flags_raw & O_TRUNC) != 0) {
            if (auto *notifier = this->notifier.get()) {
                (void)notifier->inval_inode(INodeNo(ino_v), -1, 0);
            }
        }
        const bool may_passthrough = inner->may_passthrough(*node_id);
        inner = {}; // drop(inner)
        this->reply_open_maybe_passthrough(ino_v, std::move(owned_fd), may_passthrough,
                                           std::move(busy), std::move(reply));
    } else {
        bail(Errno::from_i32(opened.error().err));
    }
}

// ---------------------------------------------------------------------------
// read
// ---------------------------------------------------------------------------

void OverlayFs::read(const Request &_req, INodeNo _ino, FileHandle fh, uint64_t offset, uint32_t size,
                     OpenFlags _flags, std::optional<LockOwner> _lock_owner, ReplyData reply) {
    const uint64_t fh_v = fh;
    LOG_DEBUG("read(fh={}, offset={}, size={})", fh_v, offset, size);
    auto fd = this->get_file(fh_v);
    if (!fd) {
        reply.error(Errno::EBADF);
        return;
    }
    const size_t alloc_size = std::min(static_cast<size_t>(size), static_cast<size_t>(1) << 21);
    // static READ_BUF: thread_local! { static READ_BUF: RefCell<Vec<u8>> }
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

void OverlayFs::write(const Request &_req, INodeNo _ino, FileHandle fh, uint64_t offset,
                      std::string_view data, WriteFlags write_flags, OpenFlags _flags,
                      std::optional<LockOwner> _lock_owner, ReplyWrite reply) {
    const uint64_t fh_v = fh;
    LOG_DEBUG("write(fh={}, offset={}, size={})", fh_v, offset, data.size());
    auto fd = this->get_file(fh_v);
    if (!fd) {
        reply.error(Errno::EBADF);
        return;
    }
    const int raw_fd = fd->as_raw_fd();

    // For writepage (cache flush), preserve setuid/setgid bits.
    // The kernel may clear them, but writepage isn't a user write.
    std::optional<uint32_t> restore_mode;
    if (write_flags.contains(WriteFlags::FUSE_WRITE_CACHE)) {
        if (auto st = sys::fstat(raw_fd); st.has_value()) {
            if ((st->st_mode & (S_ISUID | S_ISGID)) != 0) {
                restore_mode = st->st_mode;
            } else {
                restore_mode = std::nullopt;
            }
        } else {
            restore_mode = std::nullopt;
        }
    } else {
        restore_mode = std::nullopt;
    }

    auto res = metered(raw_fd, offset, static_cast<uint64_t>(data.size()), [&]() {
        return sys::pwrite(raw_fd, data, static_cast<int64_t>(offset));
    });
    if (!res.has_value()) {
        reply.error(Errno::from_i32(res.error()));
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

void OverlayFs::release(const Request &_req, INodeNo _ino, FileHandle fh, OpenFlags _flags,
                        std::optional<LockOwner> _lock_owner, bool _flush, ReplyEmpty reply) {
    const uint64_t fh_v = fh;
    bool had_backing = false;
    {
        auto &fh_map = *this->fh_to_ino.write();
        auto it = fh_map.find(fh_v);
        if (it != fh_map.end()) {
            const uint64_t ino = it->second;
            fh_map.erase(it);
            auto &backings = *this->inode_backings.write();
            auto bit = backings.find(ino);
            if (bit != backings.end()) {
                bit->second.second -= 1;
                if (bit->second.second == 0) {
                    backings.erase(bit);
                }
            }
            had_backing = true;
        }
    }
    bool had_file = false;
    {
        auto &files = *this->open_files.write();
        had_file = files.erase(fh_v) > 0;
    }
    if (had_file) {
        this->busy.closed();
    }
    LOG_DEBUG("release(fh={}, had_backing={}, had_file={})", fh_v, had_backing, had_file);
    reply.ok();
}

// ---------------------------------------------------------------------------
// fsync
// ---------------------------------------------------------------------------

void OverlayFs::fsync(const Request &_req, INodeNo _ino, FileHandle fh, bool datasync,
                      ReplyEmpty reply) {
    const uint64_t fh_v = fh;
    LOG_DEBUG("fsync(fh={}, datasync={})", fh_v, datasync);
    if (!this->config.fsync) {
        reply.error(Errno::ENOSYS);
        return;
    }
    auto fd = this->get_file(fh_v);
    if (!fd) {
        reply.error(Errno::EBADF);
        return;
    }
    std::expected<void, FsError> result = datasync ? sys::fdatasync(fd->as_raw_fd())
                                                   : sys::fsync(fd->as_raw_fd());
    if (!result.has_value()) {
        reply.error(Errno::from_i32(result.error().err));
    } else {
        reply.ok();
    }
}

// ---------------------------------------------------------------------------
// fallocate
// ---------------------------------------------------------------------------

void OverlayFs::fallocate(const Request &_req, INodeNo _ino, FileHandle fh, uint64_t offset,
                          uint64_t length, int mode, ReplyEmpty reply) {
    const uint64_t fh_v = fh;
    LOG_DEBUG("fallocate(fh={}, offset={}, length={}, mode={})", fh_v, offset, length, mode);
    auto fd = this->get_file(fh_v);
    if (!fd) {
        reply.error(Errno::EBADF);
        return;
    }
    // A hole punch allocates nothing (metered() sees the release).
    const uint64_t growth_len = (mode & FALLOC_FL_PUNCH_HOLE) != 0 ? 0 : length;
    auto res = metered(fd->as_raw_fd(), offset, growth_len, [&]() {
        return sys::fallocate(fd->as_raw_fd(), mode, static_cast<int64_t>(offset),
                              static_cast<int64_t>(length));
    });
    if (!res.has_value()) {
        reply.error(Errno::from_i32(res.error()));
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

void OverlayFs::lseek(const Request &_req, INodeNo _ino, FileHandle fh, int64_t offset, int whence,
                      ReplyLseek reply) {
    const uint64_t fh_v = fh;
    LOG_DEBUG("lseek(fh={}, offset={}, whence={})", fh_v, offset, whence);
    auto fd = this->get_file(fh_v);
    if (!fd) {
        reply.error(Errno::EBADF);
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

void OverlayFs::copy_file_range(const Request &_req, INodeNo _ino_in, FileHandle fh_in,
                                uint64_t offset_in, INodeNo _ino_out, FileHandle fh_out,
                                uint64_t offset_out, uint64_t len, CopyFileRangeFlags _flags,
                                ReplyWrite reply) {
    const uint64_t fh_in_v = fh_in;
    const uint64_t fh_out_v = fh_out;
    LOG_DEBUG("copy_file_range(fh_in={}, fh_out={}, len={})", fh_in_v, fh_out_v, len);
    auto fd_in = this->get_file(fh_in_v);
    if (!fd_in) {
        reply.error(Errno::EBADF);
        return;
    }
    auto fd_out = this->get_file(fh_out_v);
    if (!fd_out) {
        reply.error(Errno::EBADF);
        return;
    }
    int64_t off_in = static_cast<int64_t>(offset_in);
    int64_t off_out = static_cast<int64_t>(offset_out);
    const size_t capped_len =
        static_cast<size_t>(std::min(len, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
    auto res = metered(fd_out->as_raw_fd(), offset_out, static_cast<uint64_t>(capped_len), [&]() {
        return sys::copy_file_range(fd_in->as_raw_fd(), &off_in, fd_out->as_raw_fd(), &off_out,
                                    capped_len);
    });
    if (!res.has_value()) {
        reply.error(Errno::from_i32(res.error()));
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

void OverlayFs::ioctl(const Request &_req, INodeNo ino, FileHandle fh, IoctlFlags flags,
                      uint32_t cmd, std::string_view in_data, uint32_t out_size, ReplyIoctl reply) {
    const uint64_t ino_v = ino;
    const uint64_t fh_v = fh;
    LOG_DEBUG("ioctl(ino={}, fh={}, cmd={})", ino_v, fh_v, cmd);

    if (flags.contains(IoctlFlags::FUSE_IOCTL_COMPAT)) {
        reply.error(Errno::ENOSYS);
        return;
    }

    auto inner = this->inner.write();

    auto node_id = inner->resolve_node(ino_v);
    if (!node_id.has_value()) {
        reply.error(Errno::from_i32(node_id.error().err));
        return;
    }

    const unsigned long cmd_ioctl = cmd;
    long val = 0;
    const bool is_set = cmd_ioctl == FS_IOC_SETVERSION || cmd_ioctl == FS_IOC_SETFLAGS;
    const bool is_get = cmd_ioctl == FS_IOC_GETVERSION || cmd_ioctl == FS_IOC_GETFLAGS;

    if (!is_set && !is_get) {
        reply.error(Errno::ENOSYS);
        return;
    }

    if (is_set) {
        if (auto up = inner->get_node_up(*node_id); !up.has_value()) {
            reply.error(Errno::from_i32(up.error().err));
            return;
        }
        if (in_data.size() >= sizeof(long)) {
            std::memcpy(&val, in_data.data(), sizeof(long));
        }
    }

    std::string node_path = inner->node_path(*node_id);
    auto node = inner->node(*node_id);
    if (!node.has_value()) {
        reply.error(Errno::from_i32(node.error().err));
        return;
    }
    const bool is_dir = (*node)->is_dir();
    const size_t layer_idx = (*node)->layer_idx;

    std::shared_ptr<sys::UniqueFd> fd_opt;
    if (is_get && !is_dir && fh_v != 0) {
        fd_opt = this->get_file(fh_v);
    }
    if (fd_opt) {
        auto r = sys::ioctl_long((*fd_opt)->as_raw_fd(), cmd_ioctl, &val);
        if (!r.has_value()) {
            reply.error(Errno::from_i32(r.error().err));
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

    auto r = sys::ioctl_long(opened->as_raw_fd(), cmd_ioctl, &val);
    if (!r.has_value()) {
        reply.error(Errno::from_i32(r.error().err));
    } else if (out_size > 0) {
        reply.ioctl(0, &val, sizeof(val));
    } else {
        reply.ioctl(0, nullptr, 0);
    }
}

} // namespace ovl
