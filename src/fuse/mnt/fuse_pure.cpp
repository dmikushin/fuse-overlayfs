// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of fuser mnt/fuse_pure.rs, function by function in the Rust order.
//
// The mount itself is mount(2) when this process may do it (root), and
// otherwise the setuid `fusermount3` helper, which receives the mount request
// on its command line and answers with an open /dev/fuse descriptor sent over
// a SOCK_STREAM socketpair as SCM_RIGHTS (_FUSE_COMMFD).
//
// Only the Linux branches are translated: the port targets Linux, and the
// macOS / BSD branches of fuse_pure.rs (mount(2) with MNT_* flags, the BSD
// mount_fusefs helper) exist in the Rust source only under
// cfg(target_os = "macos") / cfg(target_os = ...bsd). The mount_fusefs code
// path is kept because detect_fusermount_bin probes for that binary on Linux
// too, exactly as the Rust code does.

#include "fuse/mnt/fuse_pure.hpp"

#include <fcntl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fuse/dev_fuse.hpp"
#include "fuse/mnt/mount.hpp"
#include "fuse/mnt/mount_options.hpp"
#include "log.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/mount.hpp"
#include "sys/process.hpp"
#include "sys/stdfs.hpp"
#include "util.hpp"

namespace ovl::fuse::mnt {

namespace {

constexpr std::string_view FUSERMOUNT_BIN = "fusermount";
constexpr std::string_view FUSERMOUNT3_BIN = "fusermount3";
constexpr std::string_view FUSERMOUNT_COMM_ENV = "_FUSE_COMMFD";
constexpr std::string_view MOUNT_FUSEFS_BIN = "mount_fusefs";

// The pair fuse_mount_pure hands back: the /dev/fuse descriptor and, for an
// auto_unmount mount, the socket whose close is the unmount.
using MountedDevice = std::pair<DevFuse, std::optional<sys::UniqueFd>>;

// The result of Command::output() / Child::wait_with_output().
struct CommandOutput {
    // ExitStatus::code(), -1 when a signal ended the child.
    int status = -1;
    std::string stdout_text;
    std::string stderr_text;

