// SPDX-License-Identifier: GPL-2.0-or-later
//
// src/main.rs's pure helpers, in their own translation unit: main.cpp is the
// daemon's entry point and is NOT part of libovl, so anything the unit tests
// must reach lives here (a test that included src/main.cpp would carry a
// second main() and run the daemon instead of its cases).

#include "main.hpp"

#include "fuse/fuse.hpp"

namespace ovl::main {

std::pair<std::vector<fuse::MountOption>, fuse::SessionACL>
build_fuse_mount_options(const std::vector<std::string> &options) {
    using fuse::MountOption;
    using fuse::SessionACL;
    std::vector<MountOption> fuse_options{MountOption::FSName(std::string("fuse-overlayfs"))};
    SessionACL acl = SessionACL::Owner;

    for (const std::string &opt : options) {
        if (opt == "default_permissions") {
            fuse_options.push_back(MountOption::DefaultPermissions);
        } else if (opt == "allow_other") {
            acl = SessionACL::All;
        } else if (opt == "allow_root") {
            acl = SessionACL::RootAndOwner;
        } else if (opt == "auto_unmount") {
            fuse_options.push_back(MountOption::AutoUnmount);
        } else if (opt == "ro") {
            fuse_options.push_back(MountOption::RO);
        } else if (opt == "suid") {
            fuse_options.push_back(MountOption::Suid);
        } else if (opt == "nosuid") {
            fuse_options.push_back(MountOption::NoSuid);
        } else if (opt == "dev") {
            fuse_options.push_back(MountOption::Dev);
        } else if (opt == "nodev") {
            fuse_options.push_back(MountOption::NoDev);
        } else if (opt == "exec") {
            fuse_options.push_back(MountOption::Exec);
        } else if (opt == "noexec") {
            fuse_options.push_back(MountOption::NoExec);
        } else if (opt == "atime") {
            fuse_options.push_back(MountOption::Atime);
        } else if (opt == "noatime") {
            fuse_options.push_back(MountOption::NoAtime);
        } else if (opt == "diratime" || opt == "nodiratime" || opt == "debug") {
            fuse_options.push_back(MountOption::CUSTOM(opt));
        } else if (opt.starts_with("max_write=")) {
            fuse_options.push_back(MountOption::CUSTOM(opt));
        } else if (opt.starts_with("fsname=")) {
            // Already set FSName above, skip duplicate
        } else {
            fuse_options.push_back(MountOption::CUSTOM(opt));
        }
    }
    return {fuse_options, acl};
}

} // namespace ovl::main
