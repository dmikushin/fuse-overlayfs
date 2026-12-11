// SPDX-License-Identifier: GPL-2.0-or-later
//
// OverlayFs: statfs, the extended-attribute operations, access, and the
// directory operations (opendir, readdir, readdirplus, releasedir, fsyncdir).
//
// Translated from src/overlay.rs at commit 04ca1ff:
//   4283-4555  statfs setxattr getxattr listxattr removexattr access
//   4769-4961  opendir readdir readdirplus releasedir
//   4992-5056  fsyncdir
// Same functions in the same order, same control flow, same syscall order.
//
// C++: names are the Rust names, as declared by ovcore in src/overlay.hpp and
// by glue in src/fuse/fuse.hpp (PLAN.md section 4). The declarations were not
// published when this file was written; the assumptions about them are marked
// with a `// C++:` comment naming the owner of the declaration.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "error.hpp"
#include "log.hpp"
#include "overlay.hpp"
#include "quota.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/openat2.hpp"
#include "sys/xattr.hpp"
#include "xattr.hpp"

namespace ovl {

namespace {

// The bytes of a `Vec<u8>` as a string view (paths and names are raw bytes end
// to end, PLAN.md section 2).
std::string_view bytes(const std::vector<uint8_t> &v) {
    return std::string_view(reinterpret_cast<const char *>(v.data()), v.size());
}

// One element of the `Vec<_>` that readdirplus collects while it still holds
// the directory lock: Rust's `(i, name, ino, mode, attr, node_id)` tuple.
struct ReaddirplusEntry {
    size_t i;
    std::string name;
    uint64_t raw_ino;
    uint32_t mode;
    std::optional<fuse::FileAttr> attr;
    std::optional<NodeId> node_id;
};

// Decode the single UTF-8 character starting at `i`, with the checks
// `str::from_utf8` applies: no overlong forms, no surrogates, nothing above
// U+10FFFF. Returns the code point and its encoded length, or nothing when
// the bytes at `i` are not a valid character.
std::optional<std::pair<uint32_t, size_t>> decode_utf8(std::string_view s, size_t i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        return std::make_pair(static_cast<uint32_t>(c), size_t{1});
    }
    size_t len;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0) {
        len = 2;
        cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        len = 3;
        cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        len = 4;
        cp = c & 0x07;
    } else {
        return std::nullopt;
    }
    if (i + len > s.size()) {
        return std::nullopt;
    }
    for (size_t k = 1; k < len; ++k) {
        const auto cc = static_cast<unsigned char>(s[i + k]);
        if ((cc & 0xC0) != 0x80) {
            return std::nullopt;
        }
        cp = (cp << 6) | (cc & 0x3F);
    }
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
        cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return std::nullopt;
    }
    return std::make_pair(cp, len);
}

// `OsStr::to_str()`: the name as a string when it is valid UTF-8, nothing
// otherwise (the callers answer EINVAL).
std::optional<std::string_view> os_str_to_str(std::string_view name) {
    size_t i = 0;
    while (i < name.size()) {
        auto ch = decode_utf8(name, i);
        if (!ch) {
            return std::nullopt;
        }
        i += ch->second;
    }
    return name;
}

// `Duration::from_secs_f64`, which readdirplus uses for the entry TTL: the
// exact binary value of the double, rounded to the nearest nanosecond. Rust
// std does the same in core::time; verified against Rust 1.96 on 14 values,
// including 1e-9 -> 1 and 0.0012345678901234 -> 1234568
// (~/scratch/fuse-overlayfs/cpp-port/probe/oracle.out).
std::chrono::nanoseconds duration_from_secs_f64(double secs) {
    if (!(secs > 0.0)) {
        return std::chrono::nanoseconds(0);
    }
    // Decompose the double exactly: value == mant * 2^exp with mant integral.
    uint64_t bits = 0;
    std::memcpy(&bits, &secs, sizeof(bits));
    const int raw_exp = static_cast<int>((bits >> 52) & 0x7FF);
    uint64_t mant = bits & ((uint64_t{1} << 52) - 1);
    int exp = 0;
    if (raw_exp == 0) {
        exp = -1074;
    } else {
        mant |= uint64_t{1} << 52;
        exp = raw_exp - 1075;
    }
    // nanos == mant * 10^9 * 2^exp. A timeout whose nanosecond count does not
    // fit 64 bits is far outside the range a FUSE TTL can take; it saturates
    // instead of wrapping (Rust would panic, and the daemon must not).
    const __int128 num = static_cast<__int128>(mant) * 1000000000;
    __int128 nanos = 0;
    if (exp >= 0) {
        if (exp > 64) {
            return std::chrono::nanoseconds::max();
        }
        nanos = num << exp;
    } else {
        const __int128 den = static_cast<__int128>(1) << (-exp);
        nanos = (num + den / 2) / den; // round to nearest
    }
    if (nanos > static_cast<__int128>(std::chrono::nanoseconds::max().count())) {
        return std::chrono::nanoseconds::max();
    }
    return std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(nanos));
}

