// fuse-overlayfs: Overlay Filesystem in Userspace
//
// Copyright (C) 2018 Giuseppe Scrivano <giuseppe@scrivano.org>
// Copyright (C) 2018-2020 Red Hat Inc.
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Translated from src/main.rs (commit 04ca1ff). The ORDER of the steps is the
// specification and must not change: paths made absolute before the
// daemonizing fork (2010ff3: the fork chdirs to /, and upperdir=upper then
// measured nothing), the logger configured before any log line (2962b17),
// the session and its mount created before daemonize (libfuse3 calls geteuid
// during the mount, and a forked daemon would run them with the parent's
// cached identity), and threads of our own started only after the fork
// (2010ff3: fork copies the calling thread only, and a lock the lost thread
// held stays held in the daemon forever).

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <signal.h>
#include <thread>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <variant>
#include <string>
#include <string_view>
#include <vector>

#include "config.hpp"
#include "error.hpp"
#include "fuse/fuse.hpp"
#include "layer.hpp"
#include "log.hpp"
#include "main.hpp"
#include "node.hpp"
#include "overlay.hpp"
#include "quota.hpp"
#include "snapshot.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/openat2.hpp"
#include "sys/process.hpp"
#include "util.hpp"

namespace {

/// Open (create MODE) PATH and take flock(LOCK_EX|LOCK_NB) on it.
std::expected<int, std::string> take_mount_lock(const std::string &path, uint32_t mode) {
    // Rust: OpenOptions::new().read(true).write(true).create(true).mode(mode)
    // .custom_flags(O_NOFOLLOW | O_CLOEXEC).open(path).map_err(|e| format!("open: {}", e))
    const int fd =
        ::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, static_cast<mode_t>(mode));
    if (fd < 0) {
        return std::unexpected(std::format("open: {}", ovl::FsError::last().to_string()));
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int e = errno;
        ::close(fd);
        if (e == EWOULDBLOCK) {
            return std::unexpected(
                std::string("held by another process (a daemon still serves this mount)"));
        }
        return std::unexpected(std::format("flock: {}", ovl::FsError::from_errno(e).to_string()));
    }
    return fd;
}

/// FUSE worker threads without -o threads=N.
constexpr size_t DEFAULT_THREADS = 8;

/// Rust: std::path::absolute -- make P absolute lexically, without touching
/// the filesystem: join it to the current directory and drop "." and ""
/// components; ".." is KEPT (its meaning is resolved by the kernel later, or
/// by the openat2 walk). A //-prefixed path that does not start with "///"
/// keeps both slashes; a trailing slash survives the dropped components.
/// Verified against Rust 1.85 (the crate's rust-version, where components()
/// keeps a ".." and a //-prefix yields RootDir + CurDir): 14792 generated
/// paths, 0 differences (probe: ~/scratch/fuse-overlayfs/cpp-port/mainq).
std::expected<std::string, int> make_absolute(std::string_view p) {
    if (p.empty()) {
        // Rust: Error::new(InvalidInput, "cannot make an empty path absolute")
        return std::unexpected(EINVAL);
    }
    std::string joined;
    bool prefix2 = false;
    if (p.front() == '/') {
        joined = std::string(p);
        // MSRV 1.85: a //-prefixed path not starting with "///" has RootDir +
        // one CurDir component and no empty Normal component.
        if (p.compare(0, 3, "///") != 0 && p.size() >= 2 && p[1] == '/') {
            prefix2 = true;
        }
    } else {
        std::vector<char> cwd(4096);
        for (;;) {
            if (::getcwd(cwd.data(), cwd.size()) != nullptr) {
                break;
            }
            if (errno != ERANGE) {
                return std::unexpected(errno);
            }
            cwd.resize(cwd.size() * 2);
        }
        joined = std::string(cwd.data());
        joined.push_back('/');
        joined.append(p);
    }
    std::vector<std::string_view> parts;
    size_t i = 0;
    while (i < joined.size()) {
        size_t j = joined.find('/', i);
        if (j == std::string::npos) {
            j = joined.size();
        }
        const std::string_view comp(joined.data() + i, j - i);
        if (!comp.empty() && comp != ".") {
            parts.push_back(comp);
        }
        i = j + 1;
    }
    std::string out = prefix2 ? "//" : "/";
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k != 0) {
            out.push_back('/');
        }
        out.append(parts[k]);
    }
    if (joined.size() > 1 && joined.back() == '/' && out.back() != '/') {
        out.push_back('/');
    }
    return out;
}