    bool success() const { return status == 0; }
};

// std::process::Child::wait_with_output: both pipes are read to EOF, then the
// child is reaped. The Rust code calls it through `?` (the error is returned)
// and through `.unwrap()` (a panic, which AGENTS.md forbids; the error text is
// returned instead, see the caller).
std::expected<CommandOutput, int> wait_with_output(sys::MountHelper child) {
    auto pipes =
        sys::read_both_to_end(child.stdout_read.as_raw_fd(), child.stderr_read.as_raw_fd());
    if (!pipes.has_value()) {
        return std::unexpected(pipes.error());
    }
    auto status = sys::wait(child.pid);
    if (!status.has_value()) {
        return std::unexpected(status.error());
    }
    CommandOutput output;
    output.status = status.value();
    output.stdout_text = std::move(pipes->first);
    output.stderr_text = std::move(pipes->second);
    return output;
}

// Command::output(): stdin is /dev/null, stdout and stderr are captured.
std::expected<CommandOutput, int>
run_output(std::string_view program, const std::vector<std::string> &args, int keep_open_fd = -1) {
    auto child = sys::spawn_mount_helper(program, args, {}, /*null_stdin=*/true, keep_open_fd);
    if (!child.has_value()) {
        return std::unexpected(child.error());
    }
    return wait_with_output(std::move(*child));
}

// options.contains(&option) (Rust Vec::contains with PartialEq).
bool contains(const std::vector<MountOption> &options, const MountOption &option) {
    for (const MountOption &candidate : options) {
        if (candidate == option) {
            return true;
        }
    }
    return false;
}

// options.iter().find(...) restricted to one enumerator, for the source name.
const MountOption *first_of_kind(const std::vector<MountOption> &options, MountOption::Kind kind) {
    for (const MountOption &option : options) {
        if (option.kind() == kind) {
            return &option;
        }
    }
    return nullptr;
}

// options.iter().map(option_to_string).collect::<Vec<_>>().join(",")
std::string joined_options(const std::vector<std::string> &options) {
    std::string out;
    for (size_t i = 0; i < options.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += options[i];
    }
    return out;
}

// The `{:?}` of nix::mount::MsFlags as bitflags 2 renders it. MEASURED on nix
// 0.30.1 (/usr/.../nix-0.30.1, bitflags 2): an empty set is "MsFlags(0x0)",
// otherwise the names of the set flags in the declaration order of
// nix::mount::MsFlags, joined by " | ", inside "MsFlags(...)"; bits that no
// flag names are appended as lowercase 0x hex. Only the flags option_to_flag
// can produce are needed here, and none of them is unnamed.
std::string flags_debug(unsigned long flags) {
    if (flags == 0) {
        return "MsFlags(0x0)";
    }
    struct NamedFlag {
        unsigned long bit;
        const char *name;
    };
    // Declaration order of MsFlags in nix 0.30.1, restricted to the flags this
    // file sets.
    static constexpr NamedFlag kNamed[] = {
        {MS_RDONLY, "MS_RDONLY"},   {MS_NOSUID, "MS_NOSUID"},           {MS_NODEV, "MS_NODEV"},
        {MS_NOEXEC, "MS_NOEXEC"},   {MS_SYNCHRONOUS, "MS_SYNCHRONOUS"}, {MS_DIRSYNC, "MS_DIRSYNC"},
        {MS_NOATIME, "MS_NOATIME"},
    };
    std::string text = "MsFlags(";
    unsigned long remaining = flags;
    bool first = true;
    for (const NamedFlag &flag : kNamed) {
        if ((flags & flag.bit) == 0) {
            continue;
        }
        if (!first) {
            text += " | ";
        }
        text += flag.name;
        first = false;
        remaining &= ~flag.bit;
    }
    if (remaining != 0) {
        if (!first) {
            text += " | ";
        }
        text += std::format("0x{:x}", remaining);
    }
    text += ')';
    return text;
}

std::expected<std::optional<DevFuse>, std::string>
fuse_mount_sys(std::string_view mountpoint, const std::vector<MountOption> &options,
               SessionACL acl);

std::string detect_fusermount_bin();

void fuse_unmount_pure(std::string_view mountpoint);

std::expected<MountedDevice, std::string>
fuse_mount_fusermount(std::string_view mountpoint, const std::vector<MountOption> &options,
                      SessionACL acl);

std::expected<MountedDevice, std::string>
fuse_mount_mount_fusefs(const std::string &fusermount_bin, std::string_view mountpoint,
                        const std::vector<MountOption> &options);

// ---------------------------------------------------------------------------
// fuse_mount_pure (fuse_pure.rs 103-127)
// ---------------------------------------------------------------------------
std::expected<MountedDevice, std::string> fuse_mount_pure(std::string_view mountpoint,
                                                          const std::vector<MountOption> &options,
                                                          SessionACL acl) {
    if (contains(options, MountOption::AutoUnmount)) {
        // Auto unmount is only supported via fusermount
        return fuse_mount_fusermount(mountpoint, options, acl);
    }

    // The direct mount path is Linux (and macOS in Rust, which this port does
    // not build for).
    auto result = fuse_mount_sys(mountpoint, options, acl);
    if (!result.has_value()) {
        return std::unexpected(result.error());
    }
    if (result->has_value()) {
        return MountedDevice(std::move(**result), std::nullopt);
    }
    // Retry
    return fuse_mount_fusermount(mountpoint, options, acl);
}

// ---------------------------------------------------------------------------
// fuse_unmount_pure (fuse_pure.rs 129-156)
// ---------------------------------------------------------------------------
void fuse_unmount_pure(std::string_view mountpoint) {
    if (sys::umount2(mountpoint, MNT_DETACH).has_value()) {
        return;
    }

    const std::string fusermount_bin = detect_fusermount_bin();
    // Rust: builder.stdout(piped).stderr(piped).arg("-u")...arg("--").arg(
    // mountpoint.to_string_lossy()); the lossy device name is what a path that
    // is not UTF-8 turns into, and fusermount3 gets exactly those bytes.
    const std::vector<std::string> args = {"-u", "-q", "-z", "--", from_utf8_lossy(mountpoint)};
    if (auto output = run_output(fusermount_bin, args); output.has_value()) {
        LOG_DEBUG("fusermount: {}", from_utf8_lossy(output->stdout_text));
        LOG_DEBUG("fusermount: {}", from_utf8_lossy(output->stderr_text));
    }
}

// ---------------------------------------------------------------------------
// detect_fusermount_bin (fuse_pure.rs 158-184)
// ---------------------------------------------------------------------------
std::string detect_fusermount_bin() {
    if (const char *fusermount = ::getenv("FUSERMOUNT_PATH"); fusermount != nullptr) {
        // Rust: env::var_os("FUSERMOUNT_PATH").to_str().expect("FUSERMOUNT_PATH
        // is not UTF-8"). C++: a non-UTF-8 value cannot stop the daemon here
        // (AGENTS.md: no abort), so its bytes are used as they are -- which is
        // what execvpe() takes.
        return fusermount;
    }

    const std::vector<std::string> candidates = {
        std::string(FUSERMOUNT3_BIN),           std::string(FUSERMOUNT_BIN),
        std::string(MOUNT_FUSEFS_BIN),          "/sbin/" + std::string(FUSERMOUNT3_BIN),
        "/sbin/" + std::string(FUSERMOUNT_BIN), "/sbin/" + std::string(MOUNT_FUSEFS_BIN),
        "/bin/" + std::string(FUSERMOUNT3_BIN), "/bin/" + std::string(FUSERMOUNT_BIN),
    };
    for (const std::string &name : candidates) {
        // Command::new(name).arg("-h").output().is_ok(): any exit status
        // counts, only a failure to run the binary does not.
        if (run_output(name, {"-h"}).has_value()) {
            return name;
        }
    }
    // Default to fusermount3
    return std::string(FUSERMOUNT3_BIN);
}

// ---------------------------------------------------------------------------
// receive_fusermount_message (fuse_pure.rs 186-237)
// ---------------------------------------------------------------------------
std::expected<DevFuse, std::string> receive_fusermount_message(int socket) {
    while (true) {
        auto message = sys::recvmsg_one_fd(socket);
        if (!message.has_value()) {
            if (message.error() == EINTR) {
                continue;
            }
            return std::unexpected(io_error_display(message.error()));
        }

        if (message->bytes == 0) {
            return std::unexpected(std::string("Unexpected EOF reading from fusermount"));
        }

        for (sys::ControlMessage &cmsg : message->cmsgs) {
            const bool is_rights = cmsg.level == SOL_SOCKET && cmsg.type == SCM_RIGHTS;
            if (!is_rights) {
                // Rust: format!("Unknown control message from fusermount: {:?}", other).
                // The Debug text of nix's ControlMessageOwned is not reproduced;
                // fusermount3 sends SCM_RIGHTS and nothing else.
                return std::unexpected(
                    std::format("Unknown control message from fusermount: level={} type={}",
                                cmsg.level, cmsg.type));
            }
            if (cmsg.fds.empty()) {
                continue;
            }
            const int fd = cmsg.fds.front();
            if (fd < 0) {
                // Rust: ErrorKind::InvalidData.into(), whose Display is "invalid data".
                return std::unexpected(std::string("invalid data"));
            }
            // The first descriptor is the device; the Rust Vec owns the rest
            // and closes them when it drops here.
            for (size_t i = 1; i < cmsg.fds.size(); ++i) {
                [[maybe_unused]] sys::UniqueFd redundant(cmsg.fds[i]);
            }
            return DevFuse(fd);
        }

        return std::unexpected(std::string("No SCM_RIGHTS message received from fusermount"));
    }
}

// ---------------------------------------------------------------------------
// fuse_mount_mount_fusefs (fuse_pure.rs 345-375): the BSD helper, kept because
// detect_fusermount_bin probes for a binary of that name on Linux too.
// ---------------------------------------------------------------------------
std::expected<MountedDevice, std::string>
fuse_mount_mount_fusefs(const std::string &fusermount_bin, std::string_view mountpoint,
                        const std::vector<MountOption> &options) {
    auto fuse_device = DevFuse::open();
    if (!fuse_device.has_value()) {
        return std::unexpected(io_error_display(fuse_device.error().err));
    }

    const int fuse_fd = fuse_device->as_raw_fd();

    std::vector<std::string> args;
    if (!options.empty()) {
        std::vector<std::string> option_strings;
        for (const MountOption &option : options) {
            option_strings.push_back(option_to_string(option));
        }
        args.push_back("-o");
        args.push_back(joined_options(option_strings));
    }

    args.push_back(std::to_string(fuse_fd));
    args.push_back(std::string(mountpoint));

    // C++: clear_cloexec_in_pre_exec(&mut builder, fuse_device.as_fd()) is
    // keep_open_fd here.
    auto output = sys::spawn_mount_helper(fusermount_bin, args, {}, /*null_stdin=*/true, fuse_fd);
    if (!output.has_value()) {
        return std::unexpected(io_error_display(output.error()));
    }
    auto reaped = wait_with_output(std::move(*output));
    if (!reaped.has_value()) {
        return std::unexpected(io_error_display(reaped.error()));
    }
    if (!reaped->success()) {
        return std::unexpected(from_utf8_lossy(reaped->stderr_text));
    }

    return std::make_pair(std::move(*fuse_device), std::nullopt);
}

// ---------------------------------------------------------------------------
// fuse_mount_fusermount (fuse_pure.rs 257-343)
// ---------------------------------------------------------------------------
std::expected<MountedDevice, std::string>
fuse_mount_fusermount(std::string_view mountpoint, const std::vector<MountOption> &options,
                      SessionACL acl) {
    const std::string fusermount_bin = detect_fusermount_bin();

    if (fusermount_bin.ends_with(MOUNT_FUSEFS_BIN)) {
        return fuse_mount_mount_fusefs(fusermount_bin, mountpoint, options);
    }

    auto pair = sys::unix_stream_pair();
    if (!pair.has_value()) {
        return std::unexpected(io_error_display(pair.error()));
    }

    std::vector<std::string> options_strs;
    options_strs.reserve(options.size() + 1);
    for (const MountOption &option : options) {
        options_strs.push_back(option_to_string(option));
    }
    if (auto acl_option = acl_to_mount_option(acl); acl_option.has_value()) {
        options_strs.emplace_back(*acl_option);
    }

    std::vector<std::string> args;
    if (!options_strs.empty()) {
        args.push_back("-o");
        args.push_back(joined_options(options_strs));
    }
    args.push_back("--");
    args.push_back(std::string(mountpoint));

    const std::vector<std::pair<std::string, std::string>> env = {
        {std::string(FUSERMOUNT_COMM_ENV), std::to_string(pair->child.as_raw_fd())}};

    // C++: fuser's clear_cloexec_in_pre_exec(&mut builder, child_socket.as_fd())
    // is the keep_open_fd argument: the CLOEXEC that UnixStream::pair set is
    // cleared in the child, after fork and before exec.
    auto spawned = sys::spawn_mount_helper(fusermount_bin, args, env, /*null_stdin=*/false,
                                           pair->child.as_raw_fd());
    if (!spawned.has_value()) {
        return std::unexpected(io_error_display(spawned.error()));
    }

    // close socket in parent
    pair->child.reset();

    sys::UniqueFd receive_socket = std::move(pair->receive);
    auto received = receive_fusermount_message(receive_socket.as_raw_fd());
    if (!received.has_value()) {
        // Drop receive socket, since fusermount has exited with an error
        receive_socket.reset();
        auto output = wait_with_output(std::move(*spawned));
        std::string stderr_string;
        if (output.has_value()) {
            stderr_string = from_utf8_lossy(output->stderr_text);
        } else {
            // C++: the Rust code unwraps here; an error cannot abort the
            // daemon, and the receive error is the one worth reporting.
            stderr_string = received.error();
        }
        // PermissionDenied and Other print the same text, so one error path.
        if (stderr_string.find("only allowed if 'user_allow_other' is set") != std::string::npos) {
            return std::unexpected(stderr_string);
        }
        return std::unexpected(stderr_string);
    }
    DevFuse file = std::move(*received);
    std::optional<sys::UniqueFd> auto_unmount_socket = std::move(receive_socket);

    if (!contains(options, MountOption::AutoUnmount)) {
        // Only close the socket, if auto unmount is not set.
        // fusermount will keep running until the socket is closed, if auto
        // unmount is set
        auto_unmount_socket.reset();
        auto output = wait_with_output(std::move(*spawned));
        if (!output.has_value()) {
            return std::unexpected(io_error_display(output.error()));
        }
        LOG_DEBUG("fusermount: {}", from_utf8_lossy(output->stdout_text));
        LOG_DEBUG("fusermount: {}", from_utf8_lossy(output->stderr_text));
    } else {
        // fusermount3 stays alive in auto-unmount mode, so its pipes are read
        // once, non-blocking: waiting for EOF would hang the mount.
        auto log_available = [](int fd) {
            // TODO: do not ignore error.
            if (auto flags = sys::fcntl_get(fd, F_GETFL); flags.has_value()) {
                (void)sys::fcntl_set(fd, F_SETFL, static_cast<long>(flags.value()) | O_NONBLOCK);
            }
            std::vector<uint8_t> buf(64 * 1024, 0);
            if (auto len = sys::read(fd, buf.data(), buf.size()); len.has_value()) {
                LOG_DEBUG("fusermount: {}",
                          from_utf8_lossy(std::string_view(
                              reinterpret_cast<const char *>(buf.data()), len.value())));
            }
        };
        log_available(spawned->stdout_read.as_raw_fd());
        log_available(spawned->stderr_read.as_raw_fd());
    }

    // TODO: do not ignore error.
    (void)sys::fcntl_set(file.as_raw_fd(), F_SETFD, FD_CLOEXEC);

    return std::make_pair(std::move(file), std::move(auto_unmount_socket));
}

// ---------------------------------------------------------------------------
// fuse_mount_sys (fuse_pure.rs 379-496)
// ---------------------------------------------------------------------------
std::expected<std::optional<DevFuse>, std::string>
fuse_mount_sys(std::string_view mountpoint, const std::vector<MountOption> &options,
               SessionACL acl) {
    // let mountpoint_mode = File::open(mountpoint)?.metadata()?.permissions().mode();
    // A file OPEN, not a stat: Rust opens the mount point and stats the open
    // descriptor, so the mode is the one of what open() resolves.
    auto opened_point = sys::stdfs::open(mountpoint, O_RDONLY, 0);
    if (!opened_point.has_value()) {
        return std::unexpected(io_error_display(opened_point.error()));
    }
    auto point_meta = sys::fstat(opened_point->as_raw_fd());
    if (!point_meta.has_value()) {
        return std::unexpected(io_error_display(point_meta.error().err));
    }
    const uint32_t mountpoint_mode = static_cast<uint32_t>(point_meta->st_mode);

    // Auto unmount requests must be sent to fusermount binary
    // C++: fuser asserts this; asserts are forbidden in product code, so the
    // contradiction is reported as a mount error instead. fuse_mount_pure
    // routes AutoUnmount to fusermount before this point, so the branch is
    // unreachable in the normal flow.
    if (contains(options, MountOption::AutoUnmount)) {
        return std::unexpected(
            std::string("assertion failed: !options.contains(&MountOption::AutoUnmount)"));
    }

    auto device = DevFuse::open();
    if (!device.has_value()) {
        if (device.error().err == ENOENT) {
            LOG_ERROR("{} not found. Try 'modprobe fuse'", DevFuse::PATH);
        }
        return std::unexpected(io_error_display(device.error().err));
    }
    DevFuse file = std::move(*device);

    // C++: fuser asserts this too, and the assert protects the mount data
    // string below from pointing at a standard stream descriptor.
    if (file.as_raw_fd() <= 2) {
        return std::unexpected(
            std::format("Conflict with stdin/stdout/stderr. fd={}", file.as_raw_fd()));
    }

    std::string joined;
    joined += std::format("fd={},rootmode={:o},user_id={},group_id={}", file.as_raw_fd(),
                          mountpoint_mode, sys::getuid(), sys::getgid());

    for (const MountOption &option : options) {
        if (option_group(option) != MountOptionGroup::KernelOption) {
            continue;
        }
        joined += ',';
        joined += option_to_string(option);
    }
    if (auto acl_option = acl_to_mount_option(acl); acl_option.has_value()) {
        joined += ',';
        joined += *acl_option;
    }

    unsigned long flags = 0;

    if (!contains(options, MountOption::Dev)) {
        // Default to nodev
        flags |= MS_NODEV;
    }
    if (!contains(options, MountOption::Suid)) {
        // Default to nosuid
        flags |= MS_NOSUID;
    }
    for (const MountOption &option : options) {
        if (option_group(option) != MountOptionGroup::KernelFlag) {
            continue;
        }
        auto flag = option_to_flag(option);
        if (!flag.has_value()) {
            return std::unexpected(flag.error());
        }
        flags |= flag.value();
    }

    // Default name is "/dev/fuse", then use the subtype, and lastly prefer the name
    std::string_view source = DevFuse::PATH;
    if (const MountOption *subtype = first_of_kind(options, MountOption::Kind::Subtype);
        subtype != nullptr) {
        source = subtype->value();
    }
    if (const MountOption *name = first_of_kind(options, MountOption::Kind::FSName);
        name != nullptr) {
        source = name->value();
    }

    auto result = sys::mount(source, mountpoint, "fuse", flags, joined);
    if (result.has_value()) {
        return std::optional<DevFuse>(std::move(file));
    }
    if (result.error() == EPERM) {
        // Retry with fusermount
        return std::optional<DevFuse>(std::nullopt);
    }
    // fuser: `{e}` here is nix::errno::Errno, whose Display is
    // "<VARIANT>: <desc>", not io::Error's "<strerror> (os error N)": the
    // message is the only place in this layer where the producer is nix.
    return std::unexpected(std::format("Error calling mount() at {} with {} and flags={}: {}",
                                       rust_debug_os_str(mountpoint), rust_debug(joined),
                                       flags_debug(flags), sys::nix_errno_display(result.error())));
}

} // namespace

// ---------------------------------------------------------------------------
// MountImpl (fuse_pure.rs 52-101)
// ---------------------------------------------------------------------------
MountImpl::MountImpl(std::string mountpoint, std::optional<sys::UniqueFd> auto_unmount_socket,
                     std::shared_ptr<DevFuse> fuse_device)
    : mountpoint_(std::move(mountpoint)), auto_unmount_socket_(std::move(auto_unmount_socket)),
      fuse_device_(std::move(fuse_device)) {}

// fuser: MountImpl::new (fuse_pure.rs 58-75).
std::expected<std::pair<std::shared_ptr<DevFuse>, MountImpl>, std::string>
MountImpl::new_(std::string_view mountpoint, const std::vector<MountOption> &options,
                SessionACL acl) {
    auto canonical = sys::realpath(mountpoint);
    if (!canonical.has_value()) {
        return std::unexpected(io_error_display(canonical.error().err));
    }

    auto mounted = fuse_mount_pure(*canonical, options, acl);
    if (!mounted.has_value()) {
        return std::unexpected(mounted.error());
    }

    // C++: Rust builds a CString here (CString::new(mountpoint.as_os_str()
    // .as_bytes())?), which only fails on an embedded NUL -- something a path
    // returned by realpath() cannot contain, so the string is kept as is.
    auto file = std::make_shared<DevFuse>(std::move(mounted->first));
    MountImpl mount_impl(*canonical, std::move(mounted->second), file);
    return std::make_pair(file, std::move(mount_impl));
}

// fuser: MountImpl::umount_impl (fuse_pure.rs 77-101).
std::expected<void, std::string> MountImpl::umount_impl() {
    if (!is_mounted(*fuse_device_)) {
        // If the filesystem has already been unmounted, avoid unmounting it again.
        // Unmounting it a second time could cause a race with a newly mounted filesystem
        // living at the same mountpoint
        return {};
    }
    if (auto_unmount_socket_.has_value()) {
        auto_unmount_socket_.reset();
        // fusermount in auto-unmount mode, no more work to do.
        return {};
    }
    auto result = libc_umount(mountpoint_);
    if (!result.has_value()) {
        if (result.error() == EPERM) {
            // Linux always returns EPERM for non-root users.  We have to let the
            // library go through the setuid-root "fusermount -u" to unmount.
            fuse_unmount_pure(mountpoint_);
            return {};
        }
        return std::unexpected(io_error_display(result.error()));
    }
    return {};
}

} // namespace ovl::fuse::mnt