// Rust `{:?}` of an `OsStr`: a double-quoted string, valid UTF-8 chunks escaped
// as `str`'s Debug escapes them, invalid bytes as `\xNN` (Rust's Utf8Lossy
// Debug). Verified byte for byte against Rust 1.96 on 15 names
// (~/scratch/fuse-overlayfs/cpp-port/probe/oracle.out).
//
// C++: a valid non-ASCII character is emitted as itself. Rust escapes the ones
// that are not printable (categories Cc/Cf/Cs/Co/Cn/Z*, e.g. U+0085 ->
// "\u{85}"), which needs a Unicode table; leaf owns the Rust-Debug helpers and
// can carry that table here.
std::string debug_os_str(std::string_view s) {
    std::string out;
    out.push_back('"');
    size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            switch (c) {
            case '\t':
                out += "\\t";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '"':
                out += "\\\"";
                break;
            case 0:
                out += "\\0";
                break;
            default:
                if (c < 0x20 || c == 0x7F) {
                    out += std::format("\\u{{{:x}}}", static_cast<uint32_t>(c));
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
            }
            ++i;
            continue;
        }
        auto ch = decode_utf8(s, i);
        if (ch) {
            out.append(s.substr(i, ch->second));
            i += ch->second;
        } else {
            out += std::format("\\x{:02X}", static_cast<uint32_t>(c));
            ++i;
        }
    }
    out.push_back('"');
    return out;
}

} // namespace

void OverlayFs::statfs(const fuse::Request & /*_req*/, fuse::INodeNo /*_ino*/,
                       fuse::ReplyStatfs reply) {
    LOG_DEBUG("statfs");
    auto inner = this->inner.read();
    if (inner->layers.empty()) {
        reply.error(fuse::Errno::ENOSYS);
        return;
    }
    const int fd = inner->layers[0].root_fd();
    auto svfs = sys::fstatvfs(fd);
    if (!svfs) {
        reply.error(fuse::Errno::from_i32(svfs.error().value));
        return;
    }
    const unsigned long name_max = svfs->f_namemax > 4 ? svfs->f_namemax - 4 : svfs->f_namemax;
    reply.statfs(static_cast<uint64_t>(svfs->f_blocks), static_cast<uint64_t>(svfs->f_bfree),
                 static_cast<uint64_t>(svfs->f_bavail), static_cast<uint64_t>(svfs->f_files),
                 static_cast<uint64_t>(svfs->f_ffree), static_cast<uint32_t>(svfs->f_bsize),
                 static_cast<uint32_t>(name_max), static_cast<uint32_t>(svfs->f_frsize));
}

