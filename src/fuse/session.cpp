// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser 0.17 session.rs: mount, INIT handshake, the per-thread
// read/dispatch loop, unmount. Function by function in the Rust order
// (FilesystemHolder, UmountOnDrop, Session::new/from_fd/spawn/run/handshake/
// unmount/notifier, SessionUnmounter, SessionEventLoop::event_loop,
// BackgroundSession).
//
// The protocol stack below the session is fuser's own and is called, not
// re-implemented: ll::Request (parse), Channel (read), the dispatch of
// request.hpp, mnt::Mount.
//
// C++ deviation: the header-only replies of the handshake (the INIT payload
// wrapped in fuse_out_header, the errno of a non-INIT request before INIT, of
// an ABI before 7.6 and of a failed init, and the empty DESTROY reply) are
// built here with response_header() instead of ll::ReplyRaw::send_ll, which
// llreply owns for the regular replies. session.rs builds them through the
// same two pieces (`ResponseData::new_data`/`ResponseErrno` handed to
// `ReplyRaw::send_ll`); ll/reply.rs 36-61 fixes the bytes: len, the NEGATED
// errno (0 for data), unique. The INIT payload itself is ll::Init::reply.

#include "fuse/session.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <format>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <cerrno>
#include <cstdlib>

#include <malloc.h>
#include <pthread.h>
#include <unistd.h>

#include "fuse/fuse.hpp" // Request, KernelConfig
#include "fuse/ll/fuse_abi.hpp"
#include "fuse/ll/reply.hpp" // ll::ResponseData (owner: llreply)
#include "fuse/notify.hpp"
#include "fuse/read_buf.hpp"
#include "fuse/request.hpp" // RequestWithSender (owner: dispatch)
#include "log.hpp"

