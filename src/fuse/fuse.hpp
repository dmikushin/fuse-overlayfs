// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17's public API, as the Rust fuse-overlayfs uses it: the header that
// `#include "fuse/fuse.hpp"` has always been and stays.
//
// Until this rewrite fuse.hpp declared the whole surface itself and implemented
// it over libfuse3 (src/fuse/fuse.cpp, fuse_session.cpp). The port replaces that
// with fuser's own protocol stack, so every type now lives in the header that
// translates the fuser file defining it (ruling F1 of PLAN2), under the name the
// Rust code uses, and this file is the single include that pulls them together:
//
//   fuser file                        this port
//   ll/mod.rs                         src/fuse/ll/mod.hpp      (llreply)
//   ll/fuse_abi.rs                    src/fuse/ll/fuse_abi.hpp (abi)
//   ll/flags/*.rs                     src/fuse/ll/flags.hpp    (abi)
//   memory/argument, ioslice_concat   src/fuse/ll/argument.hpp, ll/ioslice.hpp (abi)
//   open_flags.rs, poll_events.rs     src/fuse/ll/open_flags.hpp, ll/poll_events.hpp (abi)
//   time.rs, request_param.rs         src/fuse/time.hpp, request_param.hpp (abi)
//   ll/request.rs                     src/fuse/ll/request.hpp  (llreq1, llreq2)
//   ll/reply.rs, ll/notify.rs, ll/mod src/fuse/ll/reply.hpp, ll/notify.hpp (llreply)
//   reply.rs                          src/fuse/reply.hpp       (reply)
//   lib.rs                            src/fuse/filesystem.hpp  (dispatch: this file's owner)
//   request.rs                        src/fuse/request.hpp     (dispatch)
//   session.rs, channel.rs, dev_fuse.rs, read_buf.rs,
//   notify.rs, passthrough.rs         src/fuse/session.hpp, channel.hpp, ... (session)
//   mnt/mount_options.rs              src/fuse/mnt/mount_options.hpp (mnt), except the
//                                     public Config/MountOption below (PLAN2 section 3)
//
// Nothing here is defined twice: what the adapter invented (adapter_state_new,
// kernel_config_of, set_kernel_init_flags, apply_kernel_config, to/from_libfuse_caps,
// RequestScope, ReplyCore) is gone with libfuse3.

#ifndef OVL_FUSE_FUSE_HPP
#define OVL_FUSE_FUSE_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// fuser lib.rs 32-82: the `pub use` list of the crate root, one header per
// module. filesystem.hpp (lib.rs 106-1043: FileType, FileAttr, KernelConfig,
// Filesystem, ForgetOne) comes first: the mount and session headers below name
// MountOption, Config and Filesystem.
#include "fuse/filesystem.hpp"

// ll/mod.rs, ll/fuse_abi.rs, ll/flags/*.rs, open_flags.rs, poll_events.rs,
// time.rs and request_param.hpp are pulled in by filesystem.hpp; request.hpp
// below pulls ll/request.rs and ll/reply.rs. These are the ones a caller of
// fuse.hpp may still need directly.
#include "fuse/request_param.hpp"
#include "fuse/time.hpp"

// reply.rs (fuser high-level Reply* objects), before the session headers that
// produce the ChannelSender they reply through.
#include "fuse/reply.hpp"

// ---------------------------------------------------------------------------
// Mount options and session configuration (fuser: mnt/mount_options.rs)
// ---------------------------------------------------------------------------
//
// fuser's pub struct Config and pub enum MountOption are part of the public
// surface of fuse.hpp (PLAN2 section 3), so they stay declared here: the mount
// and session headers include fuse.hpp for them. Their bodies -- to_string,
// check_option_conflicts, the option classification -- are in
// src/fuse/mnt/mount_options.cpp (owner: mnt).

namespace ovl::fuse {

// fuser: pub enum MountOption (mount_options.rs 26-73). The parameterless
// enumerators below and the constructors MountOption::FSName(name) etc.
class MountOption {
public:
    enum class Kind {
        FSName,
        Subtype,
        CUSTOM,
        AutoUnmount,
        DefaultPermissions,
        Dev,
        NoDev,
        Suid,
        NoSuid,
        RO,
        RW,
        Exec,
        NoExec,
        Atime,
        NoAtime,
        DirSync,
        Sync,
        Async,
    };

    MountOption() = default;
    MountOption(Kind kind) : kind_(kind) {}
    MountOption(Kind kind, std::string value) : kind_(kind), value_(std::move(value)) {}

    // MountOption::FSName(name), MountOption::Subtype(name), MountOption::CUSTOM(name)
    static MountOption FSName(std::string name) {
        return MountOption(Kind::FSName, std::move(name));
    }
    static MountOption Subtype(std::string name) {
        return MountOption(Kind::Subtype, std::move(name));
    }
    static MountOption CUSTOM(std::string name) {
        return MountOption(Kind::CUSTOM, std::move(name));
    }

    Kind kind() const { return kind_; }
    // The parameter of FSName/Subtype/CUSTOM ("" otherwise)
    const std::string &value() const { return value_; }
    // fuser: option_to_string
    std::string to_string() const;

    friend bool operator==(const MountOption &a, const MountOption &b) {
        return a.kind_ == b.kind_ && a.value_ == b.value_;
    }