void OverlayFs::setxattr(const fuse::Request & /*_req*/, fuse::INodeNo ino, std::string_view name,
                         std::span<const uint8_t> value, int flags, uint32_t /*_position*/,
                         fuse::ReplyEmpty reply) {
    // max_upper_bytes (quota.rs): the inode/xattr this adds, reserved first.
    auto _held = quota::hold(static_cast<uint64_t>(name.size()) + value.size());
    if (!_held) {
        reply.error(fuse::Errno::from_i32(_held.error()));
        return;
    }
    if (this->protected_inode(static_cast<uint64_t>(ino))) {
        reply.error(fuse::Errno::EPERM);
        return;
    }
    // C++: `let ino = u64::from(ino);` shadows the parameter; a local needs
    // its own name here.
    const uint64_t ino_u64 = static_cast<uint64_t>(ino);
    const auto name_str = os_str_to_str(name);
    if (!name_str) {
        reply.error(fuse::Errno::EINVAL);
        return;
    }
    LOG_DEBUG("setxattr(ino={}, name={})", ino_u64, *name_str);
    if (this->config.disable_xattrs) {
        reply.error(fuse::Errno::ENOSYS);
        return;
    }

    auto inner = this->inner.write();
    auto node_id = inner->resolve_node_for_write(ino_u64);
    if (!node_id) {
        reply.error(fuse::Errno::from_i32(node_id.error().value));
        return;
    }
    if (auto up = inner->get_node_up(*node_id); !up) {
        reply.error(fuse::Errno::from_i32(up.error().value));
        return;
    }

    const std::string path = inner->node_path(*node_id);
    auto node_layer = inner->node_and_layer(*node_id);
    if (!node_layer) {
        reply.error(fuse::Errno::from_i32(node_layer.error().value));
        return;
    }
    const OvlLayer &layer = *node_layer->second;
    auto encoded = xattr::encode_xattr_name(*name_str, layer.stat_override_mode());
    if (!encoded) {
        reply.error(fuse::Errno::EPERM);
        return;
    }
    const std::string full_path = sys::proc_fd_path(inner->layers[0].ds->root_fd(), path);
    auto r = sys::lsetxattr(full_path, *encoded, value, flags);
    if (r) {
        reply.ok();
    } else {
        reply.error(fuse::Errno::from_i32(r.error().value));
    }
}

void OverlayFs::getxattr(const fuse::Request & /*_req*/, fuse::INodeNo ino, std::string_view name,
                         uint32_t size, fuse::ReplyXattr reply) {
    const uint64_t ino_u64 = static_cast<uint64_t>(ino);
    LOG_DEBUG("getxattr(ino={}, name={}, size={})", ino_u64, debug_os_str(name), size);
    const auto name_str = os_str_to_str(name);
    if (!name_str) {
        reply.error(fuse::Errno::EINVAL);
        return;
    }
    if (this->config.disable_xattrs) {
        reply.error(fuse::Errno::ENOTSUP);
        return;
    }

    auto inner = this->inner.read();
    auto node_id = inner->resolve_node(ino_u64);
    if (!node_id) {
        reply.error(fuse::Errno::from_i32(node_id.error().value));
        return;
    }
    const std::string path = inner->node_path(*node_id);
    auto node_layer = inner->node_and_layer(*node_id);
    if (!node_layer) {
        reply.error(fuse::Errno::from_i32(node_layer.error().value));
        return;
    }
    const OvlLayer &layer = *node_layer->second;
    auto encoded = xattr::encode_xattr_name(*name_str, layer.stat_override_mode());
    if (!encoded) {
        // Rust: #[cfg(not(target_os = "android"))] reply.error(Errno::ENODATA);
        // The android arm answers ENOENT; this build is Linux only.
        reply.error(fuse::Errno::ENODATA);
        return;
    }

    if (size == 0) {
        std::vector<uint8_t> buf(65536, 0);
        auto s = layer.ds->getxattr(path, *encoded, std::span<uint8_t>(buf));
        if (s) {
            reply.size(static_cast<uint32_t>(*s));
        } else {
            reply.error(fuse::Errno::from_i32(s.error().value));
        }
    } else {
        const size_t alloc_size = std::min(static_cast<size_t>(size), static_cast<size_t>(65536));
        std::vector<uint8_t> buf(alloc_size, 0);
        auto s = layer.ds->getxattr(path, *encoded, std::span<uint8_t>(buf));
        if (s) {
            buf.resize(*s);
            reply.data(bytes(buf));
        } else {
            reply.error(fuse::Errno::from_i32(s.error().value));
        }
    }
}

