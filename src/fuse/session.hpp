// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 session.rs: Session, BackgroundSession, SessionACL,
// SessionUnmounter and the per-thread SessionEventLoop. The INIT handshake of
// session.rs 332-475 lives in session.cpp.
//
// Differences from the libfuse3 adapter this replaces, all because fuser's
// own protocol stack (ll/, channel, dev_fuse, mnt) now exists here:
//   - Session::run starts config.n_threads threads, each with its own Channel
//     (FUSE_DEV_IOC_CLONE when config.clone_fd), exactly session.rs 243-330;
//   - the INIT reply is fuser's own (ll::Init::reply), so every field of it —
//     minor 40, SPLICE_WRITE/MOVE/READ, max_write 16 MiB, max_pages 4096,
//     max_stack_depth — is the kernel's answer to fuser's config;
//   - destroy() runs on the filesystem when the loop ends (session.rs 321-329).
//
// Rust's generic Session<FS> is a non-template Session over Filesystem&: the
// filesystem is not owned (fuser's move of FS into the session becomes a
// lifetime rule: the caller keeps the object alive for the session's life;
// main.cpp declares OverlayFs before the Session and outlives it). The
// current public surface of Session in fuse.hpp (new_, open, notifier, as_fd,
// unmount, spawn, run, n_threads, BackgroundSession::guard.join) is kept, so
// main.cpp does not change.

#ifndef OVL_FUSE_SESSION_HPP
#define OVL_FUSE_SESSION_HPP

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// fuse.hpp includes this header (fuse.hpp 185) while it is itself being parsed
// from mnt/mount.hpp, so mnt/mount.hpp's declaration of namespace mnt::Mount is
// not reachable here yet. Declared before the include so that the include's
// own copy is the same declaration.
namespace ovl::fuse::mnt {
class Mount;
} // namespace ovl::fuse::mnt

#include "error.hpp"
#include "fuse/barrier.hpp"
#include "fuse/channel.hpp"
#include "fuse/dev_fuse.hpp"
#include "fuse/fuse.hpp" // Config, MountOption, SessionACL, Filesystem, INodeNo
#include "fuse/mnt/mount.hpp"
#include "fuse/notify.hpp"
#include "fuse/request_param.hpp" // fuser: crate::Request, passed to Filesystem::init
#include "log.hpp"

// fuser session.rs's `use crate::...`: the lib.rs types (Config, MountOption,
// SessionACL, Filesystem, KernelConfig, Request) are declared by fuse.hpp,
// dispatch's file that pulls the ported headers together. It is included by
// request.hpp below anyway; this keeps the dependency explicit.

namespace ovl::fuse {

class SessionUnmounter;
class BackgroundSession;
// fuser session.rs 511-518: the per-thread loop state.
struct SessionEventLoop;

// fuser session.rs 56-66: SessionACL, how requests are filtered based on the
// calling UID. Declared in fuse.hpp (owner: dispatch), next to Config, which
// holds one and whose default initializer names SessionACL::Owner; this header
// uses that definition and does not repeat it.

// fuser session.rs 68-79 SessionACL::to_mount_option is declared and defined
// by mnt (mnt/mount_options.hpp/.cpp, fuser mnt/mount_options.rs); this header
// does not repeat it.

// fuser session.rs 81-99: FilesystemHolder<FS>, "Calls `destroy` on drop."
// Rust owns the filesystem inside the session; here the session only borrows
// it and calls destroy() once when the loop ends.
struct FilesystemHolder {
    // fuser: Option<FS>: None after destroy called. The ADDRESS of the
    // filesystem as a value (dispatch's file of 2026-12-17: `FilesystemHolder{,fs}`
    // is built by dispatch's own code), so Filesystem must be complete when a
    // holder is constructed from a Filesystem value.
    Filesystem *fs = nullptr;