namespace ovl::fuse {

// fuser session.rs 555-591: BackgroundSession's thread handle (Rust's
// JoinHandle<io::Result<()>> plus the outcome the C++ side reads back).
struct BackgroundSession::Guard::State {
    // The thread that runs Session::run(). Rust's JoinHandle owns it.
    std::thread thread;
    // The guard's own shared_ptr to this state; the thread cannot capture the
    // shared_ptr that owns it (the lambda would keep the object it runs on
    // alive), so the Guard copies its pointer here after spawning.
    std::shared_ptr<State> self;
    std::mutex lock;
    bool finished = false;
    // The loop's Err, as Rust's JoinHandle<io::Result<()>> returns it.
    std::string error;
};

namespace {
std::string message(const std::string &text) { return text; }

// The text of a failure caused by a failed allocation. Thirteen characters,
// so building the std::string stays inside the small-string buffer and does
// not allocate: a record that describes an exhausted allocator must survive
// the exhaustion (Session::run's and the worker's catch blocks store it).
inline constexpr std::string_view kOutOfMemory = "out of memory";

// The same, for a mount that failed for a reason other than exhaustion.
inline constexpr std::string_view kMountFailed = "mount failed";

// The same, for an event loop (or the session) that ended on some other
// exception; the exception's own text is logged, not recorded here.
inline constexpr std::string_view kLoopFailed = "loop failed";

// Send BYTES on the channel, as ll::ReplyRaw::send_ll does through the reply
// sender: one writev of the whole response. A failure is logged, not
// returned -- session.rs 374-378 and 470-471 have no error path for it either.
void send_bytes(const ChannelSender &sender, const std::string &bytes) {
    const struct iovec slice{const_cast<char *>(bytes.data()), bytes.size()};
    const std::span<const struct iovec> slices(&slice, 1);
    if (auto sent = sender.send(slices); !sent.has_value()) {
        // reply.rs 124-126: error!("Failed to send FUSE reply: {err}")
        LOG_ERROR("Failed to send FUSE reply: {}", sent.error().to_string());
    }
}

// ll/reply.rs 36-61: fuse_out_header { len: 16 + payload, error, unique } in
// front of the payload; `error` is 0 or the NEGATED errno.
std::string response_header(uint64_t unique, int32_t error, const char *payload,
                            size_t payload_len) {
    abi::fuse_out_header header{};
    header.unique = unique;
    header.error = error;
    header.len = static_cast<uint32_t>(sizeof(header) + payload_len);
    std::string bytes(reinterpret_cast<const char *>(&header), sizeof(header));
    if (payload_len > 0) {
        bytes.append(payload, payload_len);
    }
    return bytes;
}

// A data reply: ll::with_iovec (ll/reply.rs 37-49) builds the fuse_out_header
// AND the payload slices; this sends them in ONE writev, as fuser's
// ReplyRaw::send_ll does with the same with_iovec output.
void send_response(const ChannelSender &sender, uint64_t unique, const ll::Response &response) {
    ll::with_iovec(response, ll::RequestId(unique),
                   [&sender](std::span<const struct iovec> slices) {
                       if (auto sent = sender.send(slices); !sent.has_value()) {
                           // reply.rs 124-126: error!("Failed to send FUSE reply: {err}")
                           LOG_ERROR("Failed to send FUSE reply: {}", sent.error().to_string());
                       }
                   });
}

// ll/reply.rs ResponseErrno: header only, error = -errno.
std::string response_errno(uint64_t unique, int errno_positive) {
    return response_header(unique, -errno_positive, nullptr, 0);
}

// fuser: InitFlags::all() -- the union of every NAMED flag, bits 0..=42 (see
// init_flag_name below; bit 30 FUSE_INIT_EXT is skipped by the loop).
inline const InitFlags kKnownInitFlags = [] {
    uint64_t bits = 0;
    for (unsigned bit = 0; bit <= 42; ++bit) {
        bits |= uint64_t{1} << bit;
    }
    return InitFlags::from_bits_retain(bits);
}();

// session.rs 431-446: the capability-log name of a bit, as bitflags'
// `iter_names().last()` prints it -- the name of the flag with the highest set
// bit, or None (the caller then writes "(1 << {bit})"). The table is fuser's
// ll/flags/init_flags.rs: a bit InitFlags has no name for prints as a number.
std::string detail_flag_name(unsigned bit) {
    // fuser ll/flags/init_flags.rs, declaration order = bit order: the index
    // of a name IS its bit (tests/unit/fuse_session_test.cpp checks every entry
    // against the named constant of ll/flags.hpp, which is the ledger).
    static const std::array<const char *, 43> names = {
        "FUSE_ASYNC_READ",
        "FUSE_POSIX_LOCKS",
        "FUSE_FILE_OPS",
        "FUSE_ATOMIC_O_TRUNC",
        "FUSE_EXPORT_SUPPORT",
        "FUSE_BIG_WRITES",
        "FUSE_DONT_MASK",
        "FUSE_SPLICE_WRITE",
        "FUSE_SPLICE_MOVE",
        "FUSE_SPLICE_READ",
        "FUSE_FLOCK_LOCKS",
        "FUSE_HAS_IOCTL_DIR",
        "FUSE_AUTO_INVAL_DATA",
        "FUSE_DO_READDIRPLUS",
        "FUSE_READDIRPLUS_AUTO",
        "FUSE_ASYNC_DIO",
        "FUSE_WRITEBACK_CACHE",
        "FUSE_NO_OPEN_SUPPORT",
        "FUSE_PARALLEL_DIROPS",
        "FUSE_HANDLE_KILLPRIV",
        "FUSE_POSIX_ACL",
        "FUSE_ABORT_ERROR",
        "FUSE_MAX_PAGES",
        "FUSE_CACHE_SYMLINKS",
        "FUSE_NO_OPENDIR_SUPPORT",
        "FUSE_EXPLICIT_INVAL_DATA",
        "FUSE_MAP_ALIGNMENT",
        "FUSE_SUBMOUNTS",
        "FUSE_HANDLE_KILLPRIV_V2",
        "FUSE_SETXATTR_EXT",
        "FUSE_INIT_EXT",             // 30: skipped by the loop before this is called
        "FUSE_INIT_RESERVED",        // 31
        "FUSE_SECURITY_CTX",         // 32
        "FUSE_HAS_INODE_DAX",        // 33
        "FUSE_CREATE_SUPP_GROUP",    // 34
        "FUSE_HAS_EXPIRE_ONLY",      // 35
        "FUSE_DIRECT_IO_ALLOW_MMAP", // 36
        "FUSE_PASSTHROUGH",          // 37
        "FUSE_NO_EXPORT_SUPPORT",    // 38
        "FUSE_HAS_RESEND",           // 39
        "FUSE_ALLOW_IDMAP",          // 40
        "FUSE_OVER_IO_URING",        // 41
        "FUSE_REQUEST_TIMEOUT",      // 42
    };
    if (bit < names.size()) {
        return names[bit];
    }
    return "(1 << " + std::to_string(bit) + ")";
}

} // namespace

// Test hook (tests/unit/fuse_session_test.cpp): the capability-log table is an
// anonymous-namespace helper; this forwards to it so the unit test can check
// every name against ll/flags.hpp's bit. Not used by the daemon.
std::string init_flag_name(unsigned bit) { return detail_flag_name(bit); }

// fuser session.rs 81-99: FilesystemHolder::destroy.
void FilesystemHolder::destroy() {
    if (Filesystem *current = fs) {
        fs = nullptr;
        current->destroy();
    }
}

// fuser session.rs 95-121: UmountOnDrop.
std::expected<void, std::string> UmountOnDrop::umount() {
    // `if let Some(mount) = self.mount.lock().take() { mount.umount()? }`: the
    // shared_ptr exchange is the take under Rust's Mutex; the second caller
    // finds it empty and does nothing.
    std::shared_ptr<mnt::Mount> taken = std::exchange(mount, nullptr);
    if (taken) {
        return taken->umount();
    }
    return {};
}

// fuser session.rs 149-191: Session::new.
std::expected<Session, std::string> Session::new_(Filesystem &fs, std::string_view mountpoint,
                                                  const Config &config) {
    LOG_INFO("Mounting {}", mountpoint);
    // If AutoUnmount is requested, but not AllowRoot or AllowOther, return an
    // error because fusermount needs allow_root or allow_other to handle the
    // auto_unmount option.
    const bool auto_unmount =
        std::ranges::any_of(config.mount_options, [](const MountOption &option) {
            return option.kind() == MountOption::Kind::AutoUnmount;
        });
    if (auto_unmount && config.acl == SessionACL::Owner) {
        // Rust: format!("auto_unmount requires acl != Owner, got: {:?}") -- the
        // derived Debug of the enum.
        const char *acl_debug = config.acl == SessionACL::All            ? "All"
                                : config.acl == SessionACL::RootAndOwner ? "RootAndOwner"
                                                                         : "Owner";
        return std::unexpected(std::string("auto_unmount requires acl != Owner, got: ") +
                               acl_debug);
    }
    // fuser: Mount::new(mountpoint, &options.mount_options, options.acl)?: it
    // canonicalizes the mountpoint and mounts; a path that does not resolve
    // fails there, before anything else.
    auto mounted = mnt::Mount::new_(mountpoint, config.mount_options, config.acl);
    if (!mounted.has_value()) {
        return std::unexpected(mounted.error());
    }
    auto [device, mount] = std::move(*mounted);

    // The handshake below allocates (its own 16 MiB receive buffer first of
    // all, FuseReadBuf), and this far the mount EXISTS: a failed allocation
    // must turn into "the mount failed" rather than an exception escaping
    // main(), which would abort with the mount still in place. The local
    // Session unwinds first, and its UmountOnDrop unmounts.
    try {
        Session session;
        session.filesystem_ = std::make_shared<FilesystemHolder>(fs);
        session.session_channel_ = Channel(std::move(device));
        session.mount_ = UmountOnDrop(std::make_shared<mnt::Mount>(std::move(mount)));
        session.allowed_ = config.acl;
        // fuser: session_owner: geteuid()
        session.session_owner_ = static_cast<uint32_t>(::geteuid());
        session.proto_version_ = std::nullopt;
        session.config_ = config;

        if (auto handshaken = session.handshake(); !handshaken.has_value()) {
            // Rust: `session.handshake()?` -- the Session value is dropped here,
            // which unmounts (UmountOnDrop's Drop). session goes out of scope on
            // return, so the same happens.
            return std::unexpected(handshaken.error());
        }
        return session;
    } catch (const std::bad_alloc &) {
        return std::unexpected(std::string(kOutOfMemory));
    } catch (const std::exception &e) {
        // No allocation in the handler: the description is logged (the logger
        // degrades instead of throwing) and the returned record is short.
        LOG_ERROR("mount: {}; not mounting", e.what());
        return std::unexpected(std::string(kMountFailed));
    }
}

// fuser session.rs 193-219: Session::from_fd -- "Wrap an existing /dev/fuse
// file descriptor. This doesn't mount the filesystem anywhere; that must be
// done separately."
std::expected<Session, std::string> Session::from_fd(Filesystem &fs, DevFuse device, SessionACL acl,
                                                     Config config) {
    Session session;
    session.filesystem_ = std::make_shared<FilesystemHolder>(fs);
    session.session_channel_ = Channel(std::make_shared<const DevFuse>(std::move(device)));
    // Rust: UmountOnDrop { mount: Arc::new(Mutex::new(None)) }.
    session.mount_ = UmountOnDrop();
    session.allowed_ = acl;
    session.session_owner_ = static_cast<uint32_t>(::geteuid());
    session.proto_version_ = std::nullopt;
    session.config_ = std::move(config);

    if (auto handshaken = session.handshake(); !handshaken.has_value()) {
        return std::unexpected(handshaken.error());
    }
    return session;
}

// fuser session.rs 221-235: Session::spawn.
std::expected<BackgroundSession, std::string> Session::spawn() {
    ChannelSender sender = session_channel_.sender();
    // Rust: thread::Builder::new().name("fuser-bg").spawn(move || self.run())?
    // The Session value moves into the thread; its UmountOnDrop unmounts when
    // run() returns, exactly as fuser's moved-in `self` does.
    //
    // The State is allocated BEFORE the mount leaves the session: a failed
    // allocation then returns an error with the mount still owned (the
    // UmountOnDrop in *this unmounts when the caller drops the Session),
    // rather than losing it to a local that the same failure prevents from
    // reaching the BackgroundSession.
    std::shared_ptr<BackgroundSession::Guard::State> state;
    try {
        state = std::make_shared<BackgroundSession::Guard::State>();
    } catch (const std::exception &) {
        return std::unexpected(std::string(kOutOfMemory));
    }

    // Take the fuse_session, so that we can unmount it. Rust:
    // std::mem::take(&mut *self.mount.mount.lock()); the Option empties and the
    // BackgroundSession keeps the mount.
    std::shared_ptr<mnt::Mount> mount = std::exchange(mount_.mount, nullptr);

    // Measured (test-fix-F8-threads): the kernel makes the mount visible as soon
    // as fusermount3 has mounted it, and the workers exist only once run() has
    // spawned them; a caller that reads requests in that window waits for
    // thread creation and for the 16 MiB handshake/loop buffers. spawn() does
    // not return until the loops are running, which does not move the mount,
    // but it does let main.cpp's own post-spawn work (signal handler, quota
    // thread) start after the workers instead of before them.
    try {
        state->thread = std::thread([session = std::move(*this), state]() mutable {
            // fuser: thread::Builder::new().name("fuser-bg").
            (void)::pthread_setname_np(::pthread_self(), "fuser-bg");
            // The thread body is a thread entry point: what run() throws (the
            // worker vectors, the channels, the handshake's strings) must not
            // reach it. run() already catches nothing, so the whole call is
            // guarded here and its failure becomes the session's error, which
            // join() returns to main.
            std::expected<void, std::string> res;
            try {
                res = session.run();
            } catch (const std::bad_alloc &) {
                LOG_ERROR("session: out of memory while running; the session ends");
                res = std::unexpected(std::string(kOutOfMemory));
            } catch (const std::exception &e) {
                LOG_ERROR("session: {} while running; the session ends", e.what());
                res = std::unexpected(std::string(kLoopFailed));
            } catch (...) {
                LOG_ERROR("session: unknown exception while running; the session ends");
                res = std::unexpected(std::string(kLoopFailed));
            }
            std::lock_guard<std::mutex> lock(state->lock);
            state->finished = true;
            if (!res.has_value()) {
                // Both strings are short enough for the small-string buffer:
                // recording the verdict does not allocate.
                state->error = res.error();
            }
        });
    } catch (const std::exception &e) {
        // Rust: the spawn's io::Error surfaces from `?` as the io::Result
        // error; the C++ side names the reason the thread could not be made
        // (std::thread answers std::system_error, EAGAIN under a thread or
        // memory limit). An allocation for this message that itself fails
        // unwinds to main's handler, which exits 1 with a message.
        return std::unexpected(std::string("filesystem background thread failed to start: ") +
                               e.what());
    }
    // The thread cannot own the shared_ptr to its own State (see State::self);
    // the Guard's join() reaches the thread through it.
    state->self = state;

    BackgroundSession bg;
    bg.guard.state = std::move(state);
    bg.sender_ = std::move(sender);
    bg.mount_ = std::move(mount);
    return bg;
}

// A loop thread with Rust's stack size.
//
// Rust's std::thread uses RUST_MIN_STACK (2 MiB by default) for every thread
// it spawns; glibc's std::thread uses RLIMIT_STACK (8 MiB here). Measured
// (mnt, build): with 8 MiB stacks 32 workers need ~10 ms of kernel work, with
// 2 MiB ~2 ms as Rust -- and test-fix-F8-threads samples the pool right when
// the mount becomes visible, so the copy made the port lose a race Rust wins.
// The thread is created with pthread_create and an explicit stack size; the
// runnable is heap-allocated so pthread_create needs no closure trampoline.
// Drop DETACHES, as Rust's JoinHandle does; join() is the explicit wait
// (session.rs 308-319: thread.join()).
class Worker {
public:
    // pthread_attr with Rust's stack size: created once per process (the
    // attributes are immutable afterwards) instead of per thread.
    static const pthread_attr_t &attributes() {
        static const pthread_attr_t *attr = [] {
            auto *a = new pthread_attr_t;
            pthread_attr_init(a);
            pthread_attr_setstacksize(a, RUST_DEFAULT_THREAD_STACK);
            return a;
        }();
        return *attr;
    }

