// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for process-related syscalls.
// All unsafe libc FFI calls are contained here.

#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sys/mod.hpp"

namespace ovl::sys {

/// Daemonize the process: fork, setsid, redirect stdio to /dev/null.
/// Parent exits with status 0, child continues.
void daemonize();

uint32_t geteuid();

/// C++: not in sys/process.rs. Rust's runtime sets SIGPIPE to SIG_IGN before
/// main() (std::rt::init), so a write to a pipe whose reader is gone returns
/// EPIPE there. A C++ process keeps the default action and dies instead: the
/// trash classifier writing to a git that already exited would take the daemon
/// down. main() must call this once, before any thread or child exists.
void ignore_sigpipe();

// ---------------------------------------------------------------------------
// C++: not in sys/process.rs.
//
// Rust trash code (overlay.rs 6477-6555) ran `git` as a child process through
// std::process::Command, which is safe-Rust, not a raw syscall -- so the
// translation never needed a wrapper in sys/. In the C++ port fork/exec/pipe/
// dup2/waitpid may only appear in src/sys/, so the same child is spawned here.
// Owner sysb was asked for it by trashgit; PLAN section 5 allows the owner of a
// sys file to add the wrapper another owner asks for.
//
// Semantics mirror the Rust std::process calls they replace:
// - Command::new(program).args(..).envs(add).current_dir(cwd).stdin/out/err(piped).spawn()
// - Child::try_wait() -> nullopt while running, Some(code) once reaped
// - Child::kill() -> SIGKILL, no wait
// - Child::wait() -> reap, return the status
// ---------------------------------------------------------------------------

/// A child spawned with all three standard streams connected to pipes.
struct Spawned {
    int pid = -1;
    UniqueFd stdin_write; // parent writes the child's stdin here
    UniqueFd stdout_read; // parent reads the child's stdout here
    UniqueFd stderr_read; // parent reads the child's stderr here
};

/// Spawn `program` (looked up in PATH, like execvp) with `args`, `cwd` as its
/// working directory and `env_add` added on top of the inherited environment
/// (Command::env semantics: additions only, the inherited environment is kept).
/// The child inherits no other descriptor: every pipe end not handed to the
/// child is close-on-exec, and the child's own pipe ends are closed across
/// exec.
///
/// C++: a failed chdir/exec is reported as an error of this call, like
/// Command::spawn, through a close-on-exec status pipe from the child; without
/// it the failure would silently turn into an exit code.
std::expected<Spawned, int>
spawn_piped(std::string_view program, const std::vector<std::string> &args,
            const std::vector<std::pair<std::string, std::string>> &env_add, std::string_view cwd);

/// Child::try_wait: nullopt while the child runs, the exit code once it has
/// ended. A child a signal killed reports -1, because the Rust call sites read
/// `status.code().unwrap_or(-1)` and ExitStatus::code() is None for a signal --
/// not the shell's 128 + signal. The child is reaped, so a second call on the
/// same pid fails with ECHILD, exactly as Child::try_wait after a completed
/// wait does.
std::expected<std::optional<int>, int> try_wait(int pid);

/// Child::kill: SIGKILL to PID, no wait.
void kill(int pid);

/// Child::wait: reap PID and return its exit code, -1 for a signalled child
/// (see try_wait). A pid that already ended and was reaped gives -1 too.
std::expected<int, int> wait(int pid);

} // namespace ovl::sys
