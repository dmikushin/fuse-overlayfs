// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for process-related syscalls.
// All unsafe libc FFI calls are contained here.

#include "sys/process.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "error.hpp"
#include "log.hpp"
#include "sys/mod.hpp"

extern char **environ;

namespace ovl::sys {

namespace {

// Close FD unless it is one of the three standard streams the child needs.
void close_if_not_std(int fd) {
    if (fd > 2) {
        ::close(fd);
    }
}

// The exit code a Child reports for a status word, as the Rust call sites read
// it: `status.code().unwrap_or(-1)`. ExitStatus::code() is None for a child a
// signal ended, so a signalled child is -1 here, NOT the shell's 128 + signal:
// trashgit logs the number and a parity test greps that log line.
int status_code(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

// Build the argv/envp arrays execvpe() wants. The pointers stay valid as long
// as the vectors behind them do, i.e. until execvpe has replaced the image.
std::vector<char *> argv_of(const std::vector<std::string> &args_list) {
    std::vector<char *> argv;
    argv.reserve(args_list.size() + 1);
    for (const auto &a : args_list) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);
    return argv;
}

// The inherited environment with `env_add` laid over it, Command::env style.
std::vector<std::string> env_with(const std::vector<std::pair<std::string, std::string>> &env_add) {
    std::vector<std::string> env;
    std::vector<std::string> prefixes;
    prefixes.reserve(env_add.size());
    for (const auto &[key, value] : env_add) {
        (void)value;
        prefixes.push_back(key + "=");
    }
    for (char **e = environ; e != nullptr && *e != nullptr; ++e) {
        std::string_view entry(*e);
        // EVERY inherited entry whose key is being overridden goes: environ can
        // hold the same key twice, and execvpe() takes the first match, so
        // leaving a duplicate behind would let the child read the stale value.
        // Measured consequence for the trash classifier: a stale inherited
        // GIT_DIR would point git at the client's repository.
        bool overridden = false;
        for (const auto &prefix : prefixes) {
            if (entry.compare(0, prefix.size(), prefix) == 0) {
                overridden = true;
                break;
            }
        }
        if (!overridden) {
            env.emplace_back(entry);
        }
    }
    for (const auto &[key, value] : env_add) {
        env.push_back(key + "=" + value);
    }
    return env;
}

} // namespace

// Daemonize the process: fork, setsid, redirect stdio to /dev/null.
// Parent exits with status 0, child continues.
void daemonize() {
    // SAFETY: fork/setsid/dup2/close are standard POSIX process operations.
    // Called before any threads are spawned, so fork is safe.
    pid_t pid = ::fork();
    if (pid < 0) {
        LOG_ERROR("fork failed");
        ::exit(1);
    }
    if (pid > 0) {
        // Parent exits
        ::exit(0);
    }

    // Child: new session
    if (::setsid() < 0) {
        LOG_ERROR("setsid failed");
        ::exit(1);
    }

    // Redirect stdio to /dev/null
    int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        if (::dup2(devnull, 0) < 0 || ::dup2(devnull, 1) < 0 || ::dup2(devnull, 2) < 0) {
            LOG_ERROR("dup2 failed");
            ::exit(1);
        }
        if (devnull > 2) {
            ::close(devnull);
        }
    }

    // Rust: `let _ = libc::chdir(c"/")` -- a failure leaves the cwd as it was.
    (void)::chdir("/");
}

uint32_t geteuid() {
    // SAFETY: geteuid has no preconditions and cannot fail.
    return static_cast<uint32_t>(::geteuid());
}

// C++: Rust's runtime sets SIGPIPE to SIG_IGN before main() runs
// (std::rt::init), so every write to a closed pipe in the Rust daemon returns
// EPIPE and is handled. A C++ process keeps the default action, which kills it:
// the trash classifier writing `input` to a git that exited early would die
// where the Rust code got an ignorable Err. main() calls this.
void ignore_sigpipe() {
    struct sigaction action{};
    action.sa_handler = SIG_IGN;
    ::sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    ::sigaction(SIGPIPE, &action, nullptr);
}