    // Everything a worker needs, owned by the thread itself through a
    // shared_ptr: Rust's spawned closure OWNS its SessionEventLoop (thread
    // name, Arc<FilesystemHolder>, Channel), so a JoinHandle dropped without
    // join (the spawn-error `?` of session.rs 288-304) only DETACHES a thread
    // that keeps its own state alive. The earlier layout borrowed these fields
    // from Session::run's stack vectors, and the detached worker then read and
    // wrote freed memory (prlimit --as: empty worker names, binary garbage
    // inside a log record, SIGSEGV -- reports/logflip.md).
    // The one thing the worker does make for itself is its receive buffer, as
    // in fuser (read_buf.rs: FuseReadBuf::new() is the first statement of
    // event_loop) -- see FuseReadBuf: jemalloc is the allocator, and 16 MiB
    // from it is a plain operator new.
    struct Startup {
        std::string name;
        Channel ch;
        std::shared_ptr<FilesystemHolder> filesystem;
        SessionACL allowed = SessionACL::Owner;
        uint32_t session_owner = 0;
        // The loop's outcome; Session::run reads it after join().
        std::expected<void, std::string> result;
        // Did this worker get as far as serving requests? False when its own
        // setup -- the receive buffer below -- could not be allocated: the
        // worker then exits without a loop, which is a degradation the session
        // may survive (Session::run decides), not a loop result.
        bool started = false;
        // Not fuser: see fuse/barrier.hpp. Shared like the filesystem, for the
        // same reason: a detached worker outlives the Session.
        std::shared_ptr<RequestBarrier> barrier;
        size_t index = 0;
    };

