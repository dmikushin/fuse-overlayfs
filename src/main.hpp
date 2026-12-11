// SPDX-License-Identifier: GPL-2.0-or-later
//
// Declarations of src/main.rs's pure helpers, which src/main_options.cpp
// defines. main.cpp itself is the entry point and stays out of libovl.

#ifndef OVL_MAIN_HPP
#define OVL_MAIN_HPP

#include <string>
#include <utility>
#include <vector>

#include "fuse/fuse.hpp"

namespace ovl::main {

/// Rust: build_fuse_mount_options(options: &[String]) -> (Vec<MountOption>, SessionACL)
std::pair<std::vector<fuse::MountOption>, fuse::SessionACL>
build_fuse_mount_options(const std::vector<std::string> &options);

} // namespace ovl::main

#endif // OVL_MAIN_HPP
