// SPDX-License-Identifier: GPL-2.0-or-later
//
// Raw syscalls of the FUSE mount layer; see sys/mount.hpp for why they live
// here and which fuser/nix/std call each one replaces.

#include "sys/mount.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <string>
#include <vector>

namespace ovl::sys {

namespace {

// The inherited environment with `env_add` laid over it, Command::env style:
// every inherited entry whose key is being added goes, so the child cannot
// read a stale duplicate (environ can hold one key twice).
std::vector<std::string> env_with(const std::vector<std::pair<std::string, std::string>> &env_add) {
    std::vector<std::string> env;
    std::vector<std::string> prefixes;
    prefixes.reserve(env_add.size());
    for (const auto &[key, value] : env_add) {
        (void)value;
        prefixes.push_back(key + "=");
    }
    for (char **e = ::environ; e != nullptr && *e != nullptr; ++e) {
        std::string_view entry(*e);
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

// The argv/envp arrays execvpe() wants; the strings stay alive until exec.
std::vector<char *> argv_of(const std::vector<std::string> &list) {
    std::vector<char *> out;
    out.reserve(list.size() + 1);
    for (const auto &s : list) {
        out.push_back(const_cast<char *>(s.c_str()));
    }
    out.push_back(nullptr);
    return out;
}

void close_all(std::initializer_list<int> fds) {
    for (int fd : fds) {
        if (fd >= 0) {
            ::close(fd);
        }
    }
}

} // namespace

std::expected<void, int> mount(std::string_view source, std::string_view target,
                               std::string_view fstype, unsigned long flags,
                               std::string_view data) {
    // nix::mount::mount copies its arguments into CStrings for the same
    // reason: a string_view is not NUL-terminated.
    const std::string src(source), tgt(target), type(fstype), opts(data);
    if (::mount(src.c_str(), tgt.c_str(), type.c_str(), flags, opts.c_str()) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

std::expected<void, int> umount(std::string_view target) {
    const std::string tgt(target);
    if (::umount(tgt.c_str()) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

std::expected<void, int> umount2(std::string_view target, int flags) {
    const std::string tgt(target);
    if (::umount2(tgt.c_str(), flags) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

std::expected<SocketPair, int> unix_stream_pair() {
    int fds[2] = {-1, -1};
    // std's UnixStream::pair creates both ends close-on-exec; fuser's
    // clear_cloexec_in_pre_exec undoes that in the child only.
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) < 0) {
        return std::unexpected(errno);
    }
    return SocketPair{UniqueFd(fds[0]), UniqueFd(fds[1])};
}

std::expected<ReceivedMessage, int> recvmsg_one_fd(int fd) {
    uint8_t byte = 0;
    struct iovec iov{};
    iov.iov_base = &byte;
    iov.iov_len = 1;

    // nix::cmsg_space!(RawFd): a control buffer sized for ONE descriptor,
    // which is what fuser's receive_fusermount_message asks for.
    alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};

    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);

    const ssize_t n = ::recvmsg(fd, &msg, 0);
    if (n < 0) {
        // EINTR included: the caller retries, as the Rust loop does.
        return std::unexpected(errno);
    }

    ReceivedMessage out;
    out.bytes = static_cast<size_t>(n);
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        ControlMessage message;
        message.level = c->cmsg_level;
        message.type = c->cmsg_type;
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len >= CMSG_LEN(0)) {
            const size_t payload = static_cast<size_t>(c->cmsg_len) - CMSG_LEN(0);
            const size_t count = payload / sizeof(int);
            const auto *data = reinterpret_cast<const int *>(CMSG_DATA(c));
            for (size_t i = 0; i < count; ++i) {
                message.fds.push_back(data[i]);
            }
        }
        out.cmsgs.push_back(std::move(message));
    }
    return out;
}

std::expected<int, int> fcntl_get(int fd, int cmd) { return ::fcntl(fd, cmd); }

std::expected<void, int> fcntl_set(int fd, int cmd, long arg) {
    if (::fcntl(fd, cmd, arg) < 0) {
        return std::unexpected(errno);
    }
    return {};
}

std::expected<PollResult, int> poll_zero(int fd, short events) {
    struct pollfd poll_fd{};
    poll_fd.fd = fd;
    poll_fd.events = events;
    poll_fd.revents = 0;

    const int res = ::poll(&poll_fd, 1, 0);
    if (res < 0) {
        return std::unexpected(errno);
    }
    PollResult out;
    out.ready = res;
    out.revents = poll_fd.revents;
    return out;
}

std::expected<std::pair<std::string, std::string>, int> read_both_to_end(int first, int second) {
    struct pollfd fds[2]{};
    fds[0].fd = first;
    fds[0].events = POLLIN;
    fds[1].fd = second;
    fds[1].events = POLLIN;

    std::string buffers[2];
    bool open_fd[2] = {first >= 0, second >= 0};

    while (open_fd[0] || open_fd[1]) {
        fds[0].fd = open_fd[0] ? first : -1;
        fds[1].fd = open_fd[1] ? second : -1;
        const int ready = ::poll(fds, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(errno);
        }
        for (int i = 0; i < 2; ++i) {
            if (!open_fd[i] || fds[i].revents == 0) {
                continue;
            }
            char chunk[8192];
            const ssize_t n = ::read(fds[i].fd, chunk, sizeof(chunk));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return std::unexpected(errno);
            }
            if (n == 0) {
                open_fd[i] = false;
                continue;
            }
            buffers[i].append(chunk, static_cast<size_t>(n));
        }
    }
    return std::make_pair(std::move(buffers[0]), std::move(buffers[1]));
}

uint32_t getuid() { return static_cast<uint32_t>(::getuid()); }

uint32_t getgid() { return static_cast<uint32_t>(::getgid()); }

std::expected<MountHelper, int>
spawn_mount_helper(std::string_view program, const std::vector<std::string> &args,
                   const std::vector<std::pair<std::string, std::string>> &env_add, bool null_stdin,
                   int keep_open_fd) {
    // stdout and stderr are the two pipes the helper's output travels on
    // (Command::stdout(piped).stderr(piped)); the status pipe reports a
    // failed exec, which Command::spawn returns as an error instead of an
    // exit code.
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    int status_pipe[2] = {-1, -1};

    if (::pipe2(stdout_pipe, O_CLOEXEC) < 0) {
        return std::unexpected(errno);
    }
    if (::pipe2(stderr_pipe, O_CLOEXEC) < 0) {
        const int saved = errno;
        close_all({stdout_pipe[0], stdout_pipe[1]});
        return std::unexpected(saved);
    }
    if (::pipe2(status_pipe, O_CLOEXEC) < 0) {
        const int saved = errno;
        close_all({stdout_pipe[0], stdout_pipe[1], stderr_pipe[0], stderr_pipe[1]});
        return std::unexpected(saved);
    }

    // A pipe end that landed on 0, 1 or 2 -- which happens when the caller runs
    // with one of the standard streams closed -- would be overwritten by the
    // dup2() calls in the child, and a status pipe lost that way turns a failed
    // exec into a silent exit code 127. Move every end above 2 first.
    int *const pipe_ends[] = {&stdout_pipe[0], &stdout_pipe[1], &stderr_pipe[0],
                              &stderr_pipe[1], &status_pipe[0], &status_pipe[1]};
    for (int *end : pipe_ends) {
        if (*end >= 0 && *end <= 2) {
            const int moved = ::fcntl(*end, F_DUPFD_CLOEXEC, 3);
            if (moved < 0) {
                const int saved = errno;
                close_all({stdout_pipe[0], stdout_pipe[1], stderr_pipe[0], stderr_pipe[1],
                           status_pipe[0], status_pipe[1]});
                return std::unexpected(saved);
            }
            ::close(*end);
            *end = moved;
        }
    }

    // Everything the child needs, allocated before fork: only
    // async-signal-safe calls may follow in the child.
    const std::string program_str(program);
    std::vector<std::string> argv_strings;
    argv_strings.reserve(args.size() + 1);
    argv_strings.push_back(program_str);
    for (const auto &a : args) {
        argv_strings.push_back(a);
    }
    std::vector<char *> argv = argv_of(argv_strings);
    std::vector<std::string> env_strings = env_with(env_add);
    std::vector<char *> envp = argv_of(env_strings);

    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved = errno;
        close_all({stdout_pipe[0], stdout_pipe[1], stderr_pipe[0], stderr_pipe[1], status_pipe[0],
                   status_pipe[1]});
        return std::unexpected(saved);
    }

