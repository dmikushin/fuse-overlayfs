// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrappers for process-related syscalls.
// All unsafe libc FFI calls are contained here.

#pragma once

#include <cstdint>

namespace ovl::sys {

/// Daemonize the process: fork, setsid, redirect stdio to /dev/null.
/// Parent exits with status 0, child continues.
void daemonize();

uint32_t geteuid();

} // namespace ovl::sys