void OverlayFs::listxattr(const fuse::Request & /*_req*/, fuse::INodeNo ino, uint32_t size,
                          fuse::ReplyXattr reply) {
    const uint64_t ino_u64 = static_cast<uint64_t>(ino);
    LOG_DEBUG("listxattr(ino={}, size={})", ino_u64, size);
    if (this->config.disable_xattrs) {
        reply.error(fuse::Errno::ENOTSUP);
        return;
    }

    auto inner = this->inner.read();
    auto node_id = inner->resolve_node(ino_u64);
    if (!node_id) {
        reply.error(fuse::Errno::from_i32(node_id.error().value));
        return;
    }
    const std::string path = inner->node_path(*node_id);
    auto node_layer = inner->node_and_layer(*node_id);
    if (!node_layer) {
        reply.error(fuse::Errno::from_i32(node_layer.error().value));
        return;
    }
    const OvlLayer &layer = *node_layer->second;
    std::vector<uint8_t> buf(
        size == 0 ? 65536 : std::min(static_cast<size_t>(size), static_cast<size_t>(65536)), 0);
    auto s = layer.ds->listxattr(path, std::span<uint8_t>(buf));
    if (s) {
        buf.resize(*s);
        const std::vector<uint8_t> filtered =
            xattr::filter_xattr_list(buf, layer.stat_override_mode());
        if (size == 0) {
            reply.size(static_cast<uint32_t>(filtered.size()));
        } else if (filtered.size() > static_cast<size_t>(size)) {
            reply.error(fuse::Errno::ERANGE);
        } else {
            reply.data(bytes(filtered));
        }
    } else {
        reply.error(fuse::Errno::from_i32(s.error().value));
    }
}

void OverlayFs::removexattr(const fuse::Request & /*_req*/, fuse::INodeNo ino, std::string_view name,
                            fuse::ReplyEmpty reply) {
    quota::freed();
    if (this->protected_inode(static_cast<uint64_t>(ino))) {
        reply.error(fuse::Errno::EPERM);
        return;
    }
    const uint64_t ino_u64 = static_cast<uint64_t>(ino);
    const auto name_str = os_str_to_str(name);
    if (!name_str) {
        reply.error(fuse::Errno::EINVAL);
        return;
    }
    LOG_DEBUG("removexattr(ino={}, name={})", ino_u64, *name_str);
    if (this->config.disable_xattrs) {
        reply.error(fuse::Errno::ENOSYS);
        return;
    }

    auto inner = this->inner.write();
    auto node_id = inner->resolve_node_for_write(ino_u64);
    if (!node_id) {
        reply.error(fuse::Errno::from_i32(node_id.error().value));
        return;
    }
    if (auto up = inner->get_node_up(*node_id); !up) {
        reply.error(fuse::Errno::from_i32(up.error().value));
        return;
    }

    const std::string path = inner->node_path(*node_id);
    auto node_layer = inner->node_and_layer(*node_id);
    if (!node_layer) {
        reply.error(fuse::Errno::from_i32(node_layer.error().value));
        return;
    }
    const OvlLayer &layer = *node_layer->second;
    auto encoded = xattr::encode_xattr_name(*name_str, layer.stat_override_mode());
    if (!encoded) {
        reply.error(fuse::Errno::EPERM);
        return;
    }
    const std::string full_path = sys::proc_fd_path(inner->layers[0].ds->root_fd(), path);
    auto r = sys::lremovexattr(full_path, *encoded);
    if (r) {
        reply.ok();
    } else {
        reply.error(fuse::Errno::from_i32(r.error().value));
    }
}

void OverlayFs::access(const fuse::Request & /*_req*/, fuse::INodeNo /*_ino*/,
                       fuse::AccessFlags /*_mask*/, fuse::ReplyEmpty reply) {
    reply.ok();
}