// C++: not in sys/process.rs; see the note in process.hpp.
std::expected<Spawned, int>
spawn_piped(std::string_view program, const std::vector<std::string> &args,
            const std::vector<std::pair<std::string, std::string>> &env_add, std::string_view cwd) {
    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    int status_pipe[2] = {-1, -1};

    // O_CLOEXEC on every end: nothing here leaks into the child except the
    // ends that are dup2()ed onto 0/1/2.
    if (::pipe2(stdin_pipe, O_CLOEXEC) < 0) {
        return std::unexpected(errno);
    }
    if (::pipe2(stdout_pipe, O_CLOEXEC) < 0) {
        int saved = errno;
        ::close(stdin_pipe[0]);
        ::close(stdin_pipe[1]);
        return std::unexpected(saved);
    }
    if (::pipe2(stderr_pipe, O_CLOEXEC) < 0) {
        int saved = errno;
        ::close(stdin_pipe[0]);
        ::close(stdin_pipe[1]);
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        return std::unexpected(saved);
    }
    if (::pipe2(status_pipe, O_CLOEXEC) < 0) {
        int saved = errno;
        ::close(stdin_pipe[0]);
        ::close(stdin_pipe[1]);
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[0]);
        ::close(stderr_pipe[1]);
        return std::unexpected(saved);
    }

    std::string program_str(program);
    std::string cwd_str(cwd);
    // Command::new(program).args(..) puts PROGRAM at argv[0], and the sh -c
    // call sites of the trash classifier need it there: without it sh reads the
    // flag string as argv[0] and the script as a file name to run.
    std::vector<std::string> argv_strings;
    argv_strings.reserve(args.size() + 1);
    argv_strings.push_back(program_str);
    for (const auto &a : args) {
        argv_strings.push_back(a);
    }
    std::vector<char *> argv = argv_of(argv_strings);
    std::vector<std::string> env_strings = env_with(env_add);
    std::vector<char *> envp = argv_of(env_strings);

    pid_t pid = ::fork();
    if (pid < 0) {
        int saved = errno;
        for (int fd : {stdin_pipe[0], stdin_pipe[1], stdout_pipe[0], stdout_pipe[1], stderr_pipe[0],
                       stderr_pipe[1], status_pipe[0], status_pipe[1]}) {
            ::close(fd);
        }
        return std::unexpected(saved);
    }

    if (pid == 0) {
        // Child. Only async-signal-safe calls from here on: no allocation, no
        // logging. A failure is reported to the parent through status_pipe,
        // which is close-on-exec, so a successful exec() closes it and the
        // parent reads EOF instead of an errno.
        ::dup2(stdin_pipe[0], 0);
        ::dup2(stdout_pipe[1], 1);
        ::dup2(stderr_pipe[1], 2);
        close_if_not_std(stdin_pipe[0]);
        close_if_not_std(stdin_pipe[1]);
        close_if_not_std(stdout_pipe[0]);
        close_if_not_std(stdout_pipe[1]);
        close_if_not_std(stderr_pipe[0]);
        close_if_not_std(stderr_pipe[1]);
        close_if_not_std(status_pipe[0]);

        if (!cwd_str.empty() && ::chdir(cwd_str.c_str()) < 0) {
            int err = errno;
            ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
            (void)written;
            ::_exit(127);
        }

        ::execvpe(program_str.c_str(), argv.data(), envp.data());
        int err = errno;
        ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
        (void)written;
        ::_exit(127);
    }

    // Parent: drop the child's ends.
    ::close(stdin_pipe[0]);
    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[1]);
    ::close(status_pipe[1]);

    int child_errno = 0;
    ssize_t got;
    do {
        got = ::read(status_pipe[0], &child_errno, sizeof(child_errno));
    } while (got < 0 && errno == EINTR);
    ::close(status_pipe[0]);

    if (got == static_cast<ssize_t>(sizeof(child_errno))) {
        // The child failed before or during exec(): reap it and report the
        // error the way Command::spawn would, instead of handing back a pid
        // that will only ever show exit code 127.
        int status = 0;
        pid_t reaped;
        do {
            reaped = ::waitpid(pid, &status, 0);
        } while (reaped < 0 && errno == EINTR);
        ::close(stdin_pipe[1]);
        ::close(stdout_pipe[0]);
        ::close(stderr_pipe[0]);
        return std::unexpected(child_errno);
    }

    Spawned out;
    out.pid = static_cast<int>(pid);
    out.stdin_write.reset(stdin_pipe[1]);
    out.stdout_read.reset(stdout_pipe[0]);
    out.stderr_read.reset(stderr_pipe[0]);
    return out;
}

// C++: not in sys/process.rs; see the note in process.hpp.
std::expected<std::optional<int>, int> try_wait(int pid) {
    int status = 0;
    pid_t ret = ::waitpid(pid, &status, WNOHANG);
    if (ret < 0) {
        return std::unexpected(errno);
    }
    if (ret == 0) {
        return std::optional<int>(std::nullopt);
    }
    return std::optional<int>(status_code(status));
}

// C++: not in sys/process.rs; see the note in process.hpp.
void kill(int pid) { ::kill(pid, SIGKILL); }

// C++: not in sys/process.rs; see the note in process.hpp.
std::expected<int, int> wait(int pid) {
    int status = 0;
    pid_t ret;
    do {
        ret = ::waitpid(pid, &status, 0);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0) {
        return std::unexpected(errno);
    }
    return status_code(status);
}

} // namespace ovl::sys