/// Rust: [String].join(":") after replacing every ':' in each element by
/// "\\:" (main.rs: "Each directory made absolute; a literal ':' stays
/// escaped").
std::string escape_and_join(const std::vector<std::string> &dirs) {
    std::string out;
    for (size_t i = 0; i < dirs.size(); ++i) {
        if (i != 0) {
            out.push_back(':');
        }
        for (char c : dirs[i]) {
            if (c == ':') {
                out.append("\\:");
            } else {
                out.push_back(c);
            }
        }
    }
    return out;
}

void set_limits();
void setup_sigusr1();
void check_writeable_proc();
/// Rust: wait_session. Its result and the "gone" check are done in main(),
/// because a "gone" connection exits the process from inside it.
std::expected<void, std::string> wait_session_join(ovl::fuse::BackgroundSession &bg);

} // namespace

namespace {

/// Rust: fn main() -- the daemon's own body, split out of main() so that an
/// allocation failure inside it (the handshake's 16 MiB buffer, the argument
/// vectors, the session) ends as a message and an exit code. main() is not a
/// thread entry point, but an exception that reaches it is std::terminate
/// exactly the same -- and by then the mount may already exist. Unwinding out
/// of run_main destroys the Session, whose UmountOnDrop unmounts.
int run_main(int argc, char **argv) {
    // Rust: the std runtime ignores SIGPIPE at process start (lang_start calls
    // rtinit before main), so a write to a pipe whose reader is gone returns
    // EPIPE instead of killing the process -- the trash classifier writes the
    // object list to git's stdin and sees a failed write when git exits first.
    // C++: the default action of SIGPIPE terminates the process, so the same
    // disposition is set here, before any thread, fork or write; the syscall
    // lives in sys::process (the Rust unsafe boundary).
    ovl::sys::ignore_sigpipe();

    std::vector<std::string> args;
    args.reserve(argc > 0 ? static_cast<size_t>(argc) : 1);
    for (int i = 0; i < argc; ++i) {
        args.emplace_back(argv[i] == nullptr ? "" : argv[i]);
    }
    if (args.size() == 4 && args[1] == "--snapshot") {
        // The daemon resolves the directory: relative to the caller, not to /.
        const auto dir = make_absolute(args[3]);
        return ovl::snapshot::client(args[2], dir ? *dir : args[3]);
    }
    // Rust: --help/-h and --version/-V print and exit 0 INSIDE parse_args's
    // argv loop, in order with every other element (config.rs 243-251), so the
    // first element that exits or fails decides: `-o max_upper_bytes=abc
    // --help` is "invalid max_upper_bytes value: abc (bytes)" and `-V -V
    // -oupperdir=/u,threads=` is the version. C++: parse_args is pure and
    // reports which of the three the loop ended in (ovl::ParseExit); main
    // acts on it here, where the Rust exit was.
    auto parsed = ovl::parse_args(args);
    if (!parsed) {
        if (std::holds_alternative<ovl::HelpRequest>(parsed.error())) {
            ovl::print_help(args.empty() ? std::string_view() : std::string_view(args[0]));
            std::exit(0);
        }
        if (std::holds_alternative<ovl::VersionRequest>(parsed.error())) {
            ovl::print_version();
            std::exit(0);
        }
        // Rust: eprintln!("fuse-overlayfs: {}", e); std::process::exit(1);
        std::fprintf(stderr, "fuse-overlayfs: %s\n",
                     std::get<ovl::ParseMessage>(parsed.error()).message.c_str());
        std::exit(1);
    }
    ovl::OverlayConfig config = std::move(*parsed);
    // Paths kept as strings and used after the daemonizing fork, which
    // changes the directory to /: made absolute now (lexically, against the
    // caller's directory), or the quota would measure, and the trash would
    // write, relative to / (a daemonized mount with upperdir=upper counted
    // nothing).
    if (config.lowerdir) {
        // Each directory made absolute; a literal ':' stays escaped.
        std::vector<std::string> dirs;
        for (const std::string &d : ovl::parse_lowerdir(*config.lowerdir)) {
            auto a = make_absolute(d);
            // Rust: std::path::absolute(d).ok().and_then(|a| a.to_str().map(str::to_string))
            // .unwrap_or_else(|| d.clone()): to_str fails on bytes that are
            // not UTF-8, and then the RELATIVE d is kept -- which after the
            // daemonizing fork (chdir /) resolves from /, the very defect
            // 2010ff3 fixed for the UTF-8 case. Kept for fidelity: an earlier
            // made-absolute value would be the only difference.
            dirs.push_back(a && ovl::is_valid_utf8(*a) ? *a : d);
        }
        *config.lowerdir = escape_and_join(dirs);
    }
    for (std::optional<std::string> *p :
         {&config.upperdir, &config.trash, &config.mountpoint, &config.workdir}) {
        // Rust: if let Ok(a) = std::path::absolute(&*s) { if let Some(a) = a.to_str()
        // { *s = a.to_string(); } } -- an error keeps S.
        if (p->has_value()) {
            auto a = make_absolute(**p);
            if (a && ovl::is_valid_utf8(*a)) {
                *p = std::move(*a);
            }
        }
    }

    // Initialize logger after config parsing so --debug can set the level.
    //
    // Rust: if let Ok(log_path) = env::var("FUSE_OVERLAYFS_DEBUG_LOG") {
    //     let file = OpenOptions::new().create(true).append(true).open(&log_path)
    //         .expect("cannot open debug log file");
    //     Builder::new().filter_level(Debug).target(Target::Pipe(file)).init();
    // } else {
    //     filter_level(config.debug ? Debug : Warn), parse_default_env(),
    //     format("fuse-overlayfs: {}", record.args())
    // }
    const char *log_path = std::getenv("FUSE_OVERLAYFS_DEBUG_LOG");
    int log_fd = -1;
    if (log_path != nullptr) {
        log_fd = ::open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (log_fd < 0) {
            // C++ deviation: Rust's .expect aborts the process here (exit 101).
            // AGENTS.md forbids an abort, and a mount the caller just asked for
            // is worse lost than logged elsewhere.
            std::fprintf(stderr, "fuse-overlayfs: cannot open debug log file %s: %s\n", log_path,
                         ovl::FsError::last().to_string().c_str());
        }
    }
    if (log_fd >= 0) {
        ovl::log::set_format(ovl::log::Format::EnvLogger);
        ovl::log::set_sink(log_fd);
        ovl::log::set_level(ovl::log::Level::Debug);
    } else {
        ovl::log::set_format(ovl::log::Format::Prefix);
        ovl::log::set_sink(2);
        ovl::log::set_level(config.debug ? ovl::log::Level::Debug : ovl::log::Level::Warn);
        ovl::log::parse_env_filter();
    }

    // Validate required options
    if (!config.lowerdir) {
        LOG_ERROR("no lowerdir specified");
        std::exit(1);
    }
    const std::string lowerdir = *config.lowerdir;
    if (!config.mountpoint) {
        LOG_ERROR("no mountpoint specified");
        std::exit(1);
    }
    const std::string mountpoint = *config.mountpoint;
    if (config.redirect_dir && *config.redirect_dir != "off") {
        LOG_ERROR("fuse-overlayfs only supports redirect_dir=off");
        std::exit(1);
    }

    // Raise RLIMIT_NOFILE
    set_limits();

    // Check if /proc is writable
    check_writeable_proc();

    // Initialize workdir
    std::optional<ovl::sys::UniqueFd> workdir_fd;
    if (config.workdir) {
        auto fd = ovl::sys::open_trusted(*config.workdir, O_DIRECTORY, 0);
        if (!fd) {
            LOG_ERROR("cannot open workdir {}: {}", *config.workdir, fd.error().to_string());
            std::exit(1);
        }
        workdir_fd = std::move(*fd);
    }
    const int workdir_raw_fd = workdir_fd ? workdir_fd->as_raw_fd() : -1;

    // Before anything opens the upper: restore replaces the directory.
    if (config.restore) {
        if (auto r = ovl::snapshot::restore(*config.restore, *config.upperdir); !r) {
            LOG_ERROR("restore {}: {}; not mounting {}", *config.restore, r.error(), mountpoint);
            std::exit(1);
        }
    }

    // Initialize layers
    auto layers = ovl::layer::init_layers(
        lowerdir,
        config.upperdir ? std::optional<std::string_view>(*config.upperdir) : std::nullopt,
        config.nfs_filehandles, config.xattr_permissions);
    if (!layers) {
        LOG_ERROR("{}", layers.error());
        std::exit(1);
    }

    if (config.debug) {
        LOG_DEBUG("uid={}", config.uid_str ? *config.uid_str : "unchanged");
        LOG_DEBUG("gid={}", config.gid_str ? *config.gid_str : "unchanged");
        LOG_DEBUG("upperdir={}", config.upperdir ? *config.upperdir : "NOT USED");
        LOG_DEBUG("workdir={}", config.workdir ? *config.workdir : "NOT USED");
        LOG_DEBUG("lowerdir={}", lowerdir);
        LOG_DEBUG("mountpoint={}", mountpoint);
        LOG_DEBUG("plugins={}", config.plugins ? *config.plugins : "<none>");
        LOG_DEBUG("fsync={}", config.fsync ? "enabled" : "disabled");
    }

    // Build mount options and ACL for fuser from parsed config
    auto [fuse_options, acl] = ovl::main::build_fuse_mount_options(config.fuse_options);

    // SELinux context= is consumed by config parsing (not passed to FUSE),
    // matching the C code's fuse_opt_parse template behavior.

    const bool foreground = config.foreground;

    // Configure multithreading
    // A fixed default, not one per CPU: a host runs ~150 mounts, and one
    // worker per CPU (88) made ~13k threads; a client that needs more says so.
    const size_t n_threads = config.threads > 0 ? config.threads : DEFAULT_THREADS;

    ovl::fuse::Config fuse_config; // Rust: fuser::Config::default()
    fuse_config.mount_options = fuse_options;
    fuse_config.acl = acl;
    // Rust: cfg!(target_os = "android") ? Some(1) : Some(n_threads).
    fuse_config.n_threads = n_threads;
    fuse_config.clone_fd = true;

    // lockfile=PATH: PATH.alive held from before the mount until this process
    // exits (the descriptor is inherited by the daemonized child and never
    // closed); PATH.busy is opened here: the daemon's own open file
    // description, OFD-write-locked while a handle is open (overlay::BusyLock);
    // callers query it with F_OFD_GETLK.
    std::optional<ovl::sys::UniqueFd> busy_fd;
    // Rust: std::mem::forget(fd) -- the descriptor must outlive main's scope;
    // this namespace-scope value is what main's scope is to the Rust File.
    static std::optional<ovl::sys::UniqueFd> alive_fd;
    if (config.lockfile) {
        const std::string &path = *config.lockfile;
        auto alive = take_mount_lock(path + ".alive", 0644);
        if (!alive) {
            LOG_ERROR("lockfile {}.alive: {}; not mounting {}", path, alive.error(), mountpoint);
            std::exit(1);
        }
        alive_fd.emplace(*alive);
        const std::string busy_path = path + ".busy";
        const int fd = ::open(busy_path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            LOG_ERROR("lockfile {}.busy: {}; not mounting {}", path,
                      ovl::FsError::last().to_string(), mountpoint);
            std::exit(1);
        }
        busy_fd.emplace(fd);
    }

    // Rust: let notifier_lock = Arc::new(std::sync::OnceLock::new()); the
    // struct takes only the Arc handle, set once after the session exists.
    auto notifier_lock = std::make_shared<ovl::NotifierSlot>();
    ovl::quota::init(config.max_upper_bytes, config.upperdir ? &*config.upperdir : nullptr);
    if (config.restore) {
        ovl::quota::measure_now();
    }
    std::optional<ovl::snapshot::Server> control;
    if (config.control) {
        auto server =
            ovl::snapshot::Server::open(*config.control, *config.upperdir, mountpoint);
        if (!server) {
            LOG_ERROR("control: {}; not mounting {}", server.error(), mountpoint);
            std::exit(1);
        }
        control.emplace(std::move(*server));
    }
    // Never destroyed: the control thread uses it until the process ends.
    static ovl::OverlayFs &fs =
        *new ovl::OverlayFs(std::move(config), std::move(*layers), workdir_raw_fd, notifier_lock,
                            ovl::BusyLock(std::move(busy_fd)));

    // Mount the filesystem (this creates the FUSE session and mounts)
    LOG_INFO("mounting on {} with {} threads", mountpoint, n_threads);
    auto session = ovl::fuse::Session::new_(fs, mountpoint, fuse_config);
    if (!session) {
        LOG_ERROR("mount failed: {}", session.error());
        std::exit(1);
    }

    // Make the notifier available to the filesystem for cache invalidation.
    // Rust: let _ = notifier_lock.set(session.notifier());
    ovl::set_notifier(notifier_lock, session->notifier());
    if (control) {
        control->barrier = session->barrier();
    }
    // Our own copy of the connection's descriptor: when the session loop
    // ends, it tells whether the kernel already ended the connection.
    std::optional<ovl::sys::UniqueFd> fuse_fd;
    {
        const int fd = session->as_fd();
        const int own = fd >= 0 ? ::fcntl(fd, F_DUPFD_CLOEXEC, 3) : -1;
        if (own >= 0) {
            fuse_fd.emplace(own);
        }
    }

    // Daemonize if not running in foreground (must happen before spawning threads)
    if (!foreground) {
        ovl::sys::daemonize();
    }

    // Register SIGUSR1 handler after daemonize (fork kills non-calling threads)
    setup_sigusr1();
    // Threads of our own start only now, for the same reason.
    ovl::quota::start();
    if (control) {
        ovl::snapshot::start(std::move(*control), fs);
    }

    // Run the FUSE event loop (spawns worker threads internally)
    auto spawned = session->spawn();
    if (!spawned) {
        LOG_ERROR("session error: {}", spawned.error());
        std::exit(1);
    }
    ovl::fuse::BackgroundSession bg = std::move(*spawned);

    // The loop ends when the connection ends. When the kernel already ended
    // it (the filesystem was unmounted: fusermount3 -u, umount), the mount is
    // gone and the mountpoint may hold a NEWER mount; fuser's unmount on drop
    // (its is_mounted takes POLLERR for "mounted") would then unmount that
    // one by path: a mount made right after ours was unmounted vanished about
    // 1 in 100 cycles (tests/test-unmount-race.sh). So the daemon exits
    // without unmounting; it unmounts only a connection still alive.
    // Rust: if !wait_session(bg, fuse_fd) { std::process::exit(1); }
    auto res = wait_session_join(bg);
    const bool gone = fuse_fd && ovl::sys::fuse_connection_gone(fuse_fd->as_raw_fd());
    if (!res.has_value()) {
        LOG_ERROR("session error: {}", res.error());
    }
    const bool ok = res.has_value();
    if (gone) {
        std::exit(ok ? 0 : 1);
    }
    if (!ok) {
        std::exit(1);
    }
    return 0;
}

} // namespace

