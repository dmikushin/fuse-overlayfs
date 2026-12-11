// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser mnt/mount_options.rs and of the option classification of
// mnt/fuse_pure.rs.
//
// fuser's Config, MountOption and SessionACL stay in the public surface of
// fuse.hpp (PLAN2 section 3), so they are declared there and only used here.
// This header declares what the mount layer adds on top of them, and the
// definitions of the fuser functions that are not public live in
// mount_options.cpp:
//   - MountOption::to_string() and the free option_to_string (mount_options.rs
//     145-166),
//   - check_option_conflicts (mount_options.rs 101-118), declared in fuse.hpp,
//   - MountOptionGroup / option_group (fuse_pure.rs 507-537),
//   - option_to_flag (fuse_pure.rs 539-560, the Linux MsFlags variant),
//   - SessionACL::to_mount_option (session.rs 69-78), which belongs to the
//     option strings the mount paths build.

#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "fuse/fuse.hpp"

namespace ovl::fuse::mnt {

// fuser: pub(crate) enum MountOptionGroup (fuse_pure.rs 508-513)
enum class MountOptionGroup {
    KernelOption,
    KernelFlag,
    Fusermount,
};

// fuser: option_group (fuse_pure.rs 516-537): which path an option takes --
// into the mount(2) data string, into the mount(2) flags, or only to the
// fusermount3 helper.
MountOptionGroup option_group(const MountOption &option);

// fuser: option_to_flag (fuse_pure.rs 540-560), the Linux variant: the MS_*
// bits of one KernelFlag option. The error text is fuser's
// "Invalid mount option for flag conversion: {option:?}".
std::expected<unsigned long, std::string> option_to_flag(const MountOption &option);

// fuser: option_to_string (mount_options.rs 145-166). The same string is
// MountOption::to_string() (fuse.hpp); this free name is what the translation
// of fuse_pure.rs reads with, as the Rust code does.
std::string option_to_string(const MountOption &option);

// fuser: SessionACL::to_mount_option (session.rs 69-78). Both All and
// RootAndOwner reach the kernel as "allow_other" -- the kernel knows no
// allow_root, fuser restricts RootAndOwner to root and the owner in userspace
// -- and Owner adds no option at all.
std::optional<std::string_view> acl_to_mount_option(SessionACL acl);

} // namespace ovl::fuse::mnt