    // The pthread entry receives a heap std::shared_ptr<Startup>, because
    // pthread_create takes only a void *: the thread takes the shared_ptr out
    // of it and frees the holder at once, so it outlives Session::run. The
    // allocation failure is reported as ENOMEM, the same errno path as a
    // failed pthread_create.
    static std::expected<Worker, int> spawn(std::shared_ptr<Startup> startup) {
        auto *arg = new (std::nothrow) std::shared_ptr<Startup>(std::move(startup));
        if (arg == nullptr) {
            return std::unexpected(ENOMEM);
        }
        pthread_t handle;
        const int err = ::pthread_create(&handle, &attributes(), &Worker::run, arg);
        if (err != 0) {
            delete arg;
            return std::unexpected(err);
        }
        return Worker(handle);
    }

    Worker(const Worker &) = delete;
    Worker &operator=(const Worker &) = delete;
    Worker(Worker &&other) noexcept : handle_(other.handle_), state_(other.state_) {
        other.state_ = StateKind::Empty;
    }
    Worker &operator=(Worker &&) = delete;
    // Rust: JoinHandle's Drop detaches; a detached loop ends with the
    // connection (the kernel closes it when the mount goes away).
    ~Worker() {
        if (state_ == StateKind::Joinable) {
            (void)::pthread_detach(handle_);
        }
    }

    // fuser: thread.join() -> Ok(io::Result); a finished loop has its result
    // in loop_results, so the join itself has nothing to return.
    void join() {
        if (state_ == StateKind::Joinable) {
            state_ = StateKind::Empty;
            (void)::pthread_join(handle_, nullptr);
        }
    }

    // Rust's RUST_MIN_STACK default (std::thread's stack size).
    static constexpr size_t RUST_DEFAULT_THREAD_STACK = 2 * 1024 * 1024;

private:
    explicit Worker(pthread_t handle) : handle_(handle), state_(StateKind::Joinable) {}

