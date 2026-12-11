// SPDX-License-Identifier: GPL-2.0-or-later
//
// Session and BackgroundSession: mount, event loop, unmount (fuser session.rs,
// mnt/) over the libfuse3 low-level API. Kept in its own file for size; it is
// the same ovl library and uses the adapter symbols of fuse.cpp (declared in
// fuse.hpp).
//
// fuser mounts itself (mnt/fuse_pure.rs: open /dev/fuse, mount(2), else
// fusermount3 -o ... -- mountpoint with the fd over SCM_RIGHTS) and runs one
// read/dispatch loop per thread. libfuse3 does both: fuse_session_new parses
// the mount options and creates the session, fuse_session_mount mounts,
// fuse_session_loop_mt runs the loop with clone_fd and the thread count.

#include "fuse/fuse.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstdlib>
#include <cstring>
#include <cstddef>
#include <algorithm>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <pthread.h>
#include <thread>
#include <vector>
#include <utility>

#include <unistd.h>

#include <fuse3/fuse_lowlevel.h>
#include <fuse3/fuse_opt.h>

namespace ovl::fuse {

namespace {

// fuser session.rs 158-169: Session::new refuses auto_unmount without an ACL:
// "auto_unmount requires acl != Owner, got: {acl:?}" (Debug of the enum).
const char *acl_debug(SessionACL acl) {
    switch (acl) {
    case SessionACL::All:
        return "All";
    case SessionACL::RootAndOwner:
        return "RootAndOwner";
    case SessionACL::Owner:
        break;
    }
    return "Owner";
}

bool has_option(const Config &config, MountOption::Kind kind) {
    for (const MountOption &o : config.mount_options) {
        if (o.kind() == kind) {
            return true;
        }
    }
    return false;
}

std::string os_error(int err) {
    return std::string(std::strerror(err)) + " (os error " + std::to_string(err) + ")";
}

// fuser session.rs 69-78: All and RootAndOwner both reach the kernel as
// allow_other; RootAndOwner restricts to the owner and root in userspace, which
// libfuse3 also enforces for -o allow_root.
std::string acl_option(SessionACL acl) {
    switch (acl) {
    case SessionACL::All:
        return "allow_other";
    case SessionACL::RootAndOwner:
        return "allow_root";
    case SessionACL::Owner:
        break;
    }
    return std::string();
}

} // namespace

// The state behind Session and BackgroundSession. A shared_ptr: spawn() hands
// it to the loop thread while the Session object stays with the caller.
struct SessionImpl {
    fuse_session *se = nullptr;
    std::string mountpoint;
    Config config;
    bool mounted = false;
    std::shared_ptr<void> adapter;
    // The loop threads, started in Session::new_ (so a later fork inherits
    // none of them and they are not lost): THREADS-1 spawned, the last one is
    // run by whichever thread calls run().
    std::vector<std::thread> threads;
    std::thread last_thread;
    std::mutex error_lock;
    int first_error = 0;
    size_t last_index = 0;
};

struct BackgroundSession::Guard::State {
    std::thread thread;
    std::shared_ptr<SessionImpl> impl;
    std::mutex lock;
    bool finished = false;
    std::string error;
};

namespace {

// fuser session.rs 243-330: n_threads threads, each in its own
// receive/dispatch loop, every one of them alive for the life of the loop.
// libfuse3's fuse_session_loop_mt starts one worker and grows the pool on
// demand (measured: 4 tasks at rest with 32 configured), while fuser spawns all
// n_threads before serving; tests/test-fix-F8-threads.sh measures the count in
// /proc/<pid>/task, and the Rust binary has them from the first second. The loop
// here is libfuse3's own custom-loop API (fuse_session_receive_buf +
// fuse_session_process_buf, what fuse_loop_mt does internally), so every
// protocol byte still goes through libfuse3's dispatch into fuse.cpp.
// One loop thread, as fuser's session.rs 521-552: requests from the kernel
// until the connection ends.
void loop_worker(fuse_session *se, std::mutex &error_lock, int &first_error, size_t index) {
    std::string name = "fuser-" + std::to_string(index);
    (void)::pthread_setname_np(::pthread_self(), name.substr(0, 15).c_str());
    struct fuse_buf buf;
    std::memset(&buf, 0, sizeof(buf));
    while (!::fuse_session_exited(se)) {
        const int size = ::fuse_session_receive_buf(se, &buf);
        if (size == 0) {
            break;
        }
        if (size == -EINTR || size == -EAGAIN) {
            continue;
        }
        if (size < 0) {
            std::lock_guard<std::mutex> guard(error_lock);
            if (first_error == 0) {
                first_error = -size;
            }
            break;
        }
        ::fuse_session_process_buf(se, &buf);
    }
    std::free(buf.mem);
    buf.mem = nullptr;
}

// The INIT handshake: receive one request and process it through libfuse3's
// dispatch (the adapter's init callback runs inside), as fuse_loop_mt's do_init
// does before it starts its workers. A request other than INIT means the kernel
// queued work before the handshake finished; it is processed the same way and
// the loop asks again. Returns an error only when the connection broke.
std::expected<void, std::string> handshake(fuse_session *se, const void *adapter) {
    for (;;) {
        if (::fuse_session_exited(se)) {
            // libfuse3 leaves the session exited once INIT is answered.
            return {};
        }
        struct fuse_buf buf;
        std::memset(&buf, 0, sizeof(buf));
        const int size = ::fuse_session_receive_buf(se, &buf);
        if (size == -EINTR || size == -EAGAIN) {
            continue;
        }
        if (size <= 0) {
            std::free(buf.mem);
            return std::unexpected(os_error(size < 0 ? -size : EIO));
        }
        // fuser reads the kernel's capability word from struct fuse_init_in
        // (request.rs 982-990: flags, and flags2 << 32 when FUSE_INIT_EXT is
        // set); libfuse3 keeps no copy of it, and its conn->capable speaks
        // FUSE_CAP_* numbers. The INIT request is in BUF before libfuse3
        // processes it: header, then struct fuse_init_in.
        {
            struct fuse_in_header {
                uint32_t len;
                uint32_t opcode;
                uint64_t unique;
                uint64_t nodeid;
                uint32_t uid;
                uint32_t gid;
                uint32_t pid;
                uint32_t padding;
            };
            struct fuse_init_in {
                uint32_t major;
                uint32_t minor;
                uint32_t max_readahead;
                uint32_t flags;
                uint32_t flags2;
                uint32_t unused[11];
            };
            constexpr uint32_t kInitOpcode = 26; // FUSE_INIT, linux/fuse.h
            constexpr uint64_t kInitExt = 1ULL << 30;
            const size_t need = sizeof(fuse_in_header) + offsetof(fuse_init_in, flags2) +
                                sizeof(uint32_t);
            if (buf.size >= need && buf.mem != nullptr) {
                fuse_in_header header;
                std::memcpy(&header, buf.mem, sizeof(header));
                if (header.opcode == kInitOpcode) {
                    fuse_init_in init;
                    std::memset(&init, 0, sizeof(init));
                    std::memcpy(&init, static_cast<const char *>(buf.mem) + sizeof(header),
                                std::min(buf.size - sizeof(header), sizeof(init)));
                    uint64_t flags = init.flags;
                    if ((flags & kInitExt) != 0) {
                        flags |= static_cast<uint64_t>(init.flags2) << 32;
                    }
                    ::ovl::fuse::set_kernel_init_flags(flags);
                }
            }
        }
        ::fuse_session_process_buf(se, &buf);
        std::free(buf.mem);
        if (adapter_init_done(adapter)) {
            return {};
        }
    }
}

// The spawned loop threads (n_threads - 1 of them), started before main.rs
// forks the daemon: a daemonizing child inherits only the calling thread, so
// threads spawned after the fork were the only ones left (measured: 3 tasks in
// a daemonized mount configured with threads=32). Returns an error only if a
// thread cannot start.
std::expected<void, std::string> start_threads(SessionImpl &impl, size_t n_threads) {
    if (n_threads == 0) {
        return std::unexpected(std::string("n_threads"));
    }
    fuse_session *se = impl.se;
    for (size_t i = 1; i < n_threads; ++i) {
        // A thread that cannot start is not fatal, as in fuser: the loop runs
        // with the threads it has (fuser propagates the spawn error; the
        // adapter keeps serving rather than failing a mount that works).
        std::thread worker;
        try {
            worker = std::thread(loop_worker, se, std::ref(impl.error_lock),
                                 std::ref(impl.first_error), i);
        } catch (const std::exception &) {
            break;
        }
        impl.threads.push_back(std::move(worker));
    }
    impl.last_index = 0;
    return {};
}

// Everything after Session::new_: the workers join, then fuser's UmountOnDrop
// order (unmount before destroy; fuse_session_destroy alone leaks what
// fuse_session_mount strduped for the mountpoint).
std::expected<void, std::string> finish_session(SessionImpl &impl) {
    if (impl.threads.empty() && impl.se != nullptr) {
        // Nothing is reading the connection: this thread is the loop.
        loop_worker(impl.se, impl.error_lock, impl.first_error, 0);
    }
    if (impl.last_thread.joinable()) {
        impl.last_thread.join();
    }
    for (std::thread &t : impl.threads) {
        t.join();
    }
    fuse_session *se = impl.se;
    if (se != nullptr) {
        ::fuse_session_unmount(se);
        ::fuse_session_destroy(se);
    }
    impl.se = nullptr;
    impl.mounted = false;
    if (impl.first_error != 0) {
        return std::unexpected(os_error(impl.first_error));
    }
    return {};
}


} // namespace

// fuser: Session::new. Mounts the canonicalized mountpoint with the config's
// options; the INIT reply follows from the loop thread through Filesystem::init
// (libfuse3's init callback; fuser sends it before the loop starts).
std::expected<Session, std::string> Session::new_(Filesystem &fs, std::string_view mountpoint,
                                                  const Config &config) {
    if (has_option(config, MountOption::Kind::AutoUnmount) && config.acl == SessionACL::Owner) {
        return std::unexpected(std::string("auto_unmount requires acl != Owner, got: ") +
                               acl_debug(config.acl));
    }
    if (auto conflicts = check_option_conflicts(config); !conflicts.has_value()) {
        return std::unexpected(conflicts.error());
    }
    // fuser's MountImpl::new canonicalizes the mountpoint (realpath); a path
    // that does not resolve fails the mount there, before any mount(2).
    // A regular file is accepted as a mountpoint, as the oracle does on this
    // host (measured: both mount over the file and then answer EIO).
    char *canonical = ::realpath(std::string(mountpoint).c_str(), nullptr);
    if (canonical == nullptr) {
        return std::unexpected(os_error(errno));
    }
    std::string point(canonical);
    std::free(canonical);

    auto impl = std::make_shared<SessionImpl>();
    impl->config = config;
    impl->mountpoint = point;

    // AdapterState lives in fuse.cpp; the session keeps it alive for the whole
    // loop (libfuse3 only holds the pointer as userdata).
    std::shared_ptr<void> adapter = adapter_state_new(&fs, impl->config.acl);

    // The argv of fuse_session_new: fuser runs "rust-fuse -o a -o b ...
    // -o allow_other" through libfuse (mnt/mod.rs 31-57); libfuse3 parses the
    // same -o NAME pairs.
    struct fuse_args args = FUSE_ARGS_INIT(0, nullptr);
    auto add = [&args](const char *value) { return ::fuse_opt_add_arg(&args, value) == 0; };
    bool built = add("fuse-overlayfs");
    for (const MountOption &option : config.mount_options) {
        const std::string text = option.to_string();
        built = built && add("-o") && add(text.c_str());
    }
    const std::string acl = acl_option(config.acl);
    built = built && (acl.empty() || (add("-o") && add(acl.c_str())));
    if (!built) {
        ::fuse_opt_free_args(&args);
        return std::unexpected(std::string("cannot build the mount arguments"));
    }

    impl->se = ::fuse_session_new(
        &args, static_cast<const struct fuse_lowlevel_ops *>(adapter_lowlevel_ops(adapter.get())),
        adapter_lowlevel_ops_size(), adapter.get());
    ::fuse_opt_free_args(&args);
    if (impl->se == nullptr) {
        return std::unexpected(std::string("cannot create the FUSE session (an invalid mount "
                                           "option; libfuse3 reports it on stderr)"));
    }
    adapter_session_set(adapter.get(), impl->se);

    if (::fuse_session_mount(impl->se, impl->mountpoint.c_str()) != 0) {
        const int err = errno != 0 ? errno : EINVAL;
        ::fuse_session_destroy(impl->se);
        impl->se = nullptr;
        // fuser's Mount::new error, and what main.rs logs after "mount failed: "
        return std::unexpected(os_error(err));
    }
    impl->mounted = true;
    // The handshake, in this thread, one request at a time, through the
    // adapter's init callback: fuser sends the INIT reply inside Session::new
    // (session.rs 332-475) and fails new() on the filesystem's init error.
    // C++ deviation: fuse_session_loop is libfuse3's BLOCKING loop (it runs
    // until the session exits, it does not handshake and return); calling it
    // here consumed the whole session and the worker pool below never started
    // (measured: a mount with threads=32 ran one task). receive+process of the
    // INIT request is what fuse_loop_mt's do_init does.
    {
        std::expected<void, std::string> hs = handshake(impl->se, adapter.get());
        if (!hs.has_value()) {
            ::fuse_session_destroy(impl->se);
            impl->se = nullptr;
            return std::unexpected(hs.error());
        }
    }
    if (const int init_error = adapter_init_error(adapter.get()); init_error != 0) {
        ::fuse_session_destroy(impl->se);
        impl->se = nullptr;
        return std::unexpected(os_error(init_error));
    }
    // The adapter holds the session's state; the session holds the adapter.
    impl->adapter = std::move(adapter);

    Session session;
    session.impl_ = std::move(impl);
    return session;
}

Session::Session() = default;
Session::Session(Session &&other) noexcept = default;
Session &Session::operator=(Session &&other) noexcept = default;

// fuser UmountOnDrop: a session that was not spawned unmounts when it is
// destroyed (fuse_session_destroy unmounts). A spawned session's session object
// belongs to the BackgroundSession.
Session::~Session() {
    if (!impl_ || impl_->se == nullptr) {
        return;
    }
    ::fuse_session_destroy(impl_->se);
    impl_->se = nullptr;
    impl_->mounted = false;
}

std::expected<void, std::string> Session::unmount() {
    if (!impl_ || impl_->se == nullptr || !impl_->mounted) {
        return {};
    }
    ::fuse_session_unmount(impl_->se);
    impl_->mounted = false;
    return {};
}

Notifier Session::notifier() const { return Notifier(impl_ ? impl_->se : nullptr); }

int Session::as_fd() const {
    if (!impl_ || impl_->se == nullptr) {
        return -1;
    }
    return ::fuse_session_fd(impl_->se);
}

size_t Session::n_threads() const { return impl_ ? impl_->config.n_threads.value_or(1) : 1; }

// fuser Session::run (session.rs 243-330).
std::expected<void, std::string> Session::run() {
    if (!impl_ || impl_->se == nullptr) {
        return std::unexpected(std::string("session is not mounted"));
    }
    // The spawned threads are already running (started in new_); this thread is
    // the last worker, and finishes the session when the connection ends.
    if (impl_->threads.empty() && impl_->mounted) {
        loop_worker(impl_->se, impl_->error_lock, impl_->first_error, 0);
    }
    return finish_session(*impl_);
}

// fuser Session::spawn (session.rs 223-235): the loop in a background thread,
// the session object moving with it so that the mount lives as long as the
// BackgroundSession.
std::expected<BackgroundSession, std::string> Session::spawn() {
    if (!impl_ || impl_->se == nullptr) {
        return std::unexpected(std::string("session is not mounted"));
    }
    // The threads start HERE, in the process that will serve: main.rs forks the
    // daemon after Session::new_ (fuser does the same, mnt/fuse_pure.rs mounts
    // first and session.rs spawns the threads after), and a forked child keeps
    // only the calling thread, so threads started before the fork were lost
    // (measured: a daemonized mount with threads=32 ran 3 tasks).
    if (auto started = start_threads(*impl_, impl_->config.n_threads.value_or(1));
        !started.has_value()) {
        return std::unexpected(started.error());
    }
    auto guard = std::make_shared<BackgroundSession::Guard::State>();
    guard->impl = impl_; // the Session object keeps its copy only for notifier()
    spawned_ = true;
    try {
        guard->thread = std::thread([state = guard]() {
            // As run(): this thread is the last worker, then the teardown.
            if (state->impl->threads.empty() && state->impl->mounted) {
                loop_worker(state->impl->se, state->impl->error_lock, state->impl->first_error, 0);
            }
            std::expected<void, std::string> res = finish_session(*state->impl);
            std::lock_guard<std::mutex> lock(state->lock);
            state->finished = true;
            if (!res.has_value()) {
                state->error = res.error();
            }
        });
    } catch (const std::exception &) {
        return std::unexpected(std::string("cannot start the filesystem thread"));
    }
    BackgroundSession bg;
    bg.guard.state = std::move(guard);
    bg.notifier_ = Notifier(impl_->se);
    return bg;
}

std::expected<void, std::string> BackgroundSession::Guard::join() {
    if (!state) {
        return std::unexpected(std::string("BUG: no filesystem thread"));
    }
    if (state->thread.joinable()) {
        state->thread.join();
    }
    std::lock_guard<std::mutex> lock(state->lock);
    if (!state->error.empty()) {
        return std::unexpected(state->error);
    }
    return {};
}

std::expected<void, std::string> BackgroundSession::umount_and_join() {
    if (guard.state && guard.state->impl && guard.state->impl->se != nullptr &&
        guard.state->impl->mounted) {
        ::fuse_session_unmount(guard.state->impl->se);
        guard.state->impl->mounted = false;
    }
    return join();
}

} // namespace ovl::fuse