void OverlayFs::opendir(const fuse::Request & /*_req*/, fuse::INodeNo ino,
                        fuse::OpenFlags /*_flags*/, fuse::ReplyOpen reply) {
    const uint64_t ino_u64 = static_cast<uint64_t>(ino);
    LOG_DEBUG("opendir(ino={})", ino_u64);
    // Counted before the inode lock (BusyLock::hold never waits or fails).
    auto busy = this->busy.hold();
    auto inner = this->inner.write();

    if (ino_u64 == static_cast<uint64_t>(fuse::INodeNo::ROOT)) {
        inner->ensure_root_loaded(&this->config);
    }

    auto node_id = inner->lookup_node_id(ino_u64);
    if (!node_id) {
        reply.error(fuse::Errno::ENOENT);
        return;
    }

    // Rust: `!inner.nodes.get(&node_id).map(|n| n.is_dir()).unwrap_or(false)`
    const OvlNode *node = inner->nodes.get(*node_id);
    if (!(node != nullptr && node->is_dir())) {
        reply.error(fuse::Errno::ENOTDIR);
        return;
    }

    // Rust: `!inner.nodes.get(&node_id).map(|n| n.is_loaded()).unwrap_or(true)`
    if (!(node == nullptr || node->is_loaded())) {
        inner->reload_dir(*node_id, &this->config);
    }

    auto entries = inner->build_dir_entries(*node_id, &this->config);
    const uint64_t dh = this->alloc_dh(DirHandle{.entries = std::move(entries)}, std::move(busy));
    auto fuse_flags = fuse::FopenFlags::empty();
    if (this->config.timeout > 0.0) {
        fuse_flags |= fuse::FopenFlags::FOPEN_KEEP_CACHE;
    }
    reply.opened(fuse::FileHandle(dh), fuse_flags);
}

void OverlayFs::readdir(const fuse::Request & /*_req*/, fuse::INodeNo /*_ino*/, fuse::FileHandle fh,
                        uint64_t offset, fuse::ReplyDirectory reply) {
    const uint64_t fh_u64 = static_cast<uint64_t>(fh);
    LOG_DEBUG("readdir(fh={}, offset={})", fh_u64, offset);
    auto dirs = this->open_dirs.read();
    // C++: `dirs.get(&fh)` -- the map is unordered_map<uint64_t, shared_ptr<DirHandle>>.
    auto it = dirs->find(fh_u64);
    if (it == dirs->end()) {
        reply.error(fuse::Errno::EBADF);
        return;
    }
    const DirHandle &dh = *it->second;
    const size_t offset_v = static_cast<size_t>(offset);
    for (size_t i = offset_v; i < dh.entries.size(); ++i) {
        const DirEntry &entry = dh.entries[i];
        const fuse::FileType kind = mode_to_filetype(entry.mode);
        if (reply.add(fuse::INodeNo(entry.ino), static_cast<uint64_t>(i + 1), kind,
                      bytes(entry.name))) {
            break;
        }
    }
    reply.ok();
}

void OverlayFs::readdirplus(const fuse::Request & /*_req*/, fuse::INodeNo /*_ino*/,
                            fuse::FileHandle fh, uint64_t offset, fuse::ReplyDirectoryPlus reply) {
    const uint64_t fh_u64 = static_cast<uint64_t>(fh);
    LOG_DEBUG("readdirplus(fh={}, offset={})", fh_u64, offset);
    auto dirs = this->open_dirs.read();
    auto it = dirs->find(fh_u64);
    if (it == dirs->end()) {
        reply.error(fuse::Errno::EBADF);
        return;
    }
    const size_t offset_v = static_cast<size_t>(offset);
    const std::chrono::nanoseconds ttl = duration_from_secs_f64(this->config.timeout);

    // Collect entries we need to emit (clone to release dirs lock before taking inner lock)
    std::vector<ReaddirplusEntry> entries;
    const DirHandle &dh = *it->second;
    for (size_t i = offset_v; i < dh.entries.size(); ++i) {
        const DirEntry &e = dh.entries[i];
        entries.push_back(ReaddirplusEntry{i, e.name, e.ino, e.mode, e.attr, e.node_id});
    }
    // Rust: drop(dirs);
    dirs.unlock();

    // Register entries in inode table so FUSE inodes match what lookup would return
    auto inner = this->inner.write();
    for (const ReaddirplusEntry &e : entries) {
        uint64_t fuse_ino = e.raw_ino;
        if (e.node_id) {
            const OvlNode *node = inner->nodes.get(*e.node_id);
            if (node != nullptr) {
                const uint64_t tmp_ino = node->tmp_ino;
                const uint64_t tmp_dev = node->tmp_dev;
                const uint32_t nmode = node->mode;
                // C++: Rust indexes `inner.layers[node.layer_idx]` and would
                // panic out of range; the daemon must not crash, so an index
                // outside the layer vector counts as not-lower.
                const bool is_lower = node->layer_idx < inner->layers.size()
                                          ? inner->layers[node->layer_idx].low
                                          : false;
                // C++: `register` is a reserved word in C++; node declares
                // InodeTable::register_ with the Rust signature.
                auto reg = inner->inodes.register_(inner->nodes, *e.node_id, tmp_ino, tmp_dev, nmode,
                                                   is_lower);
                if (reg) {
                    fuse_ino = reg->first;
                    inner->inodes.inc_lookup(reg->second);
                }
            }
        }

        fuse::FileAttr a;
        if (e.attr) {
            a = *e.attr;
        } else {
            a.ino = fuse::INodeNo(fuse_ino);
            a.size = 0;
            a.blocks = 0;
            a.atime = std::chrono::system_clock::time_point{};
            a.mtime = std::chrono::system_clock::time_point{};
            a.ctime = std::chrono::system_clock::time_point{};
            a.crtime = std::chrono::system_clock::time_point{};
            a.kind = mode_to_filetype(e.mode);
            a.perm = 0755;
            a.nlink = 1;
            a.uid = 0;
            a.gid = 0;
            a.rdev = 0;
            a.blksize = 4096;
            a.flags = 0;
        }
        a.ino = fuse::INodeNo(fuse_ino);
        const std::chrono::nanoseconds entry_ttl =
            inner->inodes.is_underlying_hardlink(fuse_ino) ? std::chrono::nanoseconds(0) : ttl;
        if (reply.add(fuse::INodeNo(fuse_ino), static_cast<uint64_t>(e.i + 1), e.name, entry_ttl, a,
                      fuse::Generation(0))) {
            break;
        }
    }
    reply.ok();
}