    if (pid == 0) {
        // Child. Async-signal-safe calls only: no allocation, no logging.
        if (null_stdin) {
            // Command::output()'s stdin: /dev/null.
            const int devnull = ::open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                (void)::dup2(devnull, 0);
                if (devnull > 2) {
                    ::close(devnull);
                }
            }
        }
        (void)::dup2(stdout_pipe[1], 1);
        (void)::dup2(stderr_pipe[1], 2);

        if (stdout_pipe[0] > 2) {
            ::close(stdout_pipe[0]);
        }
        if (stdout_pipe[1] > 2) {
            ::close(stdout_pipe[1]);
        }
        if (stderr_pipe[0] > 2) {
            ::close(stderr_pipe[0]);
        }
        if (stderr_pipe[1] > 2) {
            ::close(stderr_pipe[1]);
        }
        if (status_pipe[0] > 2) {
            ::close(status_pipe[0]);
        }

        // fuser's clear_cloexec_in_pre_exec: the _FUSE_COMMFD socket is
        // close-on-exec (UnixStream::pair), so exec would close it and
        // fusermount3 could not answer. Cleared here, in the child, and never
        // in the parent -- otherwise another thread could exec while the
        // descriptor is open.
        if (keep_open_fd >= 0) {
            const int current = ::fcntl(keep_open_fd, F_GETFD);
            if (current < 0) {
                const int err = errno;
                const ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
                (void)written;
                ::_exit(127);
            }
            if ((current & FD_CLOEXEC) != 0) {
                if (::fcntl(keep_open_fd, F_SETFD, current & ~FD_CLOEXEC) < 0) {
                    const int err = errno;
                    const ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
                    (void)written;
                    ::_exit(127);
                }
            }
        }