    // The pthread entry point: an exception that leaves here is std::terminate
    // for the whole daemon, mounted filesystem included (measured: the 16 MiB
    // receive buffer's std::bad_alloc under `prlimit --as` printed "terminate
    // called after throwing an instance of 'std::bad_alloc'" and every client
    // of the mount got ECONNABORTED). Setup and loop are both guarded; the
    // loop's own guard is in SessionEventLoop::event_loop.
    static void *run(void *arg) {
        // Take the shared_ptr out of the holder and free it immediately: the
        // thread now owns its startup state, so it stays valid even when the
        // pool loop detaches this worker and Session::run returns.
        std::unique_ptr<std::shared_ptr<Startup>> holder(
            static_cast<std::shared_ptr<Startup> *>(arg));
        const std::shared_ptr<Startup> startup = std::move(*holder);
        holder.reset();
        // fuser: .name(thread_name) -- the name /proc/<pid>/task shows;
        // tests/test-fix-F8-threads.sh counts those tasks.
        (void)::pthread_setname_np(::pthread_self(), startup->name.c_str());
        try {
            SessionEventLoop event_loop(startup->name, std::move(startup->ch), startup->filesystem,
                                        startup->allowed, startup->session_owner, FuseReadBuf());
            event_loop.barrier = startup->barrier;
            event_loop.index = startup->index;
            startup->started = true;
            startup->result = event_loop.event_loop();
        } catch (const std::bad_alloc &) {
            // FuseReadBuf::new is 16 MiB + 4 KiB (read_buf.hpp) and fuser's
            // Rust would abort here; the port drops THIS worker and keeps the
            // session: the other workers serve, and Session::run fails the
            // mount only if not one worker could start. started stays false
            // and the loop result stays empty -- a worker that never served
            // has no loop verdict to report.
            LOG_ERROR("worker {}: out of memory allocating its {} byte receive buffer; it exits, "
                      "the session keeps serving with the other workers",
                      startup->name, FUSE_READ_BUF_SIZE);
        } catch (...) {
            LOG_ERROR("worker {}: unexpected exception during setup; it exits", startup->name);
        }
        if (!startup->started && startup->barrier) {
            startup->barrier->retire(startup->index);
        }
        return nullptr;
    }