void OverlayFs::releasedir(const fuse::Request & /*_req*/, fuse::INodeNo /*_ino*/,
                           fuse::FileHandle fh, fuse::OpenFlags /*_flags*/, fuse::ReplyEmpty reply) {
    const uint64_t fh_u64 = static_cast<uint64_t>(fh);
    LOG_DEBUG("releasedir(fh={})", fh_u64);
    // C++: `self.open_dirs.write().remove(&fh).is_some()` -- erase() returns
    // how many entries it removed.
    if (this->open_dirs.write()->erase(fh_u64) > 0) {
        this->busy.closed();
    }
    reply.ok();
}

void OverlayFs::fsyncdir(const fuse::Request & /*_req*/, fuse::INodeNo ino, fuse::FileHandle /*_fh*/,
                         bool datasync, fuse::ReplyEmpty reply) {
    const uint64_t ino_u64 = static_cast<uint64_t>(ino);
    LOG_DEBUG("fsyncdir(ino={}, datasync={})", ino_u64, datasync);
    if (!this->config.fsync) {
        reply.error(fuse::Errno::ENOSYS);
        return;
    }

    auto inner = this->inner.read();
    auto node_id = inner->resolve_node(ino_u64);
    if (!node_id) {
        reply.error(fuse::Errno::from_i32(node_id.error().value));
        return;
    }
    auto node = inner->node(*node_id);
    if (!node) {
        reply.error(fuse::Errno::from_i32(node.error().value));
        return;
    }

    if ((*node)->layer_idx != 0 ||
        (inner->layers.empty() ? true : inner->layers.front().low)) {
        reply.ok();
        return;
    }

    const std::string path = inner->node_path(*node_id);
    auto layer = inner->layer((*node)->layer_idx);
    if (!layer) {
        reply.error(fuse::Errno::from_i32(layer.error().value));
        return;
    }
    auto fd = sys::safe_openat((*layer)->root_fd(), path, O_NOFOLLOW | O_DIRECTORY, 0);
    if (!fd) {
        reply.error(fuse::Errno::from_i32(fd.error().value));
        return;
    }
    auto result = datasync ? sys::fdatasync(fd->as_raw_fd()) : sys::fsync(fd->as_raw_fd());
    if (result) {
        reply.ok();
    } else {
        reply.error(fuse::Errno::from_i32(result.error().value));
    }
}

} // namespace ovl