    FilesystemHolder() = default; // the None state: nothing to destroy
    FilesystemHolder(Filesystem &filesystem) : fs(&filesystem) {} // fuser: Some(FS)
    explicit FilesystemHolder(Filesystem *filesystem) : fs(filesystem) {}
    // C++ deviation (measured defect, mnt's log): a user-declared destructor
    // suppresses the implicit move operations, so every Session value that was
    // moved (Session::new_'s `return session;` into std::expected) COPIED the
    // holder and the temporary's destructor called destroy() before init(),
    // and again at every exit. Rust's FilesystemHolder lives once inside
    // Arc<FilesystemHolder> and its Drop destroys once. Copies are therefore
    // deleted; a move transfers the pointer and leaves the source empty, so
    // exactly one holder ever destroys the filesystem -- Session::run's
    // explicit destroy() is the one fuser makes (session.rs 321-327).
    FilesystemHolder(const FilesystemHolder &) = delete;
    FilesystemHolder &operator=(const FilesystemHolder &) = delete;
    FilesystemHolder(FilesystemHolder &&other) noexcept : fs(std::exchange(other.fs, nullptr)) {}
    FilesystemHolder &operator=(FilesystemHolder &&other) noexcept {
        if (this != &other) {
            destroy();
            fs = std::exchange(other.fs, nullptr);
        }
        return *this;
    }
    // fuser: FilesystemHolder::destroy(): `if let Some(mut fs) = self.fs.take()
    // { fs.destroy() }`, i.e. the Option is taken before the call.
    void destroy();
    // fuser: impl Drop for FilesystemHolder { self.destroy() }
    ~FilesystemHolder() { destroy(); }
};

// fuser session.rs 95-121: `struct UmountOnDrop { mount: Arc<Mutex<Option<Mount>>> }`,
// "Dropping this unmounts."
//
// C++ deviation: mnt's Mount is move-only (fuser's Mount is too, but Rust
// reaches it through an Arc), so the Arc<Mutex<>> becomes a std::shared_ptr:
// the Session, its SessionUnmounter and the BackgroundSession hold one
// reference each, and Rust's "take the Option under the lock, then unmount"
// becomes exchange() below -- the one caller that wins the exchange unmounts.
struct UmountOnDrop {
    std::shared_ptr<mnt::Mount> mount;

    // C++ deviation (measured defect): a user-declared destructor suppresses
    // the implicit move operations, so a copied temporary used to run ~UmountOnDrop
    // at the end of the full expression and unmount the filesystem that
    // Session::new_ had just mounted (the INIT handshake then read ENODEV).
    // Rust's UmountOnDrop is movable and its Drop takes the Option; the value
    // semantics here are explicit: copies are FORBIDDEN (a copy that dies
    // unmounts), moves transfer the mount with exchange() and leave the source
    // empty, and move-assignment unmounts what this value held, as Rust does.
    UmountOnDrop() = default;
    explicit UmountOnDrop(std::shared_ptr<mnt::Mount> m) : mount(std::move(m)) {}
    UmountOnDrop(const UmountOnDrop &) = delete;
    UmountOnDrop &operator=(const UmountOnDrop &) = delete;
    UmountOnDrop(UmountOnDrop &&other) noexcept : mount(std::exchange(other.mount, nullptr)) {}
    UmountOnDrop &operator=(UmountOnDrop &&other) noexcept {
        if (this != &other) {
            (void)umount();
            mount = std::exchange(other.mount, nullptr);
        }
        return *this;
    }