/// The process entry point. Everything that reaches here is an exception no
/// narrower handler expected; it is answered with a message and exit 1 rather
/// than std::terminate, which would abort with the mount still in place
/// (AGENTS.md "No crashes"). The message names the daemon, the cause and the
/// exit, because a daemonized mount's stderr may only be the journal.
int main(int argc, char **argv) {
    try {
        return run_main(argc, argv);
    } catch (const std::bad_alloc &) {
        std::fprintf(stderr, "fuse-overlayfs: out of memory; exiting\n");
        return 1;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "fuse-overlayfs: %s; exiting\n", e.what());
        return 1;
    }
}

namespace {

std::expected<void, std::string> wait_session_join(ovl::fuse::BackgroundSession &bg) {
    // Rust: let res = guard.join(); -- Ok(Ok(())) clean, Ok(Err(e)) the loop's
    // error, Err(_) a panicked thread; the C++ guard folds the last two into
    // one message, so the "panicked" wording of Rust cannot be told apart.
    return bg.guard.join();
}

} // namespace

namespace {

void set_limits() {
    // Rust: rustix getrlimit/setrlimit on RLIMIT_NOFILE: current = maximum =
    // the hard limit; a failure logs and continues.
    struct rlimit rlim{};
    if (::getrlimit(RLIMIT_NOFILE, &rlim) != 0) {
        return;
    }
    rlim.rlim_cur = rlim.rlim_max;
    if (::setrlimit(RLIMIT_NOFILE, &rlim) != 0) {
        LOG_WARN("cannot set nofile rlimit: {}", ovl::FsError::last().to_string());
    }
}

void check_writeable_proc() {
    // Rust: let c_proc = CString::new("/proc").unwrap();
    static const char c_proc[] = "/proc";
    auto sfs = ovl::sys::statfs(c_proc);
    if (!sfs) {
        LOG_WARN("error stating /proc");
        return;
    }
    // The value <linux/magic.h> calls PROC_SUPER_MAGIC. It is not taken from that macro because
    // bionic's <sys/vfs.h> already includes it, so a local of that name would be a redefinition
    // (measured: "expected unqualified-id" at the declaration, NDK r28c); the value is the same
    // in both libcs' <linux/magic.h>.
    constexpr long kProcSuperMagic = 0x9fa0;
    if (static_cast<int64_t>(sfs->f_type) != kProcSuperMagic) {
        LOG_WARN("invalid file system type found on /proc: {}, expected {}", sfs->f_type,
                 kProcSuperMagic);
        return;
    }
    auto stvfs = ovl::sys::statvfs(c_proc);
    if (stvfs && (stvfs->f_flag & ST_RDONLY) != 0) {
        LOG_WARN("/proc seems to be mounted as readonly, it can lead to unexpected failures");
    }
}

/// Rust: setup_sigusr1 -- a thread waits for SIGUSR1 and writes the node
/// counters to LOG_FD (the debug log when FUSE_OVERLAYFS_DEBUG_LOG is set,
/// stderr otherwise, which may be /dev/null after daemonize).
///
/// Rust uses signal_hook::iterator::Signals, which installs a sigaction
/// handler that writes the signal number to a self-pipe and hands the read end
/// to a thread that loops over signals.forever(). C++ does the same with a
/// pipe whose write end is the handler (a pipe write is async-signal-safe
/// where a mutex is not). The flag HANDLER_INSTALLED stands in for
/// signal_hook's "cannot register" error.
static std::atomic<int> SIGUSR1_PIPE_W = -1;

extern "C" void sigusr1_handler(int sig) {
    const int w = SIGUSR1_PIPE_W.load(std::memory_order_relaxed);
    if (w >= 0) {
        const unsigned char b = static_cast<unsigned char>(sig);
        // A full pipe loses a report; the next signal still arrives.
        const ssize_t ignored = ::write(w, &b, 1);
        (void)ignored;
    }
}

void setup_sigusr1() {
    // Open a persistent log fd for SIGUSR1 output (survives daemonize).
    // Falls back to stderr (which may be /dev/null after daemonize).
    int log_fd = 2;
    const char *log_path = std::getenv("FUSE_OVERLAYFS_DEBUG_LOG");
    if (log_path != nullptr) {
        const int fd = ::open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (fd >= 0) {
            log_fd = fd;
        }
    }

    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        LOG_WARN("cannot register SIGUSR1 handler: {}", ovl::FsError::last().to_string());
        return;
    }
    struct sigaction sa{};
    sa.sa_handler = sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    if (::sigaction(SIGUSR1, &sa, nullptr) != 0) {
        LOG_WARN("cannot register SIGUSR1 handler: {}", ovl::FsError::last().to_string());
        ::close(fds[0]);
        ::close(fds[1]);
        return;
    }
    SIGUSR1_PIPE_W.store(fds[1], std::memory_order_relaxed);
    try {
        std::thread([r = fds[0], log_fd] {
            for (;;) {
                unsigned char b;
                ssize_t n;
                do {
                    n = ::read(r, &b, 1);
                } while (n < 0 && errno == EINTR);
                if (n <= 0) {
                    return;
                }
                // A thread body: the report allocates (its string), and an
                // exception escaping here would end the process on SIGUSR1.
                // A report that cannot be built is dropped; the signal is a
                // diagnostic and the next one retries.
                try {
                    const uint64_t inodes = ovl::STAT_INODES.load(std::memory_order_relaxed);
                    const uint64_t nodes = ovl::STAT_NODES.load(std::memory_order_relaxed);
                    const bool passthrough = ovl::STAT_PASSTHROUGH.load(std::memory_order_relaxed);
                    std::string msg = "# INODES: " + std::to_string(inodes) +
                                      "\n# NODES: " + std::to_string(nodes) +
                                      "\n# PASSTHROUGH: " + (passthrough ? "enabled" : "disabled") +
                                      "\n";
                    const size_t len = msg.size();
                    size_t off = 0;
                    while (off < len) {
                        const ssize_t w = ::write(log_fd, msg.data() + off, len - off);
                        if (w < 0) {
                            if (errno == EINTR) {
                                continue;
                            }
                            break;
                        }
                        off += static_cast<size_t>(w);
                    }
                } catch (...) {
                    // Report dropped; nothing else in this thread allocates.
                }
            }
        }).detach();
    } catch (const std::exception &e) {
        // std::system_error for a refused thread, std::bad_alloc for the state
        // object it allocates: either way there is no handler thread.
        LOG_WARN("cannot register SIGUSR1 handler: {}", e.what());
    }
}

} // namespace
