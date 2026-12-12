// SPDX-License-Identifier: GPL-2.0-or-later
//
// Translation of fuser 0.17 request.rs: RequestWithSender, its construction
// from a kernel packet, and dispatch to the Filesystem.
//
// The order of the arms, of the checks inside an arm, and of the arguments of
// every Filesystem call is fuser's (request.rs 106-548), so a divergence found
// later can be read against the Rust line range.

#include "fuse/request.hpp"

#include <exception>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "fuse/ll/mod.hpp"
#include "fuse/ll/request.hpp"
#include "fuse/notify.hpp"
#include "fuse/reply.hpp"
#include "fuse/session.hpp"
#include "log.hpp"

namespace ovl::fuse {

// fuser: RequestWithSender::new (request.rs 43-53)
std::optional<RequestWithSender> RequestWithSender::from_bytes(ChannelSender ch,
                                                               std::string_view data) {
    // fuser: ll::AnyRequest::try_from(data), and on error `error!("{err}")`
    // followed by None.
    std::expected<ll::AnyRequest, ll::RequestError> request = ll::any_request_from(data);
    if (!request.has_value()) {
        LOG_ERROR("{}", request.error().format());
        return std::nullopt;
    }
    return RequestWithSender(std::move(ch), *request);
}

// fuser: RequestWithSender::dispatch (request.rs 58-65)
//
// C++ deviation, PLAN rule "the FUSE dispatch layer catches everything and
// answers" (fuser relies on Rust's panic/abort: a failing allocation in a
// filesystem call ends the process, which for a FUSE daemon means the mounted
// filesystem is gone for every container using it, AGENTS.md "No crashes").
// Nothing below may leave this function: an exception that gets past it would
// pass the worker's loop and reach the pthread entry point, where it is
// std::terminate. Every allocation the request's handling makes -- the
// overlay's paths, the reply payloads, the directory buffers, the log records
// -- is inside this one try.
void RequestWithSender::dispatch(const SessionEventLoop &se) const {
    const detail::ReplyInFlight in_flight;
    try {
        LOG_DEBUG("{} thread={}", ll::format(request), se.thread_name);
        auto result = dispatch_req(se);
        if (!result.has_value()) {
            ReplyRaw(request.unique().v, ch_).send_ll(ll::ResponseErrno(result.error()));
            return;
        }
        if (result->has_value()) {
            ReplyRaw(request.unique().v, ch_).send_ll(**result);
        }
    } catch (const std::bad_alloc &) {
        // The client asked for something the daemon could not make room for:
        // ENOMEM, as the kernel's own ENOMEM for a failed allocation.
        LOG_ERROR("request {}: out of memory while handling it", request.unique().v);
        reply_failed(ll::Errno::ENOMEM_);
    } catch (const std::exception &e) {
        LOG_ERROR("request {}: {} while handling it", request.unique().v, e.what());
        reply_failed(ll::Errno::EIO_);
    } catch (...) {
        LOG_ERROR("request {}: unknown exception while handling it", request.unique().v);
        reply_failed(ll::Errno::EIO_);
    }
}

// The error answer of dispatch()'s catch: see detail::reply_in_flight. The
// send itself allocates nothing (ReplySender is a shared_ptr copy, and
// with_iovec of a ResponseErrno is a 16-byte header in an inline IosliceSink),
// so it works while memory is still short; the log macro degrades instead of
// throwing (log.hpp).
void RequestWithSender::reply_failed(ll::Errno err) const {
    if (detail::reply_in_flight) {
        return;
    }
    ReplyRaw(request.unique().v, ch_).send_ll(ll::ResponseErrno(err));
}

// fuser: RequestWithSender::dispatch_req (request.rs 67-550)
std::expected<std::optional<ll::ResponseData>, ll::Errno>
RequestWithSender::dispatch_req(const SessionEventLoop &se) const {
    const std::expected<ll::Operation, ll::RequestError> parsed = request.operation();
    if (!parsed.has_value()) {
        return std::unexpected(ll::Errno::ENOSYS_);
    }
    const ll::Operation &op = *parsed;

    // Implement allow_root & access check for auto_unmount
    const uint32_t uid = request.uid();
    if ((se.allowed == SessionACL::RootAndOwner && uid != se.session_owner && uid != 0) ||
        (se.allowed == SessionACL::Owner && uid != se.session_owner)) {
        // Only allow operations that the kernel may issue without a uid set
        const bool allowed = std::holds_alternative<ll::Init>(op.payload) ||
                             std::holds_alternative<ll::Destroy>(op.payload) ||
                             std::holds_alternative<ll::Read>(op.payload) ||
                             std::holds_alternative<ll::ReadDir>(op.payload) ||
                             std::holds_alternative<ll::BatchForget>(op.payload) ||
                             std::holds_alternative<ll::Forget>(op.payload) ||
                             std::holds_alternative<ll::Write>(op.payload) ||
                             std::holds_alternative<ll::FSync>(op.payload) ||
                             std::holds_alternative<ll::FSyncDir>(op.payload) ||
                             std::holds_alternative<ll::Release>(op.payload) ||
                             std::holds_alternative<ll::ReleaseDir>(op.payload) ||
                             std::holds_alternative<ll::ReadDirPlus>(op.payload);
        if (!allowed) {
            return std::unexpected(ll::Errno::EACCES_);
        }
    }

    // fuser: `let Some(filesystem) = &se.filesystem.fs else { .. }`; here the
    // session lends the loop its one holder by pointer (session.hpp: the loop
    // borrows, Session::run destroys exactly once).
    Filesystem *filesystem = (se.filesystem != nullptr) ? se.filesystem->fs : nullptr;
    if (filesystem == nullptr) {
        // This is handled before dispatch call.
        LOG_ERROR("bug: filesystem must be initialized in dispatch_req");
        return std::unexpected(ll::Errno::EIO_);
    }

    if (const auto *x = std::get_if<ll::Lookup>(&op.payload)) {
        filesystem->lookup(request_header(), request.nodeid(), x->name(), reply<ReplyEntry>());
    } else if (const auto *x = std::get_if<ll::Forget>(&op.payload)) {
        filesystem->forget(request_header(), request.nodeid(), x->nlookup()); // no reply
    } else if (const auto *x = std::get_if<ll::GetAttr>(&op.payload)) {
        filesystem->getattr(request_header(), request.nodeid(), x->file_handle(),
                            reply<ReplyAttr>());
    } else if (const auto *x = std::get_if<ll::SetAttr>(&op.payload)) {
        filesystem->setattr(request_header(), request.nodeid(), x->mode(), x->uid(), x->gid(),
                            x->size(), x->atime(), x->mtime(), x->ctime(), x->file_handle(),
                            x->crtime(), x->chgtime(), x->bkuptime(), x->flags(),
                            reply<ReplyAttr>());
    } else if (std::holds_alternative<ll::ReadLink>(op.payload)) {
        filesystem->readlink(request_header(), request.nodeid(), reply<ReplyData>());
    } else if (const auto *x = std::get_if<ll::MkNod>(&op.payload)) {
        filesystem->mknod(request_header(), request.nodeid(), x->name(), x->mode(), x->umask(),
                          x->rdev(), reply<ReplyEntry>());
    } else if (const auto *x = std::get_if<ll::MkDir>(&op.payload)) {
        filesystem->mkdir(request_header(), request.nodeid(), x->name(), x->mode(), x->umask(),
                          reply<ReplyEntry>());
    } else if (const auto *x = std::get_if<ll::Unlink>(&op.payload)) {
        filesystem->unlink(request_header(), request.nodeid(), x->name(), reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::RmDir>(&op.payload)) {
        filesystem->rmdir(request_header(), request.nodeid(), x->name(), reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::SymLink>(&op.payload)) {
        filesystem->symlink(request_header(), request.nodeid(), x->link_name(), x->target(),
                            reply<ReplyEntry>());
    } else if (const auto *x = std::get_if<ll::Rename>(&op.payload)) {
        filesystem->rename(request_header(), request.nodeid(), x->src().name, x->dest().dir,
                           x->dest().name, RenameFlags{}, reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::Link>(&op.payload)) {
        filesystem->link(request_header(), x->inode_no(), request.nodeid(), x->dest().name,
                         reply<ReplyEntry>());
    } else if (const auto *x = std::get_if<ll::Open>(&op.payload)) {
        filesystem->open(request_header(), request.nodeid(), x->flags(), reply<ReplyOpen>());
    } else if (const auto *x = std::get_if<ll::Read>(&op.payload)) {
        const std::expected<uint64_t, ll::Errno> offset = x->offset();
        if (!offset.has_value()) {
            return std::unexpected(offset.error());
        }
        filesystem->read(request_header(), request.nodeid(), x->file_handle(), *offset, x->size(),
                         x->flags(), x->lock_owner(), reply<ReplyData>());
    } else if (const auto *x = std::get_if<ll::Write>(&op.payload)) {
        const std::expected<uint64_t, ll::Errno> offset = x->offset();
        if (!offset.has_value()) {
            return std::unexpected(offset.error());
        }
        const std::string_view data = x->data();
        filesystem->write(request_header(), request.nodeid(), x->file_handle(), *offset,
                          data.data(), data.size(), x->write_flags(), x->flags(), x->lock_owner(),
                          reply<ReplyWrite>());
    } else if (const auto *x = std::get_if<ll::Flush>(&op.payload)) {
        filesystem->flush(request_header(), request.nodeid(), x->file_handle(), x->lock_owner(),
                          reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::Release>(&op.payload)) {
        filesystem->release(request_header(), request.nodeid(), x->file_handle(), x->flags(),
                            x->lock_owner(), x->flush(), reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::FSync>(&op.payload)) {
        filesystem->fsync(request_header(), request.nodeid(), x->file_handle(), x->fdatasync(),
                          reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::OpenDir>(&op.payload)) {
        filesystem->opendir(request_header(), request.nodeid(), x->flags(), reply<ReplyOpen>());
    } else if (const auto *x = std::get_if<ll::ReadDir>(&op.payload)) {
        filesystem->readdir(request_header(), request.nodeid(), x->file_handle(), x->offset(),
                            reply_sized<ReplyDirectory>(static_cast<size_t>(x->size())));
    } else if (const auto *x = std::get_if<ll::ReleaseDir>(&op.payload)) {
        filesystem->releasedir(request_header(), request.nodeid(), x->file_handle(), x->flags(),
                               reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::FSyncDir>(&op.payload)) {
        filesystem->fsyncdir(request_header(), request.nodeid(), x->file_handle(), x->fdatasync(),
                             reply<ReplyEmpty>());
    } else if (std::holds_alternative<ll::StatFs>(op.payload)) {
        filesystem->statfs(request_header(), request.nodeid(), reply<ReplyStatfs>());
    } else if (const auto *x = std::get_if<ll::SetXAttr>(&op.payload)) {
        const std::string_view value = x->value();
        filesystem->setxattr(request_header(), request.nodeid(), x->name(), value.data(),
                             value.size(), x->flags(), x->position(), reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::GetXAttr>(&op.payload)) {
        filesystem->getxattr(request_header(), request.nodeid(), x->name(), x->size_u32(),
                             reply<ReplyXattr>());
    } else if (const auto *x = std::get_if<ll::ListXAttr>(&op.payload)) {
        filesystem->listxattr(request_header(), request.nodeid(), x->size(), reply<ReplyXattr>());
    } else if (const auto *x = std::get_if<ll::RemoveXAttr>(&op.payload)) {
        filesystem->removexattr(request_header(), request.nodeid(), x->name(), reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::Access>(&op.payload)) {
        filesystem->access(request_header(), request.nodeid(), x->mask(), reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::Create>(&op.payload)) {
        filesystem->create(request_header(), request.nodeid(), x->name(), x->mode(), x->umask(),
                           x->flags(), reply<ReplyCreate>());
    } else if (const auto *x = std::get_if<ll::GetLk>(&op.payload)) {
        const ll::Lock lock = x->lock();
        filesystem->getlk(request_header(), request.nodeid(), x->file_handle(), x->lock_owner(),
                          lock.range.first, lock.range.second, lock.typ, lock.pid,
                          reply<ReplyLock>());
    } else if (const auto *x = std::get_if<ll::SetLk>(&op.payload)) {
        const ll::Lock lock = x->lock();
        filesystem->setlk(request_header(), request.nodeid(), x->file_handle(), x->lock_owner(),
                          lock.range.first, lock.range.second, lock.typ, lock.pid, x->sleep(),
                          reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::BMap>(&op.payload)) {
        filesystem->bmap(request_header(), request.nodeid(), x->block_size(), x->block(),
                         reply<ReplyBmap>());
    } else if (const auto *x = std::get_if<ll::IoCtl>(&op.payload)) {
        if (x->unrestricted()) {
            return std::unexpected(ll::Errno::ENOSYS_);
        }
        const std::string_view in_data = x->in_data();
        filesystem->ioctl(request_header(), request.nodeid(), x->file_handle(), x->flags(),
                          x->command(), in_data.data(), in_data.size(), x->out_size(),
                          reply<ReplyIoctl>());
    } else if (const auto *x = std::get_if<ll::Poll>(&op.payload)) {
        PollNotifier ph(se.ch.sender(), x->kernel_handle());
        filesystem->poll(request_header(), request.nodeid(), x->file_handle(), ph, x->events(),
                         x->flags(), reply<ReplyPoll>());
    } else if (std::holds_alternative<ll::NotifyReply>(op.payload)) {
        // TODO: handle FUSE_NOTIFY_REPLY
        return std::unexpected(ll::Errno::ENOSYS_);
    } else if (const auto *x = std::get_if<ll::BatchForget>(&op.payload)) {
        const std::string_view nodes = x->nodes();
        filesystem->batch_forget(request_header(),
                                 ForgetOne::slice_from_inner(
                                     reinterpret_cast<const ll::fuse_forget_one *>(nodes.data())),
                                 nodes.size() / sizeof(ll::fuse_forget_one)); // no reply
    } else if (const auto *x = std::get_if<ll::FAllocate>(&op.payload)) {
        const std::expected<uint64_t, ll::Errno> offset = x->offset();
        if (!offset.has_value()) {
            return std::unexpected(offset.error());
        }
        const std::expected<uint64_t, ll::Errno> len = x->len();
        if (!len.has_value()) {
            return std::unexpected(len.error());
        }
        filesystem->fallocate(request_header(), request.nodeid(), x->file_handle(), *offset, *len,
                              x->mode(), reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::ReadDirPlus>(&op.payload)) {
        filesystem->readdirplus(request_header(), request.nodeid(), x->file_handle(), x->offset(),
                                reply_sized<ReplyDirectoryPlus>(static_cast<size_t>(x->size())));
    } else if (const auto *x = std::get_if<ll::Rename2>(&op.payload)) {
        filesystem->rename(request_header(), x->from_name().dir, x->from_name().name, x->to().dir,
                           x->to().name, x->flags(), reply<ReplyEmpty>());
    } else if (const auto *x = std::get_if<ll::Lseek>(&op.payload)) {
        filesystem->lseek(request_header(), request.nodeid(), x->file_handle(), x->offset(),
                          x->whence(), reply<ReplyLseek>());
    } else if (const auto *x = std::get_if<ll::CopyFileRange>(&op.payload)) {
        const std::expected<ll::CopyFileRangeFile, ll::Errno> src = x->src();
        if (!src.has_value()) {
            return std::unexpected(src.error());
        }
        const std::expected<ll::CopyFileRangeFile, ll::Errno> dest = x->dest();
        if (!dest.has_value()) {
            return std::unexpected(dest.error());
        }
        const ll::CopyFileRangeFile i = *src;
        const ll::CopyFileRangeFile o = *dest;
        filesystem->copy_file_range(request_header(), i.inode, i.file_handle, i.offset, o.inode,
                                    o.file_handle, o.offset, x->len(), x->flags(),
                                    reply<ReplyWrite>());
    } else if (std::holds_alternative<ll::Init>(op.payload)) {
        // Filesystem initialization - should not happen after handshake completed
        LOG_ERROR("Unexpected FUSE_INIT after handshake completed");
        return std::unexpected(ll::Errno::EIO_);
    } else if (std::holds_alternative<ll::Destroy>(op.payload)) {
        // This is handled before dispatch call.
        return std::unexpected(ll::Errno::EIO_);
    } else if (std::holds_alternative<ll::Interrupt>(op.payload)) {
        // TODO: handle FUSE_INTERRUPT
        return std::unexpected(ll::Errno::ENOSYS_);
    } else if (std::holds_alternative<ll::CuseInit>(op.payload)) {
        // TODO: handle CUSE_INIT
        return std::unexpected(ll::Errno::ENOSYS_);
    }
    return std::optional<ll::ResponseData>{};
}

} // namespace ovl::fuse