    // fuser UmountOnDrop::umount: `if let Some(mount) = self.mount.lock().take() {
    // mount.umount()? }`. Returns the umount result plus the mount it took
    // (empty when there was none, or when another caller had already taken it).
    std::expected<void, std::string> umount();
    // fuser: impl Drop for UmountOnDrop: umount, and only a warning on failure
    // -- "Failed to umount filesystem: {}".
    ~UmountOnDrop() {
        if (auto res = umount(); !res.has_value()) {
            LOG_WARN("Failed to umount filesystem: {}", res.error());
        }
    }
};

// fuser session.rs 123-141: the session data structure.
class Session {
public:
    // fuser: Session::new(filesystem, mountpoint, options) -> io::Result<Session>.
    // Err: the text main.rs logs after "mount failed: ".
    static std::expected<Session, std::string> new_(Filesystem &fs, std::string_view mountpoint,
                                                    const Config &config);
    // The same under fuser's name (a C++ `new` operator cannot be a function
    // name; main.rs uses new_).
    static std::expected<Session, std::string> open(Filesystem &fs, std::string_view mountpoint,
                                                    const Config &config) {
        return new_(fs, mountpoint, config);
    }
    // fuser: Session::from_fd(filesystem, fd, acl, config): wrap an existing
    // /dev/fuse descriptor; nothing is mounted.
    static std::expected<Session, std::string> from_fd(Filesystem &fs, DevFuse device,
                                                       SessionACL acl, Config config);

    ~Session();
    Session(Session &&other) noexcept;
    Session &operator=(Session &&other) noexcept;
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    // fuser: Session::spawn(): the loop in a background thread; dropping the
    // BackgroundSession handle unmounts.
    std::expected<BackgroundSession, std::string> spawn();
    // fuser: Session::run(): the loop in this thread, to its end.
    std::expected<void, std::string> run();
    // fuser: Session::unmount()
    std::expected<void, std::string> unmount();
    // fuser: Session::unmount_callable()
    SessionUnmounter unmount_callable();
    // fuser: Session::notifier()
    Notifier notifier() const { return Notifier(session_channel_.sender()); }
    // Not fuser: see fuse/barrier.hpp. Shared: it outlives the Session's moves.
    std::shared_ptr<RequestBarrier> barrier() const { return barrier_; }
    // Rust: AsFd for Session: the channel's descriptor.
    int as_fd() const { return session_channel_.as_fd(); }

    // Not fuser (the adapter's accessor main.cpp uses nowhere): the configured
    // thread count, config.n_threads.unwrap_or(1).
    size_t n_threads() const { return config_.n_threads.value_or(1); }

private:
    friend class BackgroundSession;
    friend struct SessionEventLoop;
    Session() = default;

    std::expected<void, std::string> handshake();

    // fuser session.rs 125-141, same fields. The holder is shared with the
    // detached workers (see SessionEventLoop::filesystem).
    std::shared_ptr<FilesystemHolder> filesystem_;
    Channel session_channel_;
    UmountOnDrop mount_;
    SessionACL allowed_ = SessionACL::Owner;
    uint32_t session_owner_ = 0;
    std::optional<Version> proto_version_;
    Config config_;
    std::shared_ptr<RequestBarrier> barrier_;
};

// fuser session.rs 495-509: a thread-safe handle that can unmount the
// filesystem.
class SessionUnmounter {
public:
    explicit SessionUnmounter(std::shared_ptr<mnt::Mount> mount) : mount_(std::move(mount)) {}

    // fuser: SessionUnmounter::unmount(mut self)
    std::expected<void, std::string> unmount();

private:
    std::shared_ptr<mnt::Mount> mount_;
};

// fuser session.rs 511-553: one event loop thread's state (session.rs defines
// it after Session and SessionUnmounter; so does this header).
struct SessionEventLoop {
    // fuser: SessionEventLoop { thread_name, filesystem: filesystem.clone(), ch,
    // allowed, session_owner }. The holder is the same one shared_ptr the
    // Session holds: Rust's Arc<FilesystemHolder> clone.
    SessionEventLoop(std::string name, Channel channel, std::shared_ptr<FilesystemHolder> holder,
                     SessionACL acl, uint32_t owner, FuseReadBuf receive_buffer = FuseReadBuf())
        : thread_name(std::move(name)), ch(std::move(channel)), filesystem(std::move(holder)),
          allowed(acl), session_owner(owner), read_buf(std::move(receive_buffer)) {}

