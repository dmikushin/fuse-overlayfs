// SPDX-License-Identifier: GPL-2.0-or-later
//
// Safe wrapper for the statx syscall.

#pragma once

// The kernel `struct statx` comes from the syscall wrapper `sys::statx()`
// (src/sys/fs.hpp), which statx.cpp includes; this module only converts it.
//
// C++: Rust re-exported STATX_TYPE/MODE/NLINK/INO/BASIC_STATS "for convenience",
// but <sys/stat.h> already defines those exact names as macros, so namespaced
// constants with the same identifiers cannot be declared. The macros are visible
// to every translation unit instead, with identical values:
// STATX_TYPE=1, STATX_MODE=2, STATX_NLINK=4, STATX_INO=0x100, STATX_BASIC_STATS=0x7ff.

#include <linux/stat.h> // struct statx
#include <sys/stat.h>

namespace ovl::sys {

/// Convert a statx result to a traditional stat struct.
struct ::stat statx_to_stat(const struct statx &stx);

} // namespace ovl::sys