        ::execvpe(program_str.c_str(), argv.data(), envp.data());
        const int err = errno;
        const ssize_t written = ::write(status_pipe[1], &err, sizeof(err));
        (void)written;
        ::_exit(127);
    }

    // Parent: drop the child's ends.
    close_all({stdout_pipe[1], stderr_pipe[1], status_pipe[1]});

    int child_errno = 0;
    ssize_t got;
    do {
        got = ::read(status_pipe[0], &child_errno, sizeof(child_errno));
    } while (got < 0 && errno == EINTR);
    ::close(status_pipe[0]);

    if (got == static_cast<ssize_t>(sizeof(child_errno))) {
        // The child failed before or during exec(): reap it and report the
        // errno Command::spawn returns, not a pid that would only show 127.
        int status = 0;
        pid_t reaped;
        do {
            reaped = ::waitpid(pid, &status, 0);
        } while (reaped < 0 && errno == EINTR);
        close_all({stdout_pipe[0], stderr_pipe[0]});
        return std::unexpected(child_errno);
    }

    MountHelper helper;
    helper.pid = static_cast<int>(pid);
    helper.stdout_read.reset(stdout_pipe[0]);
    helper.stderr_read.reset(stderr_pipe[0]);
    return helper;
}

} // namespace ovl::sys