    enum class StateKind { Empty, Joinable };
    pthread_t handle_{};
    StateKind state_ = StateKind::Empty;
};

// fuser session.rs 237-330: Session::run.
std::expected<void, std::string> Session::run() {
    // Nothing below touches the allocator per worker: the receive buffers are
    // allocated by the workers themselves (FuseReadBuf, in Worker::run), as in
    // fuser, and jemalloc serves 16 MiB without a detour through a thread
    // arena. Under aaf71f6, where glibc malloc met this loop, neither the
    // placement nor the allocator was free: allocating each buffer HERE was
    // measured with `spawn worker=N ... alloc_us=`: 8 us for two of every three
    // buffers and 400-490 us for the third -- glibc serves 16 MiB chunks from
    // the pool thread's arena heap, a 64 MiB heap holds three of them, and each
    // new heap is an mmap of 128 MiB PROT_NONE plus the mprotect of the fresh
    // 16.6 MiB window -- so the loop spent ~4.6 ms in malloc and the pool
    // finished 9.3-11.4 ms after exec against the Rust oracle's 4.0-4.3 ms.
    // (perf.md section 1 is the full measurement.)

    // `let Session { filesystem, ch, mount: _do_not_umount_yet, allowed,
    // session_owner, proto_version: _, config } = self;` -- the fields stay in
    // *this; mount_ is `_do_not_umount_yet` and unmounts when the whole value
    // is dropped at the end of run() (fuser: at the end of the moved-in self).
    auto &ch = session_channel_;
    auto &allowed = allowed_;
    auto &session_owner = session_owner_;
    auto &config = config_;

    const size_t n_threads = config.n_threads.value_or(1);

    // if !cfg!(target_os = "linux") && n_threads != 1 { ... } -- this port is
    // Linux.
    const std::optional<size_t> n_threads_minus_one =
        n_threads == 0 ? std::nullopt : std::optional<size_t>(n_threads - 1);
    if (!n_threads_minus_one.has_value()) {
        return std::unexpected(message("n_threads"));
    }

    std::vector<Channel> channels;
    channels.reserve(n_threads);
    for (size_t i = 0; i < *n_threads_minus_one; ++i) {
        if (config.clone_fd) {
            // #[cfg(target_os = "linux")] channels.push(ch.clone_fd()?);
            auto cloned = ch.clone_fd();
            if (!cloned.has_value()) {
                return std::unexpected(ovl::io_error_display(cloned.error().err));
            }
            channels.push_back(std::move(*cloned));
            continue;
        }
        // channels.push(ch.clone());
        channels.push_back(ch);
    }
    channels.push_back(ch);

    // One loop per channel. Rust: thread::Builder::new().name(thread_name)
    // .spawn(move || event_loop.event_loop())?; a JoinHandle is a std::thread.
    //
    // C++ deviation (measured, mnt + build): Rust's runtime creates a thread
    // with a 2 MiB stack (RUST_MIN_STACK default) and glibc gives std::thread
    // the whole RLIMIT_STACK (8 MiB here), so 32 workers cost us ~10 ms of
    // kernel work against Rust's ~2 ms -- F8 measured the mount before the
    // pool existed. The threads are therefore created with an explicit
    // PTHREAD_STACK_MIN-rounded 2 MiB stack, the Rust default, on the same
    // pthread_create path.
    // fuser session.rs 288-304 in the Rust order, with one measuring aid: with
    // OVL_SPAWN_TRACE set, one line per created worker -- index, microseconds
    // since the pool loop started, microseconds the create itself took --
    // which is what separates "grows with i" (already-running loops) from
    // "flat and large" (the wrapper). Off by default, nothing else changes.
    const bool trace_spawn = ::getenv("OVL_SPAWN_TRACE") != nullptr;
    // Rust: let now = Instant::now() -- only when the trace is on.
    const auto spawn_start =
        trace_spawn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
    std::vector<Worker> threads;
    threads.reserve(n_threads);
    std::vector<std::shared_ptr<Worker::Startup>> startups;
    startups.reserve(n_threads);
    for (size_t i = 0; i < channels.size(); ++i) {
        // Rust: SessionEventLoop { thread_name, filesystem: filesystem.clone(),
        // ch, allowed, session_owner } -- filesystem.clone() is the Arc of the
        // FilesystemHolder; here every loop holds a shared_ptr to the same
        // holder, and the Startup is owned by the worker thread itself (see
        // Worker::Startup). Built before any thread is spawned, as the old
        // reserved vector was: an allocation failure here has no worker to
        // detach, and the spawn loop itself stays as short as before.
        auto startup = std::make_shared<Worker::Startup>();
        startup->name = "fuser-" + std::to_string(i);
        startup->ch = channels[i];
        startup->filesystem = filesystem_;
        startup->allowed = allowed;
        startup->session_owner = session_owner;
        startup->barrier = barrier_;
        startup->index = i;
        startups.push_back(std::move(startup));
    }
    std::optional<std::string> spawn_error;
    for (size_t i = 0; i < channels.size(); ++i) {
        const auto create_start = trace_spawn ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point();
        auto worker = Worker::spawn(startups[i]);
        if (!worker.has_value()) {
            // Rust: thread::Builder::spawn returns io::Result and `?` hands the
            // io::Error up, so the session reports the errno -- measured under
            // `prlimit --as`: the worker's 2 MiB stack cannot be mapped and
            // pthread_create answers EAGAIN. "panicked" (the previous text)
            // is Rust's word for a thread that died in its body, and it hid
            // the cause; the errno is what names it.
            spawn_error = std::format("event loop thread failed to start: {}",
                                      ovl::io_error_display(worker.error()));
            break;
        }
        threads.push_back(std::move(*worker));
        if (trace_spawn) {
            const auto now = std::chrono::steady_clock::now();
            const auto at =
                std::chrono::duration_cast<std::chrono::microseconds>(now - spawn_start);
            const auto cost =
                std::chrono::duration_cast<std::chrono::microseconds>(now - create_start);
            LOG_INFO("spawn worker={} at_us={} create_us={}", i, at.count(), cost.count());
        }
    }
    if (spawn_error.has_value()) {
        // Rust's `?` here drops the JoinHandles of the threads already
        // spawned, which DETACHES them; they end with the connection. The
        // Worker's destructor detaches too (see its note). Each worker owns
        // its Startup and shares the FilesystemHolder, so the loop keeps valid
        // state after this return -- the previous layout lent it pointers
        // into this stack frame and the detached worker then corrupted the
        // heap (reports/logflip.md).
        threads.clear();
        return std::unexpected(*spawn_error);
    }

    // The first loop error wins (`if reply.is_ok() { reply = Err(e) }`). Rust
    // also turns a PANICKED thread into "event loop thread panicked"; this
    // port's loop bodies catch their own exceptions (Worker::run,
    // SessionEventLoop::event_loop), so a finished thread always has a result.
    //
    // A worker that could not get its receive buffer (Startup::started false)
    // is counted apart: it never served, so its verdict is not the session's
    // as long as another worker did serve.
    std::expected<void, std::string> reply;
    size_t started = 0;
    size_t could_not_start = 0;
    for (size_t i = 0; i < threads.size(); ++i) {
        threads[i].join();
        if (startups[i]->started) {
            ++started;
        } else {
            ++could_not_start;
        }
        const std::expected<void, std::string> &res = startups[i]->result;
        if (!res.has_value() && reply.has_value()) {
            reply = std::unexpected(res.error());
        }
        // Rust's Err(_) of thread.join() ("event loop thread panicked") has no
        // C++ counterpart: event_loop returns std::expected and every call it
        // makes does too (AGENTS.md: no throwing code path).
    }
    // A worker that never served is not a loop verdict (see above), and only
    // "no worker at all" ends the session: the connection is open and nobody
    // reads it. That verdict goes into REPLY rather than an early return, so
    // the destroy() below runs exactly once whichever way the loop ended.
    if (could_not_start > 0) {
        if (started == 0) {
            LOG_ERROR("no FUSE worker could start ({} of {} failed to allocate their receive "
                      "buffers): the session ends",
                      could_not_start, threads.size());
            reply = std::unexpected(std::string(kOutOfMemory));
        } else {
            LOG_WARN("{} of {} FUSE workers could not start (out of memory for their receive "
                     "buffers); the session serves with the remaining {}",
                     could_not_start, threads.size(), started);
        }
    }

    // let Some(filesystem) = Arc::get_mut(&mut filesystem) else { Err("BUG: must
    // have one refcount for filesystem") }; filesystem.destroy(); reply
    //
    // fuser: `let Some(filesystem) = Arc::get_mut(&mut filesystem) else ...;
    // filesystem.destroy(); reply`. The holder is shared with the loops; the
    // workers are joined by now, so this reference is the only one left on the
    // normal path. destroy() is still called exactly once: the holder is taken
    // out before the call, and the holder's own destructor (last reference,
    // including a detached worker's after a spawn failure) finds it empty.
    if (filesystem_ && filesystem_->fs) {
        Filesystem *current = std::exchange(filesystem_->fs, nullptr);
        current->destroy();
    }

    return reply;
}

// fuser session.rs 332-475: Session::handshake.
//
// Reads the INIT request, parses it with the ll stack, calls the filesystem's
// init() with fuser's KernelConfig, logs the capability verdicts, and sends
// fuser's INIT reply. Every branch and every message below is session.rs's.
std::expected<void, std::string> Session::handshake() {
    FuseReadBuf buffer_holder;
    std::span<uint8_t> buffer = buffer_holder.as_mut();

    for (;;) {
        // Read the init request from the kernel
        auto received = session_channel_.receive_retrying(buffer.data(), buffer.size());
        if (!received.has_value()) {
            // Err(nix::errno::Errno::ENODEV) => Err(NotConnected,
            // "FUSE device disconnected during handshake")
            if (received.error().err == ENODEV) {
                return std::unexpected(message("FUSE device disconnected during handshake"));
            }
            // Err(err) => return Err(err.into())
            return std::unexpected(ovl::io_error_display(received.error().err));
        }
        const size_t size = *received;

        // Parse the request: ll::AnyRequest::try_from(&buf[..size]) --
        // ll::any_request_from keeps the RequestError, whose Display is
        // what session.rs 352-356 logs with error!("{err}").
        auto request = ll::any_request_from(
            std::string_view(reinterpret_cast<const char *>(buffer.data()), size));
        if (!request.has_value()) {
            const std::string err = request.error().format();
            // error!("{err}")
            LOG_ERROR("{}", err);
            // Err(InvalidData, err.to_string())
            return std::unexpected(err);
        }

        // Extract the init operation: request.operation()
        auto op = request->operation();
        if (!op.has_value()) {
            // Err(_) => Err(InvalidData, "Failed to parse FUSE operation")
            return std::unexpected(message("Failed to parse FUSE operation"));
        }

        // if let Operation::Init(init) = op { .. } else { ... }
        const ll::op::Init *init_op = std::get_if<ll::op::Init>(&op->payload);
        if (init_op == nullptr) {
            // "Send error response and return error - non-init during
            // handshake is invalid"
            const std::string text = ll::format(*request);
            // error!("Received non-init FUSE operation before init: {}", request)
            LOG_ERROR("Received non-init FUSE operation before init: {}", text);
            send_bytes(session_channel_.sender(), response_errno(request->unique().v, EIO));
            return std::unexpected(message("Received non-init FUSE operation during handshake"));
        }
        const ll::op::Init &init = *init_op;

        const Version v = init.version();
        if (v.major_ > abi::FUSE_KERNEL_VERSION) {
            // Kernel has a newer major version than we support. Send our
            // version and wait for a second INIT request with a compatible
            // version.
            LOG_DEBUG("INIT: Kernel version {} > our version {}, sending our version and "
                      "waiting for next init",
                      v.major_, abi::FUSE_KERNEL_VERSION);
            send_response(session_channel_.sender(), request->unique().v,
                          init.reply_version_only());
            continue;
        }

        // We don't support ABI versions before 7.6
        if (v < Version{7, 6}) {
            LOG_ERROR("Unsupported FUSE ABI version {}.{}", v.major_, v.minor_);
            send_bytes(session_channel_.sender(), response_errno(request->unique().v, EPROTO));
            // Err(Unsupported, format!("Unsupported FUSE ABI version {v}")) --
            // Rust's `{}` on Version is the derived Display, "7.6".
            return std::unexpected("Unsupported FUSE ABI version " + std::to_string(v.major_) +
                                   "." + std::to_string(v.minor_));
        }

        auto config = std::make_unique<KernelConfig>(init.capabilities(), init.max_readahead(), v);

        // Call filesystem init method and give it a chance to return an error
        if (!filesystem_ || !filesystem_->fs) {
            // "Bug: filesystem must be initialized during handshake"
            return std::unexpected(message("Bug: filesystem must be initialized during handshake"));
        }
        // fuser: filesystem.init(Request::ref_cast(request.header()), &mut
        // config) -- the high-level Request built from the kernel header.
        std::expected<void, int> res =
            filesystem_->fs->init(ovl::fuse::Request::from_header(request->header_()), *config);
        if (!res.has_value()) {
            // let errno = Errno::from_i32(error.raw_os_error().unwrap_or(0))
            // (from_i32: a non-positive value becomes EIO, as Errno's
            // constructor does here)
            send_bytes(session_channel_.sender(),
                       response_errno(request->unique().v, Errno(res.error()).code()));
            // return Err(error): io::Error Display of the errno.
            return std::unexpected(ovl::io_error_display(res.error()));
        }

        // Remember the ABI version supported by kernel and mark the session
        // initialized.
        proto_version_ = v;

        // Log capability status for debugging
        for (unsigned bit = 0; bit < 64; ++bit) {
            const InitFlags bitflags = InitFlags::from_bits_retain(uint64_t{1} << bit);
            if (bitflags == InitFlags::FUSE_INIT_EXT_) {
                continue;
            }
            // fuser: InitFlags::all().contains(bitflags): bitflags' all() is
            // the union of the NAMED flags only, bits 0..=42, so a bit fuser
            // has no name for is NOT known and nothing is logged for it unless
            // the kernel offers it (measured: an all-bits set printed 21 extra
            // "(1 << N)" lines).
            const bool bitflag_is_known = kKnownInitFlags.contains(bitflags);
            const bool kernel_supports = init.capabilities().contains(bitflags);
            const bool we_requested = config->requested().contains(bitflags);
            // let name = bitflags.iter_names().last() or format!("(1 << {bit})");
            // the InitFlags Debug text prints the value as bitflags does.
            const std::string name = detail_flag_name(bit);
            if (we_requested && kernel_supports) {
                LOG_DEBUG("capability {} enabled", name);
            } else if (we_requested) {
                LOG_DEBUG("capability {} not supported by kernel", name);
            } else if (kernel_supports) {
                LOG_DEBUG("capability {} not requested by client", name);
            } else if (bitflag_is_known) {
                LOG_DEBUG("capability {} not supported nor requested", name);
            }
        }

        // Reply with our desired version and settings.
        LOG_DEBUG("INIT response: ABI {}.{}, flags {:#x}, max readahead {}, max write {}",
                  abi::FUSE_KERNEL_VERSION, abi::FUSE_KERNEL_MINOR_VERSION,
                  (init.capabilities() & config->requested()).bits(), config->max_readahead(),
                  config->max_write());

        barrier_ =
            std::make_shared<RequestBarrier>(session_channel_.sender(), config_.n_threads.value_or(1));
        barrier_->set_max_background(config->max_background());
        send_response(session_channel_.sender(), request->unique().v, init.reply(*config));

        return {};
    }
}

// fuser session.rs 477-480: Session::unmount. (&mut self in Rust; the C++
// signature has no const and no mut.)
std::expected<void, std::string> Session::unmount() { return mount_.umount(); }

// fuser session.rs 482-487: Session::unmount_callable.
SessionUnmounter Session::unmount_callable() { return SessionUnmounter(mount_.mount); }

// fuser session.rs 490-492: Session::notifier. (Defined inline in the header
// because it constructs a Notifier from the channel's sender.)

// fuser session.rs 501-509: SessionUnmounter::unmount(self).
std::expected<void, std::string> SessionUnmounter::unmount() {
    std::shared_ptr<mnt::Mount> taken = std::exchange(mount_, nullptr);
    if (taken) {
        return taken->umount();
    }
    return {};
}

// fuser session.rs 520-552: SessionEventLoop::event_loop.
std::expected<void, std::string> SessionEventLoop::event_loop() {
    // Buffer for receiving requests from the kernel. Only one is allocated (by
    // this thread, see Worker::run) and it is reused immediately after
    // dispatching to conserve memory and allocations. fuser: FuseReadBuf::new()
    // in this thread.
    std::span<uint8_t> buffer = read_buf.as_mut();
    for (;;) {
        // The loop's own work is guarded as well as the dispatch: parsing the
        // request (from_bytes) and answering DESTROY allocate, and an exception
        // leaving event_loop would leave the worker's pthread entry point --
        // std::terminate for the whole daemon. A request that cannot be parsed
        // cannot be answered either, so the loop ends the way it does for an
        // invalid request and its worker exits; Session::run decides what that
        // costs the session. Per-request failures never reach here:
        // RequestWithSender::dispatch catches them and answers.
        try {
            // Read the next request from the given channel to kernel driver.
            // The kernel driver makes sure that we get exactly one request per read.
            auto received = ch.receive_retrying(buffer.data(), buffer.size());
            if (!received.has_value()) {
                // Err(nix::errno::Errno::ENODEV) => return Ok(())
                if (received.error().err == ENODEV) {
                    return {};
                }
                // Err(err) => return Err(err.into())
                return std::unexpected(ovl::io_error_display(received.error().err));
            }
            const size_t size = *received;

            auto req = RequestWithSender::from_bytes(
                ch.sender(),
                std::string_view(reinterpret_cast<const char *>(buffer.data()), size));
            if (!req.has_value()) {
                // Quit loop on illegal request: Err(InvalidData, "Invalid request")
                return std::unexpected(message("Invalid request"));
            }
            // if let Ok(Operation::Destroy(_)) = req.request.operation() {
            //     req.reply::<ReplyEmpty>().ok(); return Ok(()); }
            if (const std::expected<ll::Operation, ll::RequestError> op = req->request.operation();
                op.has_value() && std::holds_alternative<ll::op::Destroy>(op->payload)) {
                // req.reply::<ReplyEmpty>().ok(): a success reply, no payload,
                // on the channel the request was read from.
                send_bytes(ch.sender(), response_header(req->request.unique().v, 0, nullptr, 0));
                return {};
            }
            if (barrier == nullptr) {
                req->dispatch(*this);
                continue;
            }
            barrier->begin();
            if (req->request.header_().opcode == uint32_t(ll::FuseOpcode::FUSE_NOTIFY_REPLY)) {
                barrier->reply(req->request.unique().v);
            } else {
                req->dispatch(*this);
            }
            barrier->end(index);
        } catch (const std::bad_alloc &) {
            LOG_ERROR("event loop {}: out of memory; the loop exits", thread_name);
            return std::unexpected(std::string(kOutOfMemory));
        } catch (const std::exception &e) {
            LOG_ERROR("event loop {}: {}; the loop exits", thread_name, e.what());
            return std::unexpected(std::string(kLoopFailed));
        } catch (...) {
            LOG_ERROR("event loop {}: unknown exception; the loop exits", thread_name);
            return std::unexpected(std::string(kLoopFailed));
        }
    }
}

// fuser session.rs 566-572: BackgroundSession::umount_and_join(mut self).
std::expected<void, std::string> BackgroundSession::umount_and_join() {
    if (std::shared_ptr<mnt::Mount> mount = std::exchange(mount_, nullptr)) {
        auto unmounted = mount->umount();
        if (!unmounted.has_value()) {
            return std::unexpected(unmounted.error());
        }
    }
    return join();
}

// fuser session.rs 574-578: BackgroundSession::notifier(): Notifier::new(
// self.sender.clone()).
Notifier BackgroundSession::notifier() const { return Notifier(sender_); }

// fuser session.rs 580-590: BackgroundSession::join(self).
std::expected<void, std::string> BackgroundSession::Guard::join() {
    std::shared_ptr<State> &state = this->state;
    if (!state) {
        // Rust joins a JoinHandle that always exists; an empty Guard is a
        // Session that was never spawned.
        return std::unexpected(message("BUG: no filesystem thread"));
    }
    if (state->thread.joinable()) {
        state->thread.join();
    }
    // The State holds a shared_ptr to itself so that the std::thread member
    // outlives a Guard dropped while the thread runs (std::thread's destructor
    // terminates on a joinable thread). The thread has ended here, so break
    // the cycle: LeakSanitizer flags it on any joined session (measured on
    // fuse_session.failed_worker_spawn_leaves_the_started_worker_owning_its_state:
    // 120 direct + 82 indirect bytes in State and its error string).
    state->self.reset();
    std::lock_guard<std::mutex> lock(state->lock);
    if (!state->error.empty()) {
        return std::unexpected(state->error);
    }
    return {};
}

// fuser session.rs 123-141 Debug / Drop: the Session's value semantics.
Session::Session(Session &&other) noexcept = default;
Session &Session::operator=(Session &&other) noexcept = default;
Session::~Session() = default;

} // namespace ovl::fuse