    // Cache thread name for faster `debug!`.
    std::string thread_name;
    Channel ch;
    // fuser: `filesystem: Arc<FilesystemHolder<FS>>` -- a SHARED reference.
    // The session and every loop hold the ONE holder through a shared_ptr, so
    // a detached worker (fuser session.rs 288-304: a failed spawn drops the
    // JoinHandles of the workers already started) keeps the holder and its
    // filesystem alive; destroy() runs exactly once, when the last reference
    // drops. Earlier shapes were measured defects: each loop OWNING a
    // FilesystemHolder called destroy() 9 times at unmount against the
    // oracle's 1, and a non-owning `FilesystemHolder *` let a detached worker
    // read the holder inside the destroyed Session (prlimit --as: empty
    // worker names, binary garbage inside a log record, SIGSEGV --
    // reports/logflip.md).
    // request.cpp reads it as `se.filesystem` (nullptr or a valid holder).
    std::shared_ptr<FilesystemHolder> filesystem;
    SessionACL allowed = SessionACL::Owner;
    uint32_t session_owner = 0;
    // fuser allocates the receive buffer inside event_loop(); here the pool
    // loop allocates it before the thread exists (see Session::run) and the
    // loop only slices it.
    FuseReadBuf read_buf;
    // Not fuser: the session's barrier and this loop's place in it; none in the
    // unit tests' loops.
    std::shared_ptr<RequestBarrier> barrier;
    size_t index = 0;

    // fuser: SessionEventLoop::event_loop(): requests from the kernel until
    // the connection ends.
    std::expected<void, std::string> event_loop();

    // fuser: the loop's `ch` is also the session-level reply channel of
    // session.rs 374-378 and 533-535 (ReplyRaw::new(unique,
    // ReplySender::Channel(..))); it is public above, and request.cpp /
    // session.cpp reach it as se.ch.sender(). No extra member.

    // fuser: SessionEventLoop is built with all five fields at once; the
    // default state exists for the fixtures that fill them one by one
    // (tests/unit/fuse_request_test.cpp) and means "no filesystem".
    SessionEventLoop() = default;
};

// fuser session.rs 555-591: "The background session data structure", returned by
// Session::spawn(). It owns the loop thread's handle, a sender for Notifiers
// and the mount (so that dropping it, or umount_and_join, unmounts).
class BackgroundSession {
public:
    // fuser: `pub guard: JoinHandle<io::Result<()>>`. join(): Ok(Ok(())) when
    // the loop ended cleanly, Ok(Err(e)) for a loop error, Err for a panicked
    // thread.
    struct Guard {
        // C++: the JoinHandle's io::Result lives in a State the Guard shares
        // with the thread; State is defined in session.cpp.
        struct State;
        std::shared_ptr<State> state;
        std::expected<void, std::string> join();
    };

    BackgroundSession() = default;
    BackgroundSession(BackgroundSession &&) noexcept = default;
    BackgroundSession &operator=(BackgroundSession &&) noexcept = default;

    // fuser: BackgroundSession::umount_and_join(mut self)
    std::expected<void, std::string> umount_and_join();
    // fuser: BackgroundSession::notifier()
    Notifier notifier() const;
    // fuser: BackgroundSession::join(self)
    std::expected<void, std::string> join() { return guard.join(); }

    // fuser's public field `guard`
    Guard guard;

private:
    friend class Session;
    // fuser: `sender: ChannelSender` -- "Object for creating Notifiers for
    // client use"; empty only for a default-constructed value.
    ChannelSender sender_;
    // fuser: `mount: Option<Mount>` -- "Ensures the filesystem is unmounted
    // when the session ends". Rust's take() of the Option is the exchange() in
    // the destructor: a shared_ptr holding the last reference unmounts when IT
    // is destroyed (UmountOnDrop's drop, or the last join).
    std::shared_ptr<mnt::Mount> mount_;
};

} // namespace ovl::fuse

#endif // OVL_FUSE_SESSION_HPP
