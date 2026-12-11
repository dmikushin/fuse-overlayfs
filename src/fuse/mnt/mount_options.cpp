// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser mnt/mount_options.rs and of the option classification of
// mnt/fuse_pure.rs; see mount_options.hpp for what is declared where.
//
// C++: the definitions of MountOption::to_string() and check_option_conflicts
// live here even though fuse.hpp declares them, because they translate
// mount_options.rs (this owner's file). The libfuse3 adapter in fuse.cpp
// carried its own copies until the adapter was removed.

#include "fuse/mnt/mount_options.hpp"

#include <sys/mount.h>

#include <string>
#include <utility>
#include <vector>

#include "util.hpp"

namespace ovl::fuse {

// fuser: option_to_string (mount_options.rs 145-166).
std::string MountOption::to_string() const {
    switch (kind_) {
    case Kind::FSName:
        return "fsname=" + value_;
    case Kind::Subtype:
        return "subtype=" + value_;
    case Kind::CUSTOM:
        return value_;
    case Kind::AutoUnmount:
        return "auto_unmount";
    case Kind::DefaultPermissions:
        return "default_permissions";
    case Kind::Dev:
        return "dev";
    case Kind::NoDev:
        return "nodev";
    case Kind::Suid:
        return "suid";
    case Kind::NoSuid:
        return "nosuid";
    case Kind::RO:
        return "ro";
    case Kind::RW:
        return "rw";
    case Kind::Exec:
        return "exec";
    case Kind::NoExec:
        return "noexec";
    case Kind::Atime:
        return "atime";
    case Kind::NoAtime:
        return "noatime";
    case Kind::DirSync:
        return "dirsync";
    case Kind::Sync:
        return "sync";
    case Kind::Async:
        return "async";
    }
    return {};
}

namespace {

// fuser: the `{:?}` of a MountOption (derived Debug). The strings keep Rust
// str Debug (quoted, escaped); the parameterless variants print their name.
std::string rust_debug(const MountOption &option) {
    switch (option.kind()) {
    case MountOption::Kind::FSName:
        return "FSName(" + ovl::rust_debug(option.value()) + ")";
    case MountOption::Kind::Subtype:
        return "Subtype(" + ovl::rust_debug(option.value()) + ")";
    case MountOption::Kind::CUSTOM:
        return "CUSTOM(" + ovl::rust_debug(option.value()) + ")";
    case MountOption::Kind::AutoUnmount:
        return "AutoUnmount";
    case MountOption::Kind::DefaultPermissions:
        return "DefaultPermissions";
    case MountOption::Kind::Dev:
        return "Dev";
    case MountOption::Kind::NoDev:
        return "NoDev";
    case MountOption::Kind::Suid:
        return "Suid";
    case MountOption::Kind::NoSuid:
        return "NoSuid";
    case MountOption::Kind::RO:
        return "RO";
    case MountOption::Kind::RW:
        return "RW";
    case MountOption::Kind::Exec:
        return "Exec";
    case MountOption::Kind::NoExec:
        return "NoExec";
    case MountOption::Kind::Atime:
        return "Atime";
    case MountOption::Kind::NoAtime:
        return "NoAtime";
    case MountOption::Kind::DirSync:
        return "DirSync";
    case MountOption::Kind::Sync:
        return "Sync";
    case MountOption::Kind::Async:
        return "Async";
    }
    return {};
}

// fuser: conflicts_with (mount_options.rs 120-141): the options that
// contradict one. Only the ten flag pairs do; everything else contradicts
// nothing.
bool conflicts_with(const MountOption &a, const MountOption &b) {
    switch (a.kind()) {
    case MountOption::Kind::FSName:
    case MountOption::Kind::Subtype:
    case MountOption::Kind::CUSTOM:
    case MountOption::Kind::DirSync:
    case MountOption::Kind::AutoUnmount:
    case MountOption::Kind::DefaultPermissions:
        return false;
    case MountOption::Kind::Dev:
        return b.kind() == MountOption::Kind::NoDev;
    case MountOption::Kind::NoDev:
        return b.kind() == MountOption::Kind::Dev;
    case MountOption::Kind::Suid:
        return b.kind() == MountOption::Kind::NoSuid;
    case MountOption::Kind::NoSuid:
        return b.kind() == MountOption::Kind::Suid;
    case MountOption::Kind::RO:
        return b.kind() == MountOption::Kind::RW;
    case MountOption::Kind::RW:
        return b.kind() == MountOption::Kind::RO;
    case MountOption::Kind::Exec:
        return b.kind() == MountOption::Kind::NoExec;
    case MountOption::Kind::NoExec:
        return b.kind() == MountOption::Kind::Exec;
    case MountOption::Kind::Atime:
        return b.kind() == MountOption::Kind::NoAtime;
    case MountOption::Kind::NoAtime:
        return b.kind() == MountOption::Kind::Atime;
    case MountOption::Kind::Sync:
        return b.kind() == MountOption::Kind::Async;
    case MountOption::Kind::Async:
        return b.kind() == MountOption::Kind::Sync;
    }
    return false;
}

} // namespace

// fuser: check_option_conflicts (mount_options.rs 101-118).
std::expected<void, std::string> check_option_conflicts(const Config &config) {
    // The Rust code intersects the set of present options with the set of
    // options some present option conflicts with; both are HashSets, so the
    // order of the reported Vec is not specified. Here the options are listed
    // in the order the configuration holds them.
    std::vector<const MountOption *> found;
    for (const MountOption &option : config.mount_options) {
        bool conflicted = false;
        bool already = false;
        for (const MountOption &other : config.mount_options) {
            if (conflicts_with(option, other)) {
                conflicted = true;
                break;
            }
        }
        if (!conflicted) {
            continue;
        }
        for (const MountOption *seen : found) {
            if (*seen == option) {
                already = true;
                break;
            }
        }
        if (!already) {
            found.push_back(&option);
        }
    }
    if (found.empty()) {
        return {};
    }
    std::string text = "Conflicting mount options found: [";
    for (size_t i = 0; i < found.size(); ++i) {
        if (i != 0) {
            text += ", ";
        }
        text += rust_debug(*found[i]);
    }
    text += "]";
    return std::unexpected(std::move(text));
}

namespace mnt {

// fuser: option_group (fuse_pure.rs 516-537).
MountOptionGroup option_group(const MountOption &option) {
    switch (option.kind()) {
    case MountOption::Kind::FSName:
        return MountOptionGroup::Fusermount;
    case MountOption::Kind::Subtype:
        return MountOptionGroup::Fusermount;
    case MountOption::Kind::CUSTOM:
        return MountOptionGroup::KernelOption;
    case MountOption::Kind::AutoUnmount:
        return MountOptionGroup::Fusermount;
    case MountOption::Kind::Dev:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::NoDev:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::Suid:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::NoSuid:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::RO:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::RW:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::Exec:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::NoExec:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::Atime:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::NoAtime:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::DirSync:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::Sync:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::Async:
        return MountOptionGroup::KernelFlag;
    case MountOption::Kind::DefaultPermissions:
        return MountOptionGroup::KernelOption;
    }
    return MountOptionGroup::KernelOption;
}

// fuser: option_to_flag (fuse_pure.rs 540-560), the Linux variant.
std::expected<unsigned long, std::string> option_to_flag(const MountOption &option) {
    switch (option.kind()) {
    case MountOption::Kind::Dev:
        return 0UL; // There is no option for dev. It's the absence of NoDev
    case MountOption::Kind::NoDev:
        return MS_NODEV;
    case MountOption::Kind::Suid:
        return 0UL;
    case MountOption::Kind::NoSuid:
        return MS_NOSUID;
    case MountOption::Kind::RW:
        return 0UL;
    case MountOption::Kind::RO:
        return MS_RDONLY;
    case MountOption::Kind::Exec:
        return 0UL;
    case MountOption::Kind::NoExec:
        return MS_NOEXEC;
    case MountOption::Kind::Atime:
        return 0UL;
    case MountOption::Kind::NoAtime:
        return MS_NOATIME;
    case MountOption::Kind::Async:
        return 0UL;
    case MountOption::Kind::Sync:
        return MS_SYNCHRONOUS;
    case MountOption::Kind::DirSync:
        return MS_DIRSYNC;
    default:
        return std::unexpected("Invalid mount option for flag conversion: " + rust_debug(option));
    }
}

// fuser: option_to_string (mount_options.rs 145-166).
std::string option_to_string(const MountOption &option) { return option.to_string(); }

// fuser: SessionACL::to_mount_option (session.rs 69-78).
std::optional<std::string_view> acl_to_mount_option(SessionACL acl) {
    switch (acl) {
    case SessionACL::All:
    case SessionACL::RootAndOwner:
        return "allow_other";
    case SessionACL::Owner:
        return std::nullopt;
    }
    return std::nullopt;
}

} // namespace mnt

} // namespace ovl::fuse
