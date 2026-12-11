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
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
};

struct BackgroundSession::Guard::State {
    std::thread thread;
    std::shared_ptr<SessionImpl> impl;
    std::mutex lock;
    bool finished = false;
    std::string error;
};

namespace {

// The run() body of a Session::Impl, as fuser session.rs 243-330.
std::expected<void, std::string> run_impl(SessionImpl &impl) {
    const size_t n_threads = impl.config.n_threads.value_or(1);
    if (n_threads == 0) {
        return std::unexpected(std::string("n_threads"));
    }
    // fuser session.rs 271-286: with clone_fd each loop thread gets its own
    // /dev/fuse fd (FUSE_DEV_IOC_CLONE); libfuse3's loop config carries both
    // the thread count and the same switch.
    struct fuse_loop_config *loop_config = ::fuse_loop_cfg_create();
    if (loop_config == nullptr) {
        return std::unexpected(std::string("n_threads"));
    }
    ::fuse_loop_cfg_set_clone_fd(loop_config, impl.config.clone_fd ? 1 : 0);
    ::fuse_loop_cfg_set_max_threads(loop_config, static_cast<unsigned int>(n_threads));
    // fuser's threads never idle out (session.rs 288-304: n_threads threads
    // for the life of the loop); libfuse3's default of 10 idle threads would
    // spawn and join a thread per burst, so the pool is the thread count.
    ::fuse_loop_cfg_set_idle_threads(loop_config, static_cast<unsigned int>(n_threads));
    const int res = ::fuse_session_loop_mt(impl.se, loop_config);
    // fuse_session_destroy after the loop (fuser: the Session's UmountOnDrop,
    // which fuse_session_destroy performs).
    ::fuse_session_destroy(impl.se);
    ::fuse_loop_cfg_destroy(loop_config);
    impl.se = nullptr;
    impl.mounted = false;
    if (res < 0) {
        const int err = -res;
        return std::unexpected(os_error(err));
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
        return std::unexpected(os_error(err));
    }
    impl->mounted = true;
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
    return run_impl(*impl_);
}

// fuser Session::spawn (session.rs 223-235): the loop in a background thread,
// the session object moving with it so that the mount lives as long as the
// BackgroundSession.
std::expected<BackgroundSession, std::string> Session::spawn() {
    if (!impl_ || impl_->se == nullptr) {
        return std::unexpected(std::string("session is not mounted"));
    }
    auto guard = std::make_shared<BackgroundSession::Guard::State>();
    guard->impl = impl_; // the Session object keeps its copy only for notifier()
    spawned_ = true;
    try {
        guard->thread = std::thread([state = guard]() {
            std::expected<void, std::string> res = run_impl(*state->impl);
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
