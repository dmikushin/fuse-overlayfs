// SPDX-License-Identifier: GPL-2.0-or-later
//
// Creation operations: mknod, mkdir, symlink, link, create.
// Translation of src/overlay.rs 3113-3383 (mknod, mkdir), 3414-3522 (symlink),
// 3896-4010 (link), 4556-4768 (create).

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "copyup.hpp"
#include "error.hpp"
#include "fuse/fuse.hpp"
#include "log.hpp"
#include "node.hpp"
#include "overlay.hpp"
#include "quota.hpp"
#include "sys/fs.hpp"
#include "sys/mod.hpp"
#include "sys/openat2.hpp"
#include "util.hpp"
#include "whiteout.hpp"

namespace ovl {

namespace {

// C++: Rust turns an FsError into a reply errno with `Errno::from_i32(e.0)`;
// the errno is the only field FsError keeps.
inline Errno errno_from(const FsError &e) { return Errno::from_i32(e.err); }

} // namespace

// Create a device or fifo on the upper layer, through the workdir.
void OverlayFs::mknod(const Request &req, INodeNo parent, std::string_view name, uint32_t mode,
                      uint32_t umask, uint32_t rdev, ReplyEntry reply) {
    const auto pass = gate.enter();
    // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
    [[maybe_unused]] auto held =
        quota::hold(quota::INODE_COST + static_cast<uint64_t>(name.size()));
    if (!held) {
        reply.error(Errno::from_i32(held.error()));
        return;
    }
    if (whiteout_name(name)) {
        reply.error(Errno::EPERM_);
        return;
    }
    if (protected_new(static_cast<uint64_t>(parent), name, false)) {
        reply.error(Errno::EPERM_);
        return;
    }
    const uint64_t parent_ino = static_cast<uint64_t>(parent);
    LOG_DEBUG("mknod(parent={}, name={}, mode={})", parent_ino, from_utf8_lossy(name),
              rust_octal(mode));

    auto inner = this->inner.write();
    if (name.size() > inner->get_fs_namemax()) {
        reply.error(Errno::ENAMETOOLONG_);
        return;
    }

    if (auto eid = inner->do_lookup_file(parent_ino, name, config);
        eid && !inner->is_whiteout_or_missing(*eid)) {
        reply.error(Errno::EEXIST_);
        return;
    }

    auto prepared = inner->prepare_create_parent(parent_ino, name, config);
    if (!prepared) {
        reply.error(errno_from(prepared.error()));
        return;
    }
    const auto [pnode_id, pnode_path, upper_fd, child_path] = std::move(*prepared);

    const int wd_fd = inner->workdir_fd;
    auto claim = claim_wd_name<void>(inner->wd_counter, [&](std::string_view c) {
        return sys::mknodat(wd_fd, c, mode | 0755, static_cast<uint64_t>(rdev));
    });
    if (!claim) {
        reply.error(errno_from(claim.error()));
        return;
    }
    const std::string &wd_name = claim->name;
    // Mode and ACLs while the daemon still owns the node (see
    // init_created_object). A node that cannot be opened (a device
    // without a driver) gets the umask-masked mode by path.
    std::expected<void, FsError> init = [&]() -> std::expected<void, FsError> {
        auto fd = sys::safe_openat(inner->workdir_fd, wd_name, O_RDONLY | O_NONBLOCK, 0);
        if (fd) {
            return inner->init_created_object(pnode_id, fd->as_raw_fd(), mode, umask, false,
                                              config);
        }
        return sys::fchmodat(inner->workdir_fd, wd_name, mode & ~umask & 07777, 0);
    }();
    if (!init) {
        (void)sys::unlinkat(inner->workdir_fd, wd_name, 0);
        reply.error(errno_from(init.error()));
        return;
    }
    const uint32_t host_uid = inner->map_uid(req.uid(), config);
    const uint32_t host_gid = inner->map_gid(req.gid(), config);
    (void)sys::fchownat(inner->workdir_fd, wd_name, host_uid, host_gid, AT_SYMLINK_NOFOLLOW);

    // Safely resolve destination parent for rename
    auto dst = sys::open_parent_safe_cstr(upper_fd, child_path);
    if (!dst) {
        (void)sys::unlinkat(inner->workdir_fd, wd_name, 0);
        reply.error(errno_from(dst.error()));
        return;
    }
    auto [dst_guard, dst_dirfd, c_dst_name] = std::move(*dst);
    if (auto r = sys::renameat(inner->workdir_fd, wd_name, dst_dirfd, c_dst_name); !r) {
        (void)sys::unlinkat(inner->workdir_fd, wd_name, 0);
        reply.error(errno_from(r.error()));
        return;
    }

    (void)whiteout::delete_whiteout(upper_fd, std::optional<int>(dst_dirfd), pnode_path, name);

    auto registered = inner->stat_and_register_child(pnode_id, name, child_path, config);
    if (!registered) {
        reply.error(errno_from(registered.error()));
        return;
    }
    reply.entry(timeout(), registered->second, Generation(0));
}

// Create a directory on the upper layer, through the workdir.
void OverlayFs::mkdir(const Request &req, INodeNo parent, std::string_view name, uint32_t mode,
                      uint32_t umask, ReplyEntry reply) {
    const auto pass = gate.enter();
    // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
    [[maybe_unused]] auto held =
        quota::hold(quota::INODE_COST + static_cast<uint64_t>(name.size()));
    if (!held) {
        reply.error(Errno::from_i32(held.error()));
        return;
    }
    if (whiteout_name(name)) {
        reply.error(Errno::EPERM_);
        return;
    }
    if (protected_new(static_cast<uint64_t>(parent), name, false)) {
        reply.error(Errno::EPERM_);
        return;
    }
    const uint64_t parent_ino = static_cast<uint64_t>(parent);
    LOG_DEBUG("mkdir(parent={}, name={}, mode={})", parent_ino, from_utf8_lossy(name),
              rust_octal(mode));

    auto inner = this->inner.write();
    if (name.size() > inner->get_fs_namemax()) {
        reply.error(Errno::ENAMETOOLONG_);
        return;
    }

    if (auto eid = inner->do_lookup_file(parent_ino, name, config);
        eid && !inner->is_whiteout_or_missing(*eid)) {
        reply.error(Errno::EEXIST_);
        return;
    }

    auto prepared = inner->prepare_create_parent(parent_ino, name, config);
    if (!prepared) {
        reply.error(errno_from(prepared.error()));
        return;
    }
    const auto [pnode_id, pnode_path, upper_fd, child_path] = std::move(*prepared);
    auto pnode_last_layer = inner->dir_last_layer(pnode_id);
    if (!pnode_last_layer) {
        reply.error(Errno::ENOENT_);
        return;
    }

    const int wd_fd = inner->workdir_fd;
    auto claim = claim_wd_name<void>(
        inner->wd_counter, [&](std::string_view c) { return sys::mkdirat(wd_fd, c, mode); });
    if (!claim) {
        reply.error(errno_from(claim.error()));
        return;
    }
    const std::string &wd_name = claim->name;

    if (*pnode_last_layer > 0) {
        auto fd = sys::safe_openat(inner->workdir_fd, wd_name, O_RDONLY | O_DIRECTORY, 0);
        if (fd) {
            (void)whiteout::set_fd_opaque(fd->as_raw_fd());
        }
    }

    // Mode and ACLs while the daemon still owns the directory (see
    // init_created_object).
    std::expected<void, FsError> init = [&]() -> std::expected<void, FsError> {
        auto fd = sys::safe_openat(inner->workdir_fd, wd_name, O_RDONLY | O_DIRECTORY, 0);
        if (!fd) {
            return std::unexpected(fd.error());
        }
        return inner->init_created_object(pnode_id, fd->as_raw_fd(), mode, umask, true, config);
    }();
    if (!init) {
        (void)sys::unlinkat(inner->workdir_fd, wd_name, AT_REMOVEDIR);
        reply.error(errno_from(init.error()));
        return;
    }

    const uint32_t host_uid = inner->map_uid(req.uid(), config);
    const uint32_t host_gid = inner->map_gid(req.gid(), config);
    (void)sys::fchownat(inner->workdir_fd, wd_name, host_uid, host_gid, AT_SYMLINK_NOFOLLOW);

    // Safely resolve destination parent for rename
    auto dst = sys::open_parent_safe_cstr(upper_fd, child_path);
    if (!dst) {
        (void)sys::unlinkat(inner->workdir_fd, wd_name, AT_REMOVEDIR);
        reply.error(errno_from(dst.error()));
        return;
    }
    auto [dst_guard, dst_dirfd, c_dst_name] = std::move(*dst);
    if (auto r = sys::renameat(inner->workdir_fd, wd_name, dst_dirfd, c_dst_name); !r) {
        if (r.error() == FsError{ENOTDIR}) {
            (void)sys::unlinkat(dst_dirfd, c_dst_name, 0);
            if (auto r2 = sys::renameat(inner->workdir_fd, wd_name, dst_dirfd, c_dst_name); !r2) {
                (void)sys::unlinkat(inner->workdir_fd, wd_name, AT_REMOVEDIR);
                reply.error(errno_from(r2.error()));
                return;
            }
        } else {
            (void)sys::unlinkat(inner->workdir_fd, wd_name, AT_REMOVEDIR);
            reply.error(errno_from(r.error()));
            return;
        }
    }
    (void)whiteout::delete_whiteout(upper_fd, std::optional<int>(dst_dirfd), pnode_path, name);

    auto registered = inner->stat_and_register_child(pnode_id, name, child_path, config);
    if (!registered) {
        reply.error(errno_from(registered.error()));
        return;
    }
    reply.entry(timeout(), registered->second, Generation(0));
}

// Create a symbolic link on the upper layer, through the workdir.
void OverlayFs::symlink(const Request &req, INodeNo parent, std::string_view link_name,
                        std::string_view target, ReplyEntry reply) {
    const auto pass = gate.enter();
    // fuser: symlink(&self, req, parent, link_name: &OsStr, target: &Path); the
    // adapter hands both as byte views, so the Rust `name` is link_name and the
    // Rust `link` is target here.
    const std::string_view name = link_name;
    const std::string_view link_bytes = target;
    // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
    [[maybe_unused]] auto held =
        quota::hold(quota::INODE_COST + static_cast<uint64_t>(name.size()) +
                    next_multiple_of(static_cast<uint64_t>(link_bytes.size()), 4096));
    if (!held) {
        reply.error(Errno::from_i32(held.error()));
        return;
    }
    if (whiteout_name(name)) {
        reply.error(Errno::EPERM_);
        return;
    }
    if (protected_new(static_cast<uint64_t>(parent), name, true)) {
        reply.error(Errno::EPERM_);
        return;
    }
    const uint64_t parent_ino = static_cast<uint64_t>(parent);
    LOG_DEBUG("symlink(parent={}, name={}, link={})", parent_ino, ovl::dbg(name),
              ovl::dbg(link_bytes));

    auto inner = this->inner.write();
    if (name.size() > inner->get_fs_namemax()) {
        reply.error(Errno::ENAMETOOLONG_);
        return;
    }

    if (auto eid = inner->do_lookup_file(parent_ino, name, config);
        eid && !inner->is_whiteout_or_missing(*eid)) {
        reply.error(Errno::EEXIST_);
        return;
    }

    auto prepared = inner->prepare_create_parent(parent_ino, name, config);
    if (!prepared) {
        reply.error(errno_from(prepared.error()));
        return;
    }
    const auto [pnode_id, pnode_path, upper_fd, child_path] = std::move(*prepared);

    // C++: Rust rejects a target holding a NUL byte inside cstr_bytes() with
    // EINVAL; the byte view reaches symlinkat() as it is, so the check is here.
    if (link_bytes.find('\0') != std::string_view::npos) {
        reply.error(Errno::EINVAL_);
        return;
    }
    const int wd_fd = inner->workdir_fd;
    auto claim = claim_wd_name<void>(inner->wd_counter, [&](std::string_view c) {
        return sys::symlinkat(link_bytes, wd_fd, c);
    });
    if (!claim) {
        reply.error(errno_from(claim.error()));
        return;
    }
    const std::string &c_wd = claim->name;

    const uint32_t host_uid = inner->map_uid(req.uid(), config);
    const uint32_t host_gid = inner->map_gid(req.gid(), config);
    (void)sys::fchownat(inner->workdir_fd, c_wd, host_uid, host_gid, AT_SYMLINK_NOFOLLOW);

    // Safely resolve destination parent for rename
    auto dst = sys::open_parent_safe_cstr(upper_fd, child_path);
    if (!dst) {
        (void)sys::unlinkat(inner->workdir_fd, c_wd, 0);
        reply.error(errno_from(dst.error()));
        return;
    }
    auto [dst_guard, dst_dirfd, c_dst_name] = std::move(*dst);
    if (auto r = sys::renameat(inner->workdir_fd, c_wd, dst_dirfd, c_dst_name); !r) {
        (void)sys::unlinkat(inner->workdir_fd, c_wd, 0);
        reply.error(errno_from(r.error()));
        return;
    }
    (void)whiteout::delete_whiteout(upper_fd, std::optional<int>(dst_dirfd), pnode_path, name);

    auto registered = inner->stat_and_register_child(pnode_id, name, child_path, config);
    if (!registered) {
        reply.error(errno_from(registered.error()));
        return;
    }
    reply.entry(timeout(), registered->second, Generation(0));
}

// A hard link to an entry that is on the upper layer.
// Rust: fn link(&self, _req: &Request, ino, newparent, newname, reply)
void OverlayFs::link(const Request & /*_req*/, INodeNo ino, INodeNo newparent,
                     std::string_view newname, ReplyEntry reply) {
    const auto pass = gate.enter();
    if (whiteout_name(newname) || protected_inode(static_cast<uint64_t>(ino)) ||
        protected_new(static_cast<uint64_t>(newparent), newname, false)) {
        reply.error(Errno::EPERM_);
        return;
    }
    const uint64_t ino_num = static_cast<uint64_t>(ino);
    const uint64_t newparent_num = static_cast<uint64_t>(newparent);
    LOG_DEBUG("link(ino={}, newparent={}, newname={})", ino_num, newparent_num, ovl::dbg(newname));

    auto inner = this->inner.write();
    if (newname.size() > inner->get_fs_namemax()) {
        reply.error(Errno::ENAMETOOLONG_);
        return;
    }

    auto src_id = inner->do_lookup_file(ino_num, std::nullopt, config);
    if (!src_id) {
        reply.error(Errno::ENOENT_);
        return;
    }
    if (auto r = inner->get_node_up(*src_id); !r) {
        reply.error(errno_from(r.error()));
        return;
    }

    auto dparent_id = inner->do_lookup_file(newparent_num, std::nullopt, config);
    if (!dparent_id) {
        reply.error(Errno::ENOENT_);
        return;
    }

    // Check if destination already exists
    if (auto dst_id = inner->do_lookup_file(newparent_num, newname, config);
        dst_id && !inner->is_whiteout_or_missing(*dst_id)) {
        reply.error(Errno::EEXIST_);
        return;
    }

    if (auto r = inner->get_node_up(*dparent_id); !r) {
        reply.error(errno_from(r.error()));
        return;
    }

    const std::string src_path = inner->node_path(*src_id);
    const std::string dparent_path = inner->node_path(*dparent_id);
    const int upper_fd = inner->layers[0].ds->root_fd();
    const std::string new_path = OverlayInner::child_path(dparent_path, newname);

    // Delete any whiteout at the destination
    (void)whiteout::delete_whiteout(upper_fd, std::nullopt, dparent_path, newname);

    // Safely resolve both source and destination parents
    auto src = sys::open_parent_safe_cstr(upper_fd, src_path);
    if (!src) {
        reply.error(errno_from(src.error()));
        return;
    }
    auto [src_guard, src_dirfd, c_old] = std::move(*src);
    auto dst = sys::open_parent_safe_cstr(upper_fd, new_path);
    if (!dst) {
        reply.error(errno_from(dst.error()));
        return;
    }
    auto [dst_guard, dst_dirfd, c_new_link] = std::move(*dst);
    if (auto r = sys::linkat(src_dirfd, c_old, dst_dirfd, c_new_link, 0); !r) {
        reply.error(errno_from(r.error()));
        return;
    }

    auto st = inner->layers[0].ds->statat(new_path, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS);
    if (!st) {
        reply.error(errno_from(st.error()));
        return;
    }

    auto created = inner->create_and_register_child(*dparent_id, newname, *st, false);
    if (!created) {
        reply.error(Errno::ENOMEM_);
        return;
    }
    inner->present_ids(*st, config);
    FileAttr attr = stat_to_attr(*st);
    attr.ino = INodeNo(created->second);
    reply.entry(timeout(), attr, Generation(0));
}

// Create a regular file and open it.
void OverlayFs::create(const Request &req, INodeNo parent, std::string_view name, uint32_t mode,
                       uint32_t umask, int32_t flags, ReplyCreate reply) {
    const auto pass = gate.enter();
    // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
    [[maybe_unused]] auto held =
        quota::hold(quota::INODE_COST + static_cast<uint64_t>(name.size()));
    if (!held) {
        reply.error(Errno::from_i32(held.error()));
        return;
    }
    if (whiteout_name(name)) {
        reply.error(Errno::EPERM_);
        return;
    }
    if (protected_new(static_cast<uint64_t>(parent), name, false)) {
        reply.error(Errno::EPERM_);
        return;
    }
    auto busy_hold = busy.hold();
    const uint64_t parent_ino = static_cast<uint64_t>(parent);
    LOG_DEBUG("create(parent={}, name={}, mode={})", parent_ino, ovl::dbg(name), rust_octal(mode));

    auto inner = this->inner.write();
    if (name.size() > inner->get_fs_namemax()) {
        reply.error(Errno::ENAMETOOLONG_);
        return;
    }

    bool is_whiteout = false;
    if (auto eid = inner->do_lookup_file(parent_ino, name, config)) {
        if (!inner->is_whiteout_or_missing(*eid)) {
            reply.error(Errno::EEXIST_);
            return;
        }
        is_whiteout = true;
    } else {
        // do_lookup_file returns None for whiteouts (they're in the
        // whiteout set, not as nodes). Check the set so the
        // whiteout-aware creation path handles on-disk cleanup.
        auto parent_id = inner->lookup_node_id(parent_ino);
        const OvlNode *p = parent_id ? inner->nodes.get(*parent_id) : nullptr;
        is_whiteout = p != nullptr && p->is_whiteout(name);
    }

    auto prepared = inner->prepare_create_parent(parent_ino, name, config);
    if (!prepared) {
        reply.error(errno_from(prepared.error()));
        return;
    }
    const auto [pnode_id, pnode_path, upper_fd, child_path] = std::move(*prepared);

    int open_flags = flags | O_CREAT | O_NOFOLLOW;
    open_flags &= ~O_DIRECT;
    if (config.writeback && !quota::active()) {
        if ((open_flags & O_ACCMODE) == O_WRONLY) {
            open_flags = (open_flags & ~O_ACCMODE) | O_RDWR;
        }
        open_flags &= ~O_APPEND;
    }

    // C++: ovl::sys::SafeFd has no default state (a SafeFd exists only once
    // openat2 returned it), so the Rust `let fd = if .. {..} else {..}` is a
    // std::optional filled in both branches.
    std::optional<sys::SafeFd> fd;
    if (!is_whiteout) {
        auto f = inner->layers[0].ds->openat(child_path, open_flags, mode);
        if (!f) {
            LOG_WARN("create({}, {}): openat failed: {}", parent_ino, ovl::dbg(name),
                     io_error_display(f.error().err));
            reply.error(errno_from(f.error()));
            return;
        }
        fd = std::move(*f);
    } else {
        const int wd_fd = inner->workdir_fd;
        auto claim = claim_wd_name<sys::SafeFd>(inner->wd_counter, [&](std::string_view c) {
            return sys::safe_openat(wd_fd, c, open_flags | O_EXCL, mode);
        });
        if (!claim) {
            reply.error(errno_from(claim.error()));
            return;
        }
        // Safely resolve destination parent for rename
        auto dst = sys::open_parent_safe_cstr(upper_fd, child_path);
        if (!dst) {
            (void)sys::unlinkat(inner->workdir_fd, claim->name, 0);
            reply.error(errno_from(dst.error()));
            return;
        }
        auto [dst_guard, dst_dirfd, c_dst_name] = std::move(*dst);
        if (auto r = sys::renameat(inner->workdir_fd, claim->name, dst_dirfd, c_dst_name); !r) {
            (void)sys::unlinkat(inner->workdir_fd, claim->name, 0);
            reply.error(errno_from(r.error()));
            return;
        }
        (void)whiteout::delete_whiteout(upper_fd, std::optional<int>(dst_dirfd), pnode_path, name);
        // The file claimed in the workdir is the created file: it was
        // opened with the caller's flags, and the rename keeps it open.
        // Reopening it with O_RDWR OR-ed into an O_WRONLY open gave
        // access mode 3 (neither read nor write): every write returned
        // EBADF whenever writeback had not already turned O_WRONLY
        // into O_RDWR (writeback is off with max_upper_bytes).
        fd = std::move(claim->value);
    }
    // Mode and ACLs while the daemon still owns the file (see
    // init_created_object), then the owner.
    if (auto r = inner->init_created_object(pnode_id, fd->as_raw_fd(), mode, umask, false, config);
        !r) {
        reply.error(errno_from(r.error()));
        return;
    }
    const uint32_t host_uid = inner->map_uid(req.uid(), config);
    const uint32_t host_gid = inner->map_gid(req.gid(), config);
    (void)sys::fchown(fd->as_raw_fd(), host_uid, host_gid);

    auto st = inner->layers[0].ds->fstat(fd->as_raw_fd(), child_path, STATX_BASIC_STATS);
    if (!st) {
        reply.error(errno_from(st.error()));
        return;
    }

    auto created = inner->create_and_register_child(pnode_id, name, *st, false);
    if (!created) {
        reply.error(Errno::ENOMEM_);
        return;
    }
    const uint64_t fuse_ino = created->second;
    inner->present_ids(*st, config);
    auto owned_fd = std::make_shared<sys::UniqueFd>(fd->into_owned());
    FileAttr attr = stat_to_attr(*st);
    attr.ino = INodeNo(fuse_ino);
    FopenFlags fuse_flags;
    if (config.timeout > 0.0) {
        fuse_flags |= FopenFlags::FOPEN_KEEP_CACHE;
    }

    // C++: Rust defect (overlay.rs 04ca1ff) fixed here -- the create reply
    // granted passthrough without asking may_passthrough, so a file created
    // under max_upper_bytes was written through a backing file and its
    // growth never reached the meter (tests/test-max-upper.sh case 1, as
    // root). The decision is the open path's, made once in may_passthrough.
    if (inner->may_passthrough(created->first, config) &&
        passthrough_enabled.load(std::memory_order_relaxed)) {
        auto backing = reply.open_backing(owned_fd->as_raw_fd());
        if (backing) {
            const uint64_t fh = next_fh.fetch_add(1, std::memory_order_relaxed);
            auto backing_id = std::make_shared<BackingId>(std::move(*backing));
            {
                std::lock_guard lk(inode_backings_mutex);
                inode_backings.insert_or_assign(fuse_ino, std::pair(backing_id, size_t{1}));
            }
            busy_hold.keep();
            {
                std::lock_guard lk(open_files_mutex);
                open_files.insert_or_assign(fh, OpenFile{owned_fd, fuse_ino});
            }
            {
                std::lock_guard lk(fh_to_ino_mutex);
                fh_to_ino.insert_or_assign(fh, fuse_ino);
            }
            // FOPEN_KEEP_CACHE is incompatible with passthrough
            reply.created_passthrough(timeout(), attr, Generation(0), FileHandle(fh), FopenFlags(),
                                      *backing_id);
            return;
        }
        LOG_INFO("passthrough disabled at runtime (create): {}", backing.error().to_string());
        passthrough_enabled.store(false, std::memory_order_relaxed);
        STAT_PASSTHROUGH.store(false, std::memory_order_relaxed);
    }

    const uint64_t fh = alloc_fh(std::move(owned_fd), fuse_ino, busy_hold);
    reply.created(timeout(), attr, Generation(0), FileHandle(fh), fuse_flags);
}

} // namespace ovl