    static const MountOption AutoUnmount, DefaultPermissions, Dev, NoDev, Suid, NoSuid, RO, RW,
        Exec, NoExec, Atime, NoAtime, DirSync, Sync, Async;

private:
    Kind kind_ = Kind::CUSTOM;
    std::string value_;
};

// fuser: pub enum SessionACL (session.rs 56-66). Declared here because Config
// (below) holds one and session.hpp includes this header; the two SessionACL
// users, the ACL filter in request.cpp and mnt's acl_to_mount_option, both see
// this one definition.
enum class SessionACL { All, RootAndOwner, Owner };

// fuser: pub struct Config (mount_options.rs 9-21)
struct Config {
    std::vector<MountOption> mount_options;
    SessionACL acl = SessionACL::Owner;
    // Number of event loop threads. If unspecified, one thread is used.
    std::optional<size_t> n_threads;
    // Use FUSE_DEV_IOC_CLONE to give each worker thread its own fd.
    bool clone_fd = false;
};

// fuser: check_option_conflicts (mount_options.rs 101-118): Err for
// "Conflicting mount options found: [...]" (Rust Debug of the option set).
std::expected<void, std::string> check_option_conflicts(const Config &config);

// The parameterless mount options (fuser: the enumerators of MountOption).
const inline MountOption MountOption::AutoUnmount{MountOption::Kind::AutoUnmount};
const inline MountOption MountOption::DefaultPermissions{MountOption::Kind::DefaultPermissions};
const inline MountOption MountOption::Dev{MountOption::Kind::Dev};
const inline MountOption MountOption::NoDev{MountOption::Kind::NoDev};
const inline MountOption MountOption::Suid{MountOption::Kind::Suid};
const inline MountOption MountOption::NoSuid{MountOption::Kind::NoSuid};
const inline MountOption MountOption::RO{MountOption::Kind::RO};
const inline MountOption MountOption::RW{MountOption::Kind::RW};
const inline MountOption MountOption::Exec{MountOption::Kind::Exec};
const inline MountOption MountOption::NoExec{MountOption::Kind::NoExec};
const inline MountOption MountOption::Atime{MountOption::Kind::Atime};
const inline MountOption MountOption::NoAtime{MountOption::Kind::NoAtime};
const inline MountOption MountOption::DirSync{MountOption::Kind::DirSync};
const inline MountOption MountOption::Sync{MountOption::Kind::Sync};
const inline MountOption MountOption::Async{MountOption::Kind::Async};

} // namespace ovl::fuse

// The headers below include fuse.hpp back (for Config, MountOption, Filesystem,
// SessionACL) and pull in leaf's log.hpp/util.hpp, which contain a global-scope
// std::formatter specialization: they must be included at global scope, never
// from inside namespace ovl::fuse.

// session.rs, channel.rs, dev_fuse.rs, read_buf.rs, notify.rs, passthrough.rs.
// They include fuse.hpp themselves; the include guard makes that a no-op, and
// what they need from here (Config, MountOption, Filesystem) is declared above
// them in this file.
#include "fuse/channel.hpp"
#include "fuse/backing_id.hpp"
#include "fuse/read_buf.hpp"
#include "fuse/notify.hpp"
#include "fuse/session.hpp"

// mnt/mount_options.rs: option_group, option_to_flag, option_to_string,
// acl_to_mount_option; it takes the MountOption declared below.
#include "fuse/mnt/mount_options.hpp"

// request.rs: RequestWithSender and the dispatch to Filesystem.
#include "fuse/request.hpp"

namespace ovl::fuse {

// fuser lib.rs's `pub use` of the ll and mnt items, re-exported so that
// `ovl::fuse::INodeNo` and `using fuse::INodeNo;` keep compiling at every call
// site of src/overlay/ and src/main.cpp. filesystem.hpp re-exports the same
// entities (a repeated using-declaration of one entity is legal).
using ll::AccessFlags;
using ll::BsdFileFlags;
using ll::CopyFileRangeFlags;
using ll::Errno;
using ll::FileAttr;
using ll::FileHandle;
using ll::FileType;
using ll::FopenFlags;
using ll::Generation;
using ll::InitFlags;
using ll::INodeNo;
using ll::IoctlFlags;
using ll::LockOwner;
using ll::OpenFlags;
using ll::PollEvents;
using ll::PollFlags;
using ll::RenameFlags;
using ll::RequestId;
using ll::TimeOrNow;
using ll::Version;
using ll::WriteFlags;

// ---------------------------------------------------------------------------
// Option<T> for a value that cannot be copied
// ---------------------------------------------------------------------------
//
// A helper of the port, not of fuser: Rust moves the payload out of an Option,
// std::optional<T> requires T copyable for the same code, so a helper that
// hands a reply object around uses Has<T>.

// fuser: Option<T> for a T that is not copyable (a reply object handed to a
// helper). Has<T> stands for a possibly empty optional WITHOUT stating that its
// payload is copyable, which std::optional<T> would require; Rust moves the
// value out of the Option, and so does take().
template <class T> class Has {
public:
    Has() = default;
    Has(T value)
        : value_(std::make_unique<T>(std::move(value))) {} // NOLINT: implicit, like Some(x)
    Has(const Has &) = delete;
    Has &operator=(const Has &) = delete;
    Has(Has &&) noexcept = default;
    Has &operator=(Has &&) noexcept = default;

    bool has_value() const { return value_ != nullptr; }
    // fuser: Option::is_some / is_none
    bool is_some() const { return has_value(); }
    bool is_none() const { return !has_value(); }
    T &operator*() { return *value_; }
    const T &operator*() const { return *value_; }
    T *operator->() { return value_.get(); }
    const T *operator->() const { return value_.get(); }
    T *get() { return value_.get(); }
    const T *get() const { return value_.get(); }
    // fuser: Option::take()
    Has take() { return Has(std::move(value_)); }

private:
    Has(std::unique_ptr<T> value) : value_(std::move(value)) {}
    std::unique_ptr<T> value_;
};

} // namespace ovl::fuse

#endif // OVL_FUSE_FUSE_HPP
